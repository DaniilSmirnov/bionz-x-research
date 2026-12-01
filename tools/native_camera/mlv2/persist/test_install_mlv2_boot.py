"""Host test of tools/research/install_mlv2_boot.py against a fake camera.

The fake debugger runs every exec under BusyBox sh with /setting, /etc,
/tmp_bt and /proc/partitions mapped into a temp root; LD_PRELOAD smoke
commands get the answer a working hook gives.

    python3 tools/native_camera/mlv2/persist/test_install_mlv2_boot.py
"""
import contextlib
import hashlib
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[4]
sys.path.insert(0, str(ROOT))
import tools.research.install_mlv2_boot as inst  # noqa: E402

BB = shutil.which("busybox")
fails = 0


def check(name, cond, detail=""):
    global fails
    print(("ok   " if cond else "FAIL ") + name + ("" if cond or not detail else f"  ({detail})"))
    fails += 0 if cond else 1


class FakeDebugger:
    def __init__(self, root, smoke_ok=True):
        self.root, self.smoke_ok, self.log = root, smoke_ok, []

    def _map(self, s):
        return re.sub(r"(?<![\w/])/(setting|etc|tmp_bt)(?=[/\s;'\"]|$)", lambda m: f"{self.root}/{m.group(1)}", s) \
            .replace("/proc/partitions", f"{self.root}/partitions") \
            .replace("./util ", "qemu-arm ./util ")

    def _path(self, p):
        return Path(self._map(p))

    def request(self, op, payload=b"", arg0=0, arg1=0):
        cmd = payload.decode()
        self.log.append(cmd)
        if cmd.startswith("LD_PRELOAD="):
            out = "1\nSMOKE_RC=0\n" if self.smoke_ok else "0\nSMOKE_RC=0\n"
            return {"status": 0, "flags": 0, "payload": out.encode()}
        if "/proc/[0-9]*" in cmd:
            return {"status": 0, "flags": 0, "payload": b"152\n"}
        p = subprocess.run([BB, "sh", "-c", self._map(cmd)], capture_output=True, timeout=30)
        return {"status": 0, "flags": 0, "payload": p.stdout + p.stderr}

    def push(self, path, data):
        f = self._path(path)
        f.write_bytes(data)
        return {"bytes": len(data), "sha256": hashlib.sha256(data).hexdigest(), "readback_verified": True}

    def read_all(self, path, limit):
        d = self._path(path).read_bytes()
        return d[:limit], len(d) > limit


def camera(preload=b"/setting/usb_debug_launcher.so\n"):
    r = Path(tempfile.mkdtemp(prefix="fakecam-"))
    for d in ("setting", "etc", "tmp_bt"):
        (r / d).mkdir()
    (r / "etc/ld.so.preload").write_bytes(preload)
    (r / "setting/usb_debug_launcher.so").write_bytes(b"x" * 6284)
    (r / "setting/Backup.bin").write_bytes(b"B" * 4096)
    (r / "partitions").write_text("major minor  #blocks  name\n\n 179 2 16384 nflasha2\n 179 10 4096 nflasha10\n")
    return r


def build_inputs():
    b = Path(tempfile.mkdtemp(prefix="inputs-"))
    core, req = b"CORE" * 300, b"REQ" * 100
    (b / "core.bin").write_bytes(core); (b / "mlv2.req").write_bytes(req)
    (b / "mlv2_guard_arm").write_bytes(b"\x7fELF" + b"G" * 5000)
    (b / "build.json").write_text(json.dumps({"core": {"sha256": hashlib.sha256(core).hexdigest()},
                                              "request": {"sha256": hashlib.sha256(req).hexdigest()}}))
    m = b / "mods"; m.mkdir()
    for n in ("WiFiSync.mod", "wifisync.cfg", "wifisync_dhcpc"):
        (m / n).write_bytes(n.encode() * 10)
    h = b / "hook"; h.mkdir()
    (h / "boot.sh").write_bytes((ROOT / "tools/native_camera/mlv2/persist/boot.sh").read_bytes())
    (h / "mlv2_boot_hook.so").write_bytes(b"\x7fELF" + b"H" * 100)
    shutil.copy(os.environ["MLV2_BOOT_UTIL"], h / "mlv2_boot_util")
    return b


def run(action, cam, inputs, *extra, smoke_ok=True):
    fake = FakeDebugger(cam, smoke_ok)

    @contextlib.contextmanager
    def connect(_):
        yield fake
    inst.connect = connect
    argv = ["x", action, "--build", str(inputs), "--mods-dir", str(inputs / "mods"),
            "--hook-dir", str(inputs / "hook"), *extra]
    old, sys.argv = sys.argv, argv
    err = None
    try:
        with contextlib.redirect_stdout(open(os.devnull, "w")):
            inst.main()
    except SystemExit as e:
        err = str(e)
    finally:
        sys.argv = old
    return err, fake


inputs = build_inputs()

# Install.
cam = camera()
err, fake = run("install", cam, inputs)
check("install: no error", err is None, err)
check("install: preload has launcher then hook",
      (cam / "etc/ld.so.preload").read_bytes() == b"/setting/usb_debug_launcher.so\n/setting/mlv2/boot_hook.so\n",
      (cam / "etc/ld.so.preload").read_bytes())
s = cam / "setting/mlv2"
check("install: tree in place", sorted(p.name for p in s.iterdir()) ==
      sorted(["MANIFEST", "boot.sh", "boot_hook.so", "core.bin", "guard", "ld.so.preload.before",
              "mlv2.req", "mods", "util"]), sorted(p.name for p in s.iterdir()))
check("install: backup is the original preload",
      (s / "ld.so.preload.before").read_bytes() == b"/setting/usb_debug_launcher.so\n")
check("install: no staging dirs left", not (cam / "setting/mlv2.new").exists() and
      not (cam / "setting/mlv2.old").exists())
check("install: guard executable", os.stat(s / "guard").st_mode & 0o100)
sums = subprocess.run([BB, "sh", "-c", f"cd {s} && qemu-arm ./util check MANIFEST"], capture_output=True, text=True)
check("install: MANIFEST verifies with util", sums.returncode == 0 and sums.stdout.count("OK ") == 9,
      sums.stdout + sums.stderr)
check("install: Sony files untouched", (cam / "setting/Backup.bin").read_bytes() == b"B" * 4096)
check("install: local receipt + preload copy",
      list((inputs / "hook").glob("receipt-install-*.json")) and list((inputs / "hook").glob("ld.so.preload.before-*")))

# Re-install (update): one hook line, first backup kept.
(s / "boot_failed").write_text("")
err, _ = run("install", cam, inputs)
check("reinstall: no error", err is None, err)
check("reinstall: single hook line", (cam / "etc/ld.so.preload").read_bytes().count(b"boot_hook.so") == 1)
check("reinstall: first backup kept",
      (s / "ld.so.preload.before").read_bytes() == b"/setting/usb_debug_launcher.so\n")
check("reinstall: flags reset", not (s / "boot_failed").exists())

# Disable / enable.
err, _ = run("disable", cam, inputs)
check("disable: flag file", err is None and (cam / "setting/disable_mlv2_boot").exists(), err)
(s / "boot_failed").write_text(""); (s / "boot_pending").write_text("2\n")
err, _ = run("enable", cam, inputs)
check("enable: all flags gone", err is None and not (cam / "setting/disable_mlv2_boot").exists() and
      not (s / "boot_failed").exists() and not (s / "boot_pending").exists(), err)

# Uninstall.
err, _ = run("uninstall", cam, inputs)
check("uninstall: no error", err is None, err)
check("uninstall: preload back to original",
      (cam / "etc/ld.so.preload").read_bytes() == b"/setting/usb_debug_launcher.so\n",
      (cam / "etc/ld.so.preload").read_bytes())
check("uninstall: /setting/mlv2 gone", not s.exists())
check("uninstall: debugger files kept", (cam / "setting/usb_debug_launcher.so").exists())
err, _ = run("uninstall", cam, inputs)
check("uninstall twice: harmless", err is None and
      (cam / "etc/ld.so.preload").read_bytes() == b"/setting/usb_debug_launcher.so\n", err)

# Refusals leave the camera as it was.
cam = camera(preload=b"/setting/something_else.so\n")
err, _ = run("install", cam, inputs)
check("unknown preload: refused", err and "has no" in err, err)
check("unknown preload: nothing written", not (cam / "setting/mlv2").exists() and
      not (cam / "setting/mlv2.new").exists())

cam = camera()
err, _ = run("install", cam, inputs, smoke_ok=False)
check("hook smoke fails: refused", err and "did not load" in err, err)
check("hook smoke fails: preload untouched",
      (cam / "etc/ld.so.preload").read_bytes() == b"/setting/usb_debug_launcher.so\n")
check("hook smoke fails: not swapped in, staging removed", not (cam / "setting/mlv2").exists() and not (cam / "setting/mlv2.new").exists())

cam = camera(); (cam / "partitions").write_text(" 179 2 100 nflasha2\n")
err, _ = run("install", cam, inputs)
check("no space: refused", err and "free" in err, err)
check("no space: nothing written", not (cam / "setting/mlv2.new").exists() and not (cam / "setting/mlv2").exists())

cam = camera()
(inputs / "core.bin").write_bytes(b"tampered")
err, _ = run("install", cam, inputs)
check("bad build.json match: refused", err and "build.json" in err, err)

print("all installer checks passed" if not fails else f"{fails} FAILED")
sys.exit(1 if fails else 0)
