"""Persistent start of Mod Loader v2 + WiFiSync on the ILCE-6400 (retail 2.00), over the debugger.

    sudo .venv/bin/python -m tools.research.install_mlv2_boot status
    sudo .venv/bin/python -m tools.research.install_mlv2_boot install [--selftest]
    sudo .venv/bin/python -m tools.research.install_mlv2_boot disable | enable
    sudo .venv/bin/python -m tools.research.install_mlv2_boot uninstall

What "install" writes (nothing else on the camera changes):
  /setting/mlv2/            boot.sh, boot_hook.so, util, guard, mlv2.req, core.bin, MANIFEST,
                            mods/<files of --mods-dir>, ld.so.preload.before (first install only)
  /etc/ld.so.preload        one line added: /setting/mlv2/boot_hook.so
At every boot the hook starts boot.sh when the USB debugger daemon starts; boot.sh does
what install_mlv2.py + wifisync_push_net.sh do over USB (RAM only). See
tools/native_camera/mlv2/persist/boot.sh for its off switches and the boot-loop guard.

Rollback, from light to full:
  disable    /setting/disable_mlv2_boot: next boots stay stock, files kept
  enable     removes disable_mlv2_boot, boot_failed and boot_pending
  uninstall  removes the line from /etc/ld.so.preload, then /setting/mlv2
Every write is staged (temp name, read back, hash checked on the camera, then renamed).
A JSON receipt goes to --hook-dir.
"""
import argparse
import hashlib
import zlib
import json
import time
from pathlib import Path

from tools.camera_debugger import OP_EXEC, connect

ROOT = Path(__file__).resolve().parents[2]
CAM = "/setting/mlv2"
NEW = "/setting/mlv2.new"
OLD = "/setting/mlv2.old"
HOOK_LINE = b"/setting/mlv2/boot_hook.so"
LAUNCHER_LINE = b"/setting/usb_debug_launcher.so"
PRELOAD = "/etc/ld.so.preload"
DISABLE = "/setting/disable_mlv2_boot"
MIN_FREE_KB = 512


def sha(b):
    return hashlib.sha256(b).hexdigest()


class Cam:
    def __init__(self, d, receipt):
        self.d, self.r = d, receipt

    def ex(self, cmd, ok=None):
        res = self.d.request(OP_EXEC, cmd.encode())
        out = res["payload"].decode(errors="replace")
        self.r["steps"].append({"exec": cmd, "status": res["status"], "flags": res["flags"], "out": out})
        if ok is not None and ok not in out:
            raise SystemExit(f"camera step failed: {cmd}\n{out}")
        return out

    def push(self, path, data):
        res = self.d.push(path, data)
        self.r["steps"].append({"push": path, **res})
        return res

    def read(self, path):
        data, truncated = self.d.read_all(path, 64 * 1024)
        if truncated:
            raise SystemExit(f"{path} is larger than expected")
        return data


def preload_lines(data):
    return [l for l in data.replace(b"\r", b"").split(b"\n") if l.strip()]


def payload(a):
    build, mods, hook = a.build, a.mods_dir, a.hook_dir
    info = json.loads((build / "build.json").read_text())
    files = {"core.bin": (build / "core.bin").read_bytes(), "mlv2.req": (build / "mlv2.req").read_bytes(),
             "guard": (build / "mlv2_guard_arm").read_bytes()}
    if sha(files["core.bin"]) != info["core"]["sha256"] or sha(files["mlv2.req"]) != info["request"]["sha256"]:
        raise SystemExit("build.json does not match core.bin / mlv2.req")
    for name in a.mod_files:
        files["mods/" + name] = (mods / name).read_bytes()
    files["boot.sh"] = (hook / "boot.sh").read_bytes()
    files["boot_hook.so"] = (hook / "mlv2_boot_hook.so").read_bytes()
    files["util"] = (hook / "mlv2_boot_util").read_bytes()
    return files


def du_kb(c, path):
    """KiB used under path, or None. The camera's BusyBox has no tail: parse here."""
    lines = [l.split() for l in c.ex(f"du -sk {path} 2>/dev/null").splitlines()]
    last = next((l for l in reversed(lines) if l and l[0].isdigit()), None)
    if last:
        return int(last[0])
    # No du either: add up file sizes from ls -lR (plus one 16 KiB cluster each).
    out = c.ex(f"ls -lR {path} 2>/dev/null")
    if not out.strip() or "not found" in out:
        return None
    total = 0
    for l in out.splitlines():
        f = l.split()
        if len(f) >= 5 and f[0][:1] in "-d" and f[4].isdigit():
            total += int(f[4]) // 1024 + 16
    return total


def free_kb(c):
    """vfat free space without df: partition size minus du of the mount."""
    parts = c.ex("cat /proc/partitions")
    size = next((int(l.split()[2]) for l in parts.splitlines()
                 if len(l.split()) == 4 and l.split()[3] == "nflasha2"), None)
    used = du_kb(c, "/setting")
    if size is None or used is None:
        return None
    return size - used


def install(c, a, R):
    files = payload(a)
    total_kb = sum(len(v) for v in files.values()) // 1024 + 1
    R["payload"] = {k: {"bytes": len(v), "sha256": sha(v)} for k, v in files.items()}

    preload = c.read(PRELOAD)
    R["preload_before"] = preload.decode(errors="replace")
    lines = preload_lines(preload)
    if LAUNCHER_LINE not in lines:
        raise SystemExit(f"{PRELOAD} has no {LAUNCHER_LINE.decode()}: the debugger is not set up the "
                         "expected way; nothing changed")
    if any(l not in (LAUNCHER_LINE, HOOK_LINE) for l in lines):
        raise SystemExit(f"{PRELOAD} has unknown entries {lines}; nothing changed")
    ims = c.ex("for p in /proc/[0-9]*; do [ \"$(cat $p/comm 2>/dev/null)\" = im.elf ] && echo ${p#/proc/}; done").split()
    if len(ims) != 1:
        raise SystemExit(f"im.elf processes: {ims}; nothing changed")

    free = free_kb(c)
    R["free_kb"] = free
    old_kb = du_kb(c, CAM) or 0
    if free is None and not a.skip_space_check:
        raise SystemExit("cannot measure free space in /setting (no df/du); rerun with --skip-space-check")
    if free is not None and free + old_kb < total_kb + MIN_FREE_KB:
        raise SystemExit(f"/setting free {free} KiB, need {total_kb + MIN_FREE_KB}; nothing changed")

    # 1. Stage the new tree and check it on the camera.
    c.ex(f"rm -rf {NEW} {OLD}; mkdir -p {NEW}/mods && echo MK_OK", ok="MK_OK")
    for name, data in files.items():
        c.push(f"{NEW}/{name}", data)
    # The camera has no sha256sum: CRC-32 + size, checked by our own util.
    manifest = "".join(f"{zlib.crc32(v) & 0xFFFFFFFF:08x} {len(v)} {k}\n" for k, v in files.items())
    c.push(f"{NEW}/MANIFEST", manifest.encode())
    c.ex(f"chmod 700 {NEW}/guard {NEW}/boot.sh {NEW}/util; chmod 644 {NEW}/boot_hook.so; echo CH_OK", ok="CH_OK")
    out = c.ex(f"cd {NEW} && ./util check MANIFEST && echo SUMS_OK")
    if "SUMS_OK" not in out or "BAD" in out:
        raise SystemExit(f"files on the camera do not match:\n{out}")
    # The hook must load into a normal process and leave it alone.
    smoke = c.ex(f"LD_PRELOAD={NEW}/boot_hook.so cat /proc/self/maps | grep -c boot_hook.so; "
                 f"LD_PRELOAD={NEW}/boot_hook.so cat /dev/null; echo SMOKE_RC=$?")
    R["smoke"] = smoke
    if "SMOKE_RC=0" not in smoke or not smoke.strip().splitlines()[0].strip().isdigit() \
            or int(smoke.strip().splitlines()[0]) < 1:
        raise SystemExit(f"hook did not load cleanly on the camera; nothing enabled\n{smoke}")

    # 2. Keep the very first ld.so.preload as the rollback reference.
    if "HAVE" in c.ex(f"[ -f {CAM}/ld.so.preload.before ] && echo HAVE"):
        c.ex(f"cat {CAM}/ld.so.preload.before > {NEW}/ld.so.preload.before && echo CP_OK", ok="CP_OK")
    else:
        c.push(f"{NEW}/ld.so.preload.before", preload)
    stamp = time.strftime("%Y%m%d-%H%M%S")
    (a.hook_dir / f"ld.so.preload.before-{stamp}").write_bytes(preload)

    # 3. Swap trees, then add the preload line.
    c.ex(f"if [ -d {CAM} ]; then mv {CAM} {OLD}; fi; mv {NEW} {CAM} && rm -rf {OLD} && echo SWAP_OK",
         ok="SWAP_OK")
    if HOOK_LINE not in lines:
        want = b"\n".join(lines + [HOOK_LINE]) + b"\n"
        c.push(PRELOAD + ".new", want)
        c.ex(f"mv -f {PRELOAD}.new {PRELOAD} && echo PL_OK", ok="PL_OK")
        if c.read(PRELOAD) != want:
            raise SystemExit(f"{PRELOAD} read-back mismatch: run 'status' and 'uninstall'")
    R["preload_after"] = c.read(PRELOAD).decode(errors="replace")
    R["installed"] = True

    if a.selftest:
        selftest(c, R)


def selftest(c, R):
    """Run boot.sh now. With the loader already in RAM it stops at 'DONE'; on a fresh boot it installs."""
    c.ex("rm -rf /tmp_bt/mlv2boot.lock /tmp_bt/mlv2boot.log; "
         f"(cd / && sh {CAM}/boot.sh </dev/null >/dev/null 2>&1 &) ; echo STARTED", ok="STARTED")
    deadline = time.time() + 120
    log = ""
    while time.time() < deadline:
        time.sleep(3)
        log = c.ex("cat /tmp_bt/mlv2boot.log 2>/dev/null")
        if any(k in log for k in ("DONE", "SKIP", "FAILED", "SETTLED")):
            break
    R["selftest_log"] = log
    print(log)


def change_preload_without_hook(c, R):
    preload = c.read(PRELOAD)
    lines = preload_lines(preload)
    if HOOK_LINE not in lines:
        return
    want = b"\n".join(l for l in lines if l != HOOK_LINE) + b"\n" if len(lines) > 1 else b""
    c.push(PRELOAD + ".new", want)
    c.ex(f"mv -f {PRELOAD}.new {PRELOAD} && echo PL_OK", ok="PL_OK")
    if c.read(PRELOAD) != want:
        raise SystemExit(f"{PRELOAD} read-back mismatch")
    before = c.ex(f"cat {CAM}/ld.so.preload.before 2>/dev/null")
    R["matches_first_backup"] = before.encode() == want
    if before and before.encode() != want:
        print(f"note: {PRELOAD} now differs from the copy taken at first install:\n{before}")


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("action", choices=["status", "install", "disable", "enable", "uninstall", "selftest"])
    ap.add_argument("--build", type=Path, default=ROOT / "artifacts/tests/mlv2-layout-build-5")
    ap.add_argument("--mods-dir", type=Path, default=ROOT / "artifacts/tests/wifisync-build-8257-trim")
    ap.add_argument("--mod-files", nargs="+", default=["WiFiSync.mod", "wifisync.cfg", "wifisync_dhcpc"])
    ap.add_argument("--hook-dir", type=Path, default=ROOT / "artifacts/tests/mlv2-boot-persist-1")
    ap.add_argument("--selftest", action="store_true", help="after install, run boot.sh once now")
    ap.add_argument("--skip-space-check", action="store_true")
    a = ap.parse_args()
    R = {"action": a.action, "time": time.strftime("%Y-%m-%d %H:%M:%S"), "steps": []}
    try:
        with connect("extcmd") as d:
            c = Cam(d, R)
            if a.action == "install":
                try:
                    install(c, a, R)
                except SystemExit:
                    if not R.get("installed"):
                        c.ex(f"rm -rf {NEW}")         # a refused install leaves no staging tree
                    raise
            elif a.action == "selftest":
                selftest(c, R)
            elif a.action == "disable":
                c.ex(f": > {DISABLE} && echo OFF_OK", ok="OFF_OK")
            elif a.action == "enable":
                c.ex(f"rm -f {DISABLE} {CAM}/boot_failed {CAM}/boot_pending && echo ON_OK", ok="ON_OK")
            elif a.action == "uninstall":
                change_preload_without_hook(c, R)
                c.ex(f"rm -rf {CAM} {NEW} {OLD} {DISABLE} && echo RM_OK", ok="RM_OK")
                R["uninstalled"] = True
            R["status"] = c.ex(
                f"echo '== {PRELOAD}'; cat {PRELOAD}; echo '== flags'; "
                f"for f in {DISABLE} {CAM}/boot_failed {CAM}/boot_pending; do [ -e $f ] && echo $f; done; "
                f"echo '== {CAM}'; ls -l {CAM} {CAM}/mods 2>&1; echo '== boot log'; "
                "cat /tmp_bt/mlv2boot.log 2>/dev/null; cat /proc/uptime")
    finally:
        a.hook_dir.mkdir(parents=True, exist_ok=True)
        out = a.hook_dir / f"receipt-{a.action}-{time.strftime('%Y%m%d-%H%M%S')}.json"
        out.write_text(json.dumps(R, indent=2) + "\n", encoding="utf-8")
    print(R.get("status", ""))
    print("receipt:", out)


if __name__ == "__main__":
    main()
