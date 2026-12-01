#!/bin/bash
# Build the persistent-boot hook for the camera: build.sh OUT_DIR
set -euo pipefail
D=$(cd "$(dirname "$0")" && pwd)
OUT=${1:?out dir}
mkdir -p "$OUT"
CC=${CC:-arm-linux-gnueabi-gcc}
FLAGS=(-O2 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector
       -Wall -Wextra -Werror -march=armv7-a -mfloat-abi=softfp -nostdlib -fPIC -shared
       -Wl,-soname,mlv2_boot_hook.so,-Bsymbolic,-z,defs,-z,noexecstack,--build-id=none,-z,max-page-size=4096,--hash-style=both)

"$CC" "${FLAGS[@]}" "$D/mlv2_boot_hook.c" -lgcc -o "$OUT/mlv2_boot_hook.so"
arm-linux-gnueabi-strip -s "$OUT/mlv2_boot_hook.so"
# The camera's BusyBox has no sha256sum/cp/tail: boot.sh uses this instead.
"$CC" -marm -march=armv7-a -mfloat-abi=soft -Os -ffreestanding -fno-builtin -nostdlib -nostartfiles     -static -fno-stack-protector -Wall -Wextra -Werror -Wl,-e,_start -Wl,--build-id=none     "$D/mlv2_boot_util.c" -lgcc -o "$OUT/mlv2_boot_util"
arm-linux-gnueabi-strip -s "$OUT/mlv2_boot_util"
cp "$D/boot.sh" "$OUT/boot.sh"
(cd "$OUT" && sha256sum mlv2_boot_hook.so mlv2_boot_util boot.sh > hook.sha256)
