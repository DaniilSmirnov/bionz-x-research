"""Run WiFi Status (wifisync_status.elf) st_life() in Unicorn for several ap.state lines.

    python mods/wifisync/test_wifisync_status_unicorn.py artifacts/tests/wifisync-build-8257-sta
"""
import struct
import sys
from pathlib import Path

from elftools.elf.elffile import ELFFile
from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_INTR
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2, UC_ARM_REG_R7, \
    UC_ARM_REG_SP, UC_ARM_REG_LR

BASE, STACK, RET = 0x40000000, 0x50000000, 0x60000000
CASES = [
    (None, "Off"),
    (b"state=OFF\n", "Off"),
    (b"state=ACTIVE chanspec=36/80 ssid=A6400-5G-SYNC ip=192.168.122.1\n", "AP 36/80"),
    (b"state=STANDBY\n", "AP standby"),
    (b"state=JOINING mode=sta ssid=Home\n", "Joining"),
    (b"state=ACTIVE mode=sta ssid=Home ip=192.168.1.40\n", "192.168.1.40"),
    (b"state=STANDBY mode=sta ssid=Home ip=192.168.100.200\n", "192.168.100.200"),
    (b"state=FAIL mode=sta reason=assoc ssid=Home\n", "No network"),
    (b"state=FAIL mode=sta reason=noip ssid=Home\n", "No IP"),
    (b"state=FAIL mode=sta reason=busy ssid=Home\n", "Sony WiFi busy"),
    (b"state=FAIL mode=sta reason=config ssid=\n", "Error"),
]


def run(elf_path, content):
    data = Path(elf_path).read_bytes()
    elf = ELFFile(open(elf_path, "rb"))
    syms = {s.name: s["st_value"] for s in elf.get_section_by_name(".symtab").iter_symbols()}
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    uc.mem_map(BASE, 0x10000)
    for seg in elf.iter_segments():
        if seg["p_type"] == "PT_LOAD":
            uc.mem_write(BASE + seg["p_vaddr"], seg.data())
    uc.mem_map(STACK - 0x4000, 0x4000)
    uc.mem_map(RET, 0x1000)
    uc.reg_write(UC_ARM_REG_SP, STACK - 0x100)
    uc.reg_write(UC_ARM_REG_LR, RET | 1)
    uc.reg_write(UC_ARM_REG_R0, 1)

    def hook(uc, intno, _):
        n = uc.reg_read(UC_ARM_REG_R7)
        a0, a1, a2 = (uc.reg_read(r) for r in (UC_ARM_REG_R0, UC_ARM_REG_R1, UC_ARM_REG_R2))
        if n == 5:
            path = bytes(uc.mem_read(a0, 64)).split(b"\0")[0]
            assert path == b"/tmp_bt/wifisync/ap.state", path
            ret = 3 if content is not None else 0xFFFFFFFE
        elif n == 3:
            uc.mem_write(a1, content[:a2])
            ret = min(len(content), a2)
        elif n == 6:
            ret = 0
        else:
            raise AssertionError(f"syscall {n}")
        uc.reg_write(UC_ARM_REG_R0, ret)

    uc.hook_add(UC_HOOK_INTR, hook)
    uc.emu_start((BASE + syms["st_life"]) | 1, RET, count=200000)
    bss = BASE + syms["__smod_bss"]
    magic = struct.unpack("<I", uc.mem_read(bss, 4))[0]
    text = bytes(uc.mem_read(bss + 4, 16)).split(b"\0")[0].decode()
    return magic, text


def main():
    out = Path(sys.argv[1] if len(sys.argv) > 1 else "artifacts/tests/wifisync-build-8257-sta")
    for content, want in CASES:
        magic, text = run(out / "wifisync_status.elf", content)
        assert magic == 0x46534C31, hex(magic)
        assert text == want, (content, text, want)
        print(f"PASS {want!r}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
