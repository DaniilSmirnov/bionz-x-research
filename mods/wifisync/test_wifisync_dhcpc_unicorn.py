"""Run the ARM wifisync_dhcpc binary in Unicorn with emulated Linux syscalls.

Checks the raw EABI syscall layer (numbers and argument order) and the whole
DISCOVER/OFFER/REQUEST/ACK flow on Cortex-A5, against the same fake server
replies as tests/test_wifisync_dhcpc.py.

    python mods/wifisync/test_wifisync_dhcpc_unicorn.py artifacts/tests/wifisync-dhcpc/wifisync_dhcpc
"""
import socket
import struct
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_ARM, UC_HOOK_INTR
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, \
    UC_ARM_REG_R4, UC_ARM_REG_R5, UC_ARM_REG_R7, UC_ARM_REG_SP, UC_ARM_REG_PC

sys.path.insert(0, str(Path(__file__).resolve().parents[2]))
from tests.test_wifisync_dhcpc import reply, opts  # noqa: E402

STACK = 0x7f000000


def run(path, nak=False):
    uc = Uc(UC_ARCH_ARM, UC_MODE_ARM)
    elf = ELFFile(open(path, "rb"))
    for seg in elf.iter_segments():
        if seg["p_type"] != "PT_LOAD":
            continue
        base = seg["p_vaddr"] & ~0xfff
        size = ((seg["p_vaddr"] + seg["p_memsz"] + 0xfff) & ~0xfff) - base
        uc.mem_map(base, size)
        uc.mem_write(seg["p_vaddr"], seg.data())
    uc.mem_map(STACK - 0x10000, 0x10000)
    argv = [b"wifisync_dhcpc\0", b"wlan0\0", b"5\0"]
    strs, addr = [], STACK - 0x1000
    for a in argv:
        uc.mem_write(addr, a)
        strs.append(addr)
        addr += len(a)
    sp = STACK - 0x2000
    uc.mem_write(sp, struct.pack("<I", len(argv)) + b"".join(struct.pack("<I", s) for s in strs) + b"\0" * 8)
    uc.reg_write(UC_ARM_REG_SP, sp)
    st = {"t": 1000, "pending": None, "sent": [], "out": b"", "exit": None, "calls": [], "dev": None}

    def hook(uc, intno, _):
        n = uc.reg_read(UC_ARM_REG_R7)
        a = [uc.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R3, UC_ARM_REG_R4, UC_ARM_REG_R5)]
        st["calls"].append(n)
        ret = 0
        if n == 1:
            st["exit"] = a[0]
            uc.emu_stop()
            return
        elif n == 281:
            assert a[:3] == [2, 2, 0], a
            ret = 3
        elif n == 294:
            if a[2] == 25:
                st["dev"] = bytes(uc.mem_read(a[3], a[4]))
        elif n == 54:
            assert a[1] == 0x8927
            uc.mem_write(a[2] + 18, bytes([0xfc, 0xf1, 0x52, 0x11, 0x22, 0x33]))
        elif n == 282:
            fam, port = struct.unpack(">HH", bytes(uc.mem_read(a[1], 4)))
            assert port == 68, port
        elif n == 263:
            st["t"] += 7
            uc.mem_write(a[1], struct.pack("<ii", st["t"] // 1000, (st["t"] % 1000) * 1000000))
        elif n == 20:
            ret = 321
        elif n == 290:
            pkt = bytes(uc.mem_read(a[1], a[2]))
            to = bytes(uc.mem_read(a[4], 8))
            assert to[2:4] == b"\x00\x43" and to[4:8] == b"\xff" * 4, to
            st["sent"].append(pkt)
            t = opts(pkt)[53][0]
            st["pending"] = reply(pkt, 2 if t == 1 else (6 if nak else 5))
            ret = a[2]
        elif n == 168:
            ret = 1 if st["pending"] else 0
            st["t"] += a[2] if not ret else 1
        elif n == 292:
            p = st["pending"]
            st["pending"] = None
            uc.mem_write(a[1], p)
            ret = len(p)
        elif n == 4:
            st["out"] += bytes(uc.mem_read(a[1], a[2]))
            ret = a[2]
        elif n == 6:
            ret = 0
        else:
            raise AssertionError(f"unexpected syscall {n}")
        uc.reg_write(UC_ARM_REG_R0, ret & 0xffffffff)

    uc.hook_add(UC_HOOK_INTR, hook)
    uc.emu_start(elf.header["e_entry"], 0, count=5_000_000)
    return st


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "artifacts/tests/wifisync-dhcpc/wifisync_dhcpc"
    st = run(path)
    assert st["exit"] == 0, st
    assert st["dev"] == b"wlan0\0", st["dev"]
    assert st["out"] == b"ip=172.20.10.5 mask=255.255.255.240 router=172.20.10.1 lease=85536\n", st["out"]
    assert [opts(p)[53][0] for p in st["sent"]] == [1, 3]
    assert st["sent"][0][28:34] == bytes([0xfc, 0xf1, 0x52, 0x11, 0x22, 0x33])
    assert st["sent"][0][10] == 0x80
    print("PASS lease", st["out"].decode().strip())
    st = run(path, nak=True)
    assert st["exit"] == 5 and st["out"] == b"", st
    print("PASS nak exit 5")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
