"""Host test of boot.sh under BusyBox ash with a fake camera root.

    python3 tools/native_camera/mlv2/persist/test_boot_sh.py [path/to/busybox]

The fake root has /proc (uptime, mounts, <pid>/comm, <pid>/maps), /tmp_bt
and /setting/mlv2 with a stand-in guard script that prints what the real
guard prints. MLV2_TEST_ROOT turns every sleep into a no-op.
"""
import hashlib
import zlib
import os
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
# The ARM helper boot.sh calls (build.sh OUT/mlv2_boot_util; run here with qemu-arm).
UTIL = os.environ.get("MLV2_BOOT_UTIL")
BB = shutil.which("busybox")
if not UTIL:
    sys.exit("set MLV2_BOOT_UTIL to the built mlv2_boot_util")
STOCK = "STATE hooks=stock v1_build=-1 shim=zero"
fails = 0


def check(name, cond, detail=""):
    global fails
    print(("ok   " if cond else "FAIL ") + name + ("" if cond or not detail else f"  ({detail})"))
    fails += 0 if cond else 1


GUARD = """#!/bin/sh
# stand-in for mlv2_guard: behaviour from files next to it
d=$(dirname "$0")
echo "$1" >> "$d/guard.calls"
if [ "$1" = check ]; then cat "$d/check.out"; exit 0; fi
n=$(cat "$d/busy" 2>/dev/null || echo 0)
if [ "$n" -gt 0 ]; then echo $((n - 1)) > "$d/busy"; echo "MLV2_RESULT=-17 changed=0"; exit 1; fi
cat "$d/../mlv2/boot_pending" > "$d/pending.at.install" 2>/dev/null
ls "$MLV2_TEST_ROOT/tmp_bt/mods" > "$d/mods.at.install"
if [ -e "$d/install.fail" ]; then echo "MLV2_RESULT=-5 changed=0"; exit 1; fi
echo "TARGET /proc/152 view_bias=fff9f000 testcmd_bias=027b8000"
echo "INSTALLED shim=07e1a800..07e1abf0 hooks=07e1ab01,07e1ab51,07e1ab61"
echo "MLV2_RESULT=0 changed=1"
"""


def make_root(check_out=STOCK, ims=1, mounted=True):
    r = Path(tempfile.mkdtemp(prefix="mlv2boot-"))
    (r / "proc").mkdir()
    (r / "proc/uptime").write_text("23.45 80.00\n")
    (r / "proc/mounts").write_text("tmpfs /tmp_bt tmpfs rw,relatime,size=4096k 0 0\n" if mounted else "")
    for i in range(ims):
        p = r / "proc" / str(152 + i)
        p.mkdir()
        (p / "comm").write_text("im.elf\n")
        (p / "maps").write_text("07e18000-07e20000 r-xp 0 fc:0f 1 /usr/lib/libtestcmd.so\n"
                                "15b80000-15ba0000 r-xp 0 fc:0f 2 /usr/lib/viewUnified2.so\n")
    o = r / "proc/77"; o.mkdir(); (o / "comm").write_text("bsa_server\n")
    (r / "tmp_bt").mkdir()
    s = r / "setting/mlv2"; (s / "mods").mkdir(parents=True)
    files = {"core.bin": b"CORE" * 100, "mlv2.req": b"REQ" * 50,
             "mods/WiFiSync.mod": b"SMOD" * 64, "mods/wifisync.cfg": b"mode=sta\n",
             "mods/wifisync_dhcpc": b"\x7fELF" * 10}
    for k, v in files.items():
        (s / k).write_bytes(v)
    (s / "guard").write_text(GUARD); (s / "guard").chmod(0o700)
    (s / "check.out").write_text(f"TARGET /proc/152\n{check_out}\nMLV2_RESULT=0 changed=0\n")
    (s / "MANIFEST").write_text("".join(f"{zlib.crc32(v) & 0xFFFFFFFF:08x} {len(v)} {k}\n" for k, v in files.items()))
    # ARM binary: run through qemu-arm (the container has no binfmt for it).
    (s / "util").write_text(f'#!/bin/sh\nexec qemu-arm {UTIL} "$@"\n'); (s / "util").chmod(0o700)
    return r


def run(r, **env):
    e = {"PATH": os.environ["PATH"], "MLV2_TEST_ROOT": str(r), "MLV2_WAIT": "3"}
    e.update(env)
    p = subprocess.run([BB, "sh", str(HERE / "boot.sh")], env=e, capture_output=True, text=True, timeout=60)
    log = (r / "tmp_bt/mlv2boot.log")
    return p.returncode, log.read_text() if log.exists() else "", p.stderr


def calls(r):
    f = r / "setting/mlv2/guard.calls"
    return f.read_text().split() if f.exists() else []


# 1. Happy path.
r = make_root()
rc, log, err = run(r)
s = r / "setting/mlv2"; t = r / "tmp_bt"
check("happy: exit 0", rc == 0, err)
check("happy: INSTALLED", "INSTALLED after 1 try" in log, log)
check("happy: SETTLED", "SETTLED" in log, log)
check("happy: guard check then install", calls(r) == ["check", "install"], calls(r))
check("happy: core staged", (t / "mlv2/core.bin").read_bytes() == (s / "core.bin").read_bytes())
check("happy: mods staged before install", (s / "mods.at.install").read_text().split() ==
      ["WiFiSync.mod", "wifisync.cfg", "wifisync_dhcpc"], (s / "mods.at.install").read_text())
check("happy: dhcpc executable", os.stat(t / "mods/wifisync_dhcpc").st_mode & 0o777 == 0o700)
check("happy: mod not executable", os.stat(t / "mods/WiFiSync.mod").st_mode & 0o777 == 0o600)
check("happy: pending=1 during install", (s / "pending.at.install").read_text().strip() == "1")
check("happy: pending cleared", not (s / "boot_pending").exists())
check("happy: no temp files", not list(t.rglob("*.tmp")))
check("happy: im.elf pid found", "pid=152" in log, log)

# 2. A second run in the same boot (lock held).
rc, log, _ = run(r)
check("lock: second run silent, no second install", log.count("boot.sh start") == 1 and calls(r) == ["check", "install"], log)

# 3. Loader already resident.
r = make_root(check_out="STATE hooks=v2 v1_build=-1 shim=shim")
rc, log, _ = run(r)
check("already: DONE, no install", "DONE" in log and calls(r) == ["check"], log)
check("already: no pending", not (r / "setting/mlv2/boot_pending").exists())

# 4. Unknown hooks.
r = make_root(check_out="STATE hooks=unknown v1_build=-1 shim=zero")
rc, log, _ = run(r)
check("unknown hooks: skipped", "SKIP hooks not stock" in log and calls(r) == ["check"], log)
check("unknown hooks: nothing staged", not (r / "tmp_bt/mlv2").exists())

# 5. Corrupt payload.
r = make_root(); (r / "setting/mlv2/mods/WiFiSync.mod").write_bytes(b"bad")
rc, log, _ = run(r)
check("hash: skipped before guard", "hash mismatch" in log and calls(r) == [], log)

# 6. One unfinished start before: still installs, counts 2.
r = make_root(); (r / "setting/mlv2/boot_pending").write_text("1\n")
rc, log, _ = run(r)
check("strike 1: installs", "INSTALLED" in log, log)
check("strike 1: pending=2 during install", (r / "setting/mlv2/pending.at.install").read_text().strip() == "2")
check("strike 1: cleared after settle", not (r / "setting/mlv2/boot_pending").exists())

# 7. Two unfinished starts: boot_failed, stock camera.
r = make_root(); (r / "setting/mlv2/boot_pending").write_text("2\n")
rc, log, _ = run(r)
check("strike 2: skipped", "boot_failed set" in log and calls(r) == [], log)
check("strike 2: boot_failed file", (r / "setting/mlv2/boot_failed").exists() and
      not (r / "setting/mlv2/boot_pending").exists())
shutil.rmtree(r / "tmp_bt"); (r / "tmp_bt").mkdir()          # a new boot: RAM is empty
rc, log, _ = run(r)
check("boot_failed: stays off", "SKIP boot_failed" in log and calls(r) == [], log)

# 8. Garbage in boot_pending counts as failed.
r = make_root(); (r / "setting/mlv2/boot_pending").write_text("x\n")
rc, log, _ = run(r)
check("garbage pending: treated as failed", "boot_failed set" in log, log)

# 9. Disable flag: silent.
r = make_root(); (r / "setting/disable_mlv2_boot").write_text("")
rc, log, _ = run(r)
check("disable flag: nothing", log == "" and calls(r) == [], log)

# 10. Two im.elf processes.
r = make_root(ims=2)
rc, log, _ = run(r)
check("two im.elf: skipped", "im.elf not ready (count=2)" in log and calls(r) == [], log)

# 11. /tmp_bt never mounted.
r = make_root(mounted=False)
rc, log, _ = run(r)
check("no /tmp_bt: silent, nothing done", rc == 0 and log == "" and calls(r) == [], log)

# 12. Guard busy twice, then installs.
r = make_root(); (r / "setting/mlv2/busy").write_text("2")
rc, log, _ = run(r)
check("busy: retried", calls(r) == ["check", "install", "install", "install"] and
      "INSTALLED after 3 try" in log, log)

# 13. Guard install fails: logged, pending cleared (no crash happened).
r = make_root(); (r / "setting/mlv2/install.fail").write_text("")
rc, log, _ = run(r)
check("install fails: FAILED logged", "FAILED guard rc=1" in log, log)
check("install fails: pending cleared", not (r / "setting/mlv2/boot_pending").exists())

# 14. Nothing but boot_pending is written under /setting in a normal boot.
r = make_root()
before = {p: p.stat().st_mtime_ns for p in (r / "setting").rglob("*")}
rc, log, _ = run(r)
after = {p for p in (r / "setting").rglob("*")}
new = sorted(str(p.relative_to(r)) for p in after - set(before) if p.name not in
             ("guard.calls", "pending.at.install", "mods.at.install"))
check("flash: no new files in /setting after a normal boot", new == [], new)

# 15. No payload directory: silent exit.
r = make_root(); shutil.rmtree(r / "setting/mlv2")
rc, log, _ = run(r)
check("no payload: exit 0", rc == 0)

print("all boot.sh checks passed" if not fails else f"{fails} FAILED")
sys.exit(1 if fails else 0)
