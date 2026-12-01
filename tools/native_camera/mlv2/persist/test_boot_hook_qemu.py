"""Load mlv2_boot_hook.so into real ARM processes (qemu-arm user mode, LD_PRELOAD).

    python3 tools/native_camera/mlv2/persist/test_boot_hook_qemu.py

Builds a test copy of the hook whose target, worker and off switch point
into a temp directory, plus two small dynamic ARM programs: "target"
(stands in for the debugger daemon) and "other" (any other process).
Checks: only the target starts the worker, the off switch and a missing
worker keep it silent, and the host process itself always exits normally
and at once (the worker runs detached). The camera build is checked for
having no imports.
"""
import os
import shutil
import subprocess
import sys
import tempfile
import time
from pathlib import Path

HERE = Path(__file__).resolve().parent
SYSROOT = "/usr/arm-linux-gnueabi"
CC = "arm-linux-gnueabi-gcc"
fails = 0


def check(name, cond, detail=""):
    global fails
    print(("ok   " if cond else "FAIL ") + name + ("" if cond or not detail else f"  ({detail})"))
    fails += 0 if cond else 1


tmp = Path(tempfile.mkdtemp(prefix="mlv2hook-"))
prog = tmp / "prog.c"
prog.write_text('#include <stdio.h>\nint main(void){puts("host-ran");return 7;}\n')
for name in ("target", "other"):
    subprocess.run([CC, "-O2", str(prog), "-o", str(tmp / name)], check=True)
marker, flag, worker = tmp / "worker.ran", tmp / "disable", tmp / "worker.sh"
worker.write_text(f'#!/bin/sh\necho "$0 $PATH" > {marker}\n')

FLAGS = ["-O2", "-ffreestanding", "-fno-builtin", "-fno-stack-protector", "-Wall", "-Wextra", "-Werror",
         "-march=armv7-a", "-mfloat-abi=softfp", "-nostdlib", "-fPIC", "-shared",
         "-Wl,-Bsymbolic,-z,defs,-z,noexecstack,--build-id=none", str(HERE / "mlv2_boot_hook.c"), "-lgcc"]
hook = tmp / "hook.so"
subprocess.run([CC, *FLAGS, f'-DTARGET_EXE="{tmp / "target"}"', f'-DDISABLE_FLAG="{flag}"',
                f'-DWORKER="{worker}"', '-DMLV2_BOOT_ANY_UID', "-o", str(hook)], check=True)

camera = tmp / "camera.so"
subprocess.run([CC, *FLAGS, "-o", str(camera)], check=True)
dyn = subprocess.run(["arm-linux-gnueabi-readelf", "-d", "--dyn-syms", str(camera)],
                     capture_output=True, text=True).stdout
check("camera build: no NEEDED libraries", "NEEDED" not in dyn)
check("camera build: no undefined symbols", " UND " not in dyn.replace("0 NOTYPE  LOCAL  DEFAULT  UND", ""), dyn)


def run(exe):
    marker.unlink(missing_ok=True)
    t0 = time.time()
    p = subprocess.run(["qemu-arm", "-L", SYSROOT, "-E", f"LD_PRELOAD={hook}", str(tmp / exe)],
                       capture_output=True, text=True, timeout=20)
    dt = time.time() - t0
    for _ in range(40):
        if marker.exists():
            break
        time.sleep(0.05)
    return p, dt, marker.read_text() if marker.exists() else None


p, dt, m = run("target")
check("target: host process ran and kept its exit code", p.returncode == 7 and "host-ran" in p.stdout,
      f"rc={p.returncode} out={p.stdout!r} err={p.stderr!r}")
check("target: worker started", m is not None)
check("target: worker got the fixed PATH", m is not None and "/usr/bin:/bin:/sbin:/usr/sbin" in m, m)
check("target: did not wait for the worker", dt < 5, f"{dt:.1f}s")

p, dt, m = run("other")
check("other process: runs normally", p.returncode == 7 and "host-ran" in p.stdout, p.stderr)
check("other process: no worker", m is None)

flag.write_text("")
p, dt, m = run("target")
check("off switch: target runs normally", p.returncode == 7)
check("off switch: no worker", m is None)
flag.unlink()

worker.rename(tmp / "worker.gone")
p, dt, m = run("target")
check("missing worker: target runs normally", p.returncode == 7 and "host-ran" in p.stdout)
check("missing worker: nothing started", m is None)

shutil.rmtree(tmp, ignore_errors=True)
print("all hook checks passed" if not fails else f"{fails} FAILED")
sys.exit(1 if fails else 0)
