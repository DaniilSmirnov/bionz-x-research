"""Unicorn check of the BLE provisioning trampoline (wifisync_hook.S ws_ble_hook).

Runs DILocationService::pvtSeCommonReqWriteEvt from the real ILCE-6400 2.00
libInfraBluetoothLowEnergy.so up to +0x0C, once through its own first 12
bytes and once through the mod's jump + ws_ble_hook + ws_ble_note, and
compares registers and stack. The mod's state starts zeroed, as after ON, so
ws_ble_note also finds the library itself in /proc/self/maps (emulated here).

    python3 mods/wifisync/test_ble_unicorn.py BUILD_DIR LIB_PATH
"""
import struct
import sys
import zlib
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE, UC_HOOK_INTR
from unicorn.arm_const import (UC_ARM_REG_R0, UC_ARM_REG_R7, UC_ARM_REG_SP, UC_ARM_REG_LR,
                               UC_ARM_REG_PC)

BUILD = Path(sys.argv[1])
LIB = Path(sys.argv[2]).read_bytes()
MOD_BASE = 0x40000000
LIB_BASE = 0x0E27E000
SITE = 0x2E7C0
STOP = 0x40F00000
DATA = 0x40A00000
SP0 = 0x408FF000
MAPS = (f"{LIB_BASE:08x}-{LIB_BASE + 0x3A000:08x} r-xp 00000000 fc:0f 18250      "
        "/usr/lib/libInfraBluetoothLowEnergy.so\n").encode()
fails = 0


def check(name, cond, detail=""):
    global fails
    print(("ok   " if cond else "FAIL ") + name + (f"  ({detail})" if detail and not cond else ""))
    fails += 0 if cond else 1


def syms():
    out = {}
    for line in (BUILD / "wifisync.sym").read_text().splitlines():
        p = line.split()
        if len(p) == 3:
            out[p[2]] = int(p[0], 16)
    return out


def segments(path):
    d = path.read_bytes()
    phoff, = struct.unpack_from("<I", d, 0x1C)
    phentsize, phnum = struct.unpack_from("<HH", d, 0x2A)
    segs = []
    for i in range(phnum):
        t, off, va, _, fs, ms, _ = struct.unpack_from("<7I", d, phoff + i * phentsize)
        if t == 1:
            segs.append((va, d[off:off + fs], ms))
    return segs


S = syms()
SEGS = segments(BUILD / "wifisync.elf")
BSS = MOD_BASE + S["__smod_bss"]
BSS_LEN = 0x50000


def packet(ssid: bytes, psk: bytes, flags=1) -> bytes:
    b = b"WSYN" + bytes([1, flags, len(ssid), len(psk)]) + ssid + psk
    return b + struct.pack("<I", zlib.crc32(b))


def run(pkt: bytes, hooked: bool):
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    uc.mem_map(MOD_BASE, ((BSS + BSS_LEN - MOD_BASE + 0xFFF) & ~0xFFF))
    for v, blob, _ in SEGS:
        uc.mem_write(MOD_BASE + v, blob)
    uc.mem_map(LIB_BASE, 0x3A000)
    img = bytearray(LIB[:0x35E6C])
    if hooked:
        tramp = (MOD_BASE + S["ws_ble_hook"]) | 1
        img[SITE:SITE + 12] = b"\xdf\xf8\x04\xf0\x00\xbf\x00\xbf" + struct.pack("<I", tramp)
    uc.mem_write(LIB_BASE, bytes(img))
    uc.mem_map(0x40800000, 0x100000)
    uc.mem_map(DATA, 0x1000)
    uc.mem_map(STOP, 0x1000)
    uc.mem_write(DATA, pkt)
    files = {}

    def svc(uc_, intno, _):
        nr = uc_.reg_read(UC_ARM_REG_R7)
        a0, a1, a2 = (uc_.reg_read(UC_ARM_REG_R0 + i) for i in range(3))
        ret = -38 & 0xFFFFFFFF
        if nr == 5:                                   # open
            path = bytes(uc_.mem_read(a0, 64)).split(b"\0")[0]
            if path == b"/proc/self/maps":
                files[3] = MAPS
                ret = 3
            else:
                ret = -2 & 0xFFFFFFFF
        elif nr == 3 and a0 in files:                 # read
            chunk, files[a0] = files[a0][:a2], files[a0][a2:]
            uc_.mem_write(a1, chunk)
            ret = len(chunk)
        elif nr == 6:                                 # close
            files.pop(a0, None)
            ret = 0
        uc_.reg_write(UC_ARM_REG_R0, ret)

    uc.hook_add(UC_HOOK_INTR, svc)
    regs = [DATA, len(pkt), 0x40A00800, 0x40A00804] + [0x11110000 + i for i in range(4, 13)]
    for i, v in enumerate(regs):
        uc.reg_write(UC_ARM_REG_R0 + i, v)
    uc.reg_write(UC_ARM_REG_SP, SP0)
    uc.reg_write(UC_ARM_REG_LR, 0x0E2A0001)
    stop_at = LIB_BASE + SITE + 0x0C
    uc.hook_add(UC_HOOK_CODE, lambda u, a, s, _: u.emu_stop() if a == stop_at else None)
    uc.emu_start((LIB_BASE + SITE) | 1, 0xFFFFFFFF, 0, 200_000)
    sp = uc.reg_read(UC_ARM_REG_SP)
    st = {f"r{i}": uc.reg_read(UC_ARM_REG_R0 + i) for i in range(13)}
    st.update(pc=uc.reg_read(UC_ARM_REG_PC), sp=sp, lr=uc.reg_read(UC_ARM_REG_LR),
              saved=bytes(uc.mem_read(sp + 0x350, 32)))
    return st, bytes(uc.mem_read(BSS, BSS_LEN))


pkt = packet(b"HomeNet-5G", b"correct horse battery")
base, bss0 = run(pkt, False)
hook, bss1 = run(pkt, True)
check("stock path reaches +0x0C", base["pc"] == LIB_BASE + SITE + 0x0C, hex(base["pc"]))
check("hooked path reaches +0x0C", hook["pc"] == LIB_BASE + SITE + 0x0C, hex(hook["pc"]))
for k in ["r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "sp", "lr", "saved"]:
    check(f"same {k} as the stock prologue", base[k] == hook[k], f"{base[k]!r} vs {hook[k]!r}")
check("r12 carries the resume address", hook["r12"] == (LIB_BASE + SITE + 0x0C) | 1, hex(hook["r12"]))
check("stock run leaves the state alone", bss0 == bytes(len(bss0)))
check("SSID copied into the state", b"HomeNet-5G\0" in bss1)
check("passphrase copied into the state", b"correct horse battery\0" in bss1)

# A stock location write: nothing copied, same registers.
loc = bytes([0x00, 0x5d, 0x08, 0x02, 0xfc, 0x03, 0x00, 0x00, 0x10, 0x10, 0x10])
b2, _ = run(loc, False)
h2, bss2 = run(loc, True)
check("stock write: same registers", all(b2[k] == h2[k] for k in b2 if k != "r12"))
check("stock write: state untouched", bss2.count(0) >= len(bss2) - 8, "only ble_base may be set")

# A packet of ours with a bad CRC: refused, nothing copied, stock code still runs.
bad = bytearray(pkt); bad[-1] ^= 0xFF
h3, bss3 = run(bytes(bad), True)
check("bad CRC: reaches +0x0C", h3["pc"] == LIB_BASE + SITE + 0x0C)
check("bad CRC: SSID not copied", b"HomeNet-5G" not in bss3)

print("all ble trampoline checks passed" if not fails else f"{fails} FAILED")
sys.exit(1 if fails else 0)
