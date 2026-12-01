"""Unicorn check of the Sony Wi-Fi guard (wifisync_hook.S ws_wlan_hook).

Runs WlanResource::startWlan(bool, unsigned char) from the real ILCE-6400
2.00 libWlanResource.so (+0x4E28): once through its own first 12 bytes and
once through the mod's jump + ws_wlan_hook + ws_wlan_note.
  - no "owned" marker: the hooked run must reach +0x0C with the same
    registers and stack as the stock run (r3 rebuilt from the literal);
  - marker present: the start is refused, r0 = -1 straight back to lr;
  - library not in /proc/self/maps: refused too (cannot resume safely).

    python3 mods/wifisync/test_wlan_unicorn.py BUILD_DIR LIB_PATH
"""
import struct
import sys
from pathlib import Path

from unicorn import Uc, UC_ARCH_ARM, UC_MODE_THUMB, UC_HOOK_CODE, UC_HOOK_INTR
from unicorn.arm_const import UC_ARM_REG_R0, UC_ARM_REG_R7, UC_ARM_REG_SP, UC_ARM_REG_LR, UC_ARM_REG_PC

BUILD = Path(sys.argv[1])
LIB = Path(sys.argv[2]).read_bytes()
MOD_BASE = 0x40000000
LIB_BASE = 0x08738000
SITE = 0x4E28
RET = 0x0E2A0000
SP0 = 0x408FF000
MAPS = (f"{LIB_BASE:08x}-{LIB_BASE + 0x9000:08x} r-xp 00000000 fc:0f 18321      "
        "/usr/lib/libWlanResource.so\n").encode()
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


def run(hooked: bool, owned: bool, maps: bool = True):
    uc = Uc(UC_ARCH_ARM, UC_MODE_THUMB)
    uc.mem_map(MOD_BASE, ((BSS + BSS_LEN - MOD_BASE + 0xFFF) & ~0xFFF))
    for v, blob, _ in SEGS:
        uc.mem_write(MOD_BASE + v, blob)
    uc.mem_map(LIB_BASE, 0x9000)
    img = bytearray(LIB)
    if hooked:
        tramp = (MOD_BASE + S["ws_wlan_hook"]) | 1
        img[SITE:SITE + 12] = b"\xdf\xf8\x04\xf0\x00\xbf\x00\xbf" + struct.pack("<I", tramp)
    uc.mem_write(LIB_BASE, bytes(img))
    uc.mem_map(0x40800000, 0x100000)
    uc.mem_map(RET, 0x1000)
    files, calls = {}, []

    def svc(uc_, intno, _):
        nr = uc_.reg_read(UC_ARM_REG_R7)
        a0, a1, a2 = (uc_.reg_read(UC_ARM_REG_R0 + i) for i in range(3))
        ret = -38 & 0xFFFFFFFF
        path = None
        if nr in (5, 33):
            path = bytes(uc_.mem_read(a0, 64)).split(b"\0")[0]
            calls.append((nr, path))
        if nr == 5:                                   # open
            if path == b"/proc/self/maps":
                files[3] = MAPS if maps else b""
                ret = 3
            else:
                ret = -2 & 0xFFFFFFFF
        elif nr == 33:                                # access
            ret = 0 if (owned and path == b"/tmp_bt/wifisync/owned") else -2 & 0xFFFFFFFF
        elif nr == 3 and a0 in files:                 # read
            chunk, files[a0] = files[a0][:a2], files[a0][a2:]
            uc_.mem_write(a1, chunk)
            ret = len(chunk)
        elif nr == 6:                                 # close
            files.pop(a0, None)
            ret = 0
        uc_.reg_write(UC_ARM_REG_R0, ret)

    uc.hook_add(UC_HOOK_INTR, svc)
    regs = [0x40880000, 1, 0x5A] + [0x11110000 + i for i in range(3, 13)]
    for i, v in enumerate(regs):
        uc.reg_write(UC_ARM_REG_R0 + i, v)
    uc.reg_write(UC_ARM_REG_SP, SP0)
    uc.reg_write(UC_ARM_REG_LR, RET | 1)
    stops = {LIB_BASE + SITE + 0x0C, RET}
    uc.hook_add(UC_HOOK_CODE, lambda u, a, s, _: u.emu_stop() if a in stops else None)
    uc.emu_start((LIB_BASE + SITE) | 1, 0xFFFFFFFF, 0, 200_000)
    sp = uc.reg_read(UC_ARM_REG_SP)
    st = {f"r{i}": uc.reg_read(UC_ARM_REG_R0 + i) for i in range(13)}
    st.update(pc=uc.reg_read(UC_ARM_REG_PC), sp=sp, lr=uc.reg_read(UC_ARM_REG_LR),
              saved=bytes(uc.mem_read(sp + 0x0C, 28)))   # pushed r4-r9, lr; the 12 local bytes are uninitialised
    return st, calls


lit, = struct.unpack_from("<I", LIB, 0x4FBC)
base, _ = run(False, False)
hook, calls = run(True, False)
resume = LIB_BASE + SITE + 0x0C
check("stock path reaches +0x0C", base["pc"] == resume, hex(base["pc"]))
check("stock r3 = literal + pc", base["r3"] == (lit + LIB_BASE + 0x4E32) & 0xFFFFFFFF, hex(base["r3"]))
check("hooked path (no marker) reaches +0x0C", hook["pc"] == resume, hex(hook["pc"]))
for k in ["r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "sp", "lr", "saved"]:
    check(f"same {k} as the stock prologue", base[k] == hook[k], f"{base[k]!r} vs {hook[k]!r}")
check("marker was checked", (33, b"/tmp_bt/wifisync/owned") in calls, repr(calls))

den, _ = run(True, True)
check("marker present: returns to the caller", den["pc"] == RET, hex(den["pc"]))
check("marker present: r0 = -1", den["r0"] == 0xFFFFFFFF, hex(den["r0"]))
check("marker present: stack balanced", den["sp"] == SP0, hex(den["sp"]))
for i in range(4, 12):
    check(f"marker present: r{i} preserved", den[f"r{i}"] == 0x11110000 + i, hex(den[f"r{i}"]))

nob, _ = run(True, False, maps=False)
check("library not found: refused with -1", nob["pc"] == RET and nob["r0"] == 0xFFFFFFFF,
      f"pc={nob['pc']:#x} r0={nob['r0']:#x}")

print("all wlan guard checks passed" if not fails else f"{fails} FAILED")
sys.exit(1 if fails else 0)
