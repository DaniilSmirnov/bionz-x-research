#!/bin/sh
# Persistent WiFiSync / Mod Loader v2 start (ILCE-6400 retail 2.00).
#
# Started once per boot by mlv2_boot_hook.so (from /etc/ld.so.preload) when
# the USB debugger daemon starts. Does in the camera what
# wifisync_push_net.sh does over USB: copies Mod Loader v2's core and the
# mods kept in /setting/mlv2 into /tmp_bt and runs the guard's "install".
# Nothing outside RAM changes, except the small files in /setting/mlv2 below.
#
# Off switches (any one is enough; checked at every boot):
#   /setting/disable_mlv2_boot      set by hand (or install_mlv2_boot.py disable)
#   /setting/mlv2/boot_failed       set by this script after two starts in a row
#                                   that did not live SETTLE seconds past install
# Log: /tmp_bt/mlv2boot.log (RAM). /setting is vfat and also holds Sony's
# Backup.bin, so a boot writes there only boot_pending (set, then removed).
# Written for the camera's BusyBox ash, which lacks sha256sum, tail, cp and
# maybe sync/sleep: those go through mlv2_boot_util (util, next to this file).

R=${MLV2_TEST_ROOT:-}
P=$R/setting/mlv2
T=$R/tmp_bt
LOG=$T/mlv2boot.log
PENDING=$P/boot_pending
FAILED=$P/boot_failed
SETTLE=${MLV2_SETTLE:-30}
WAIT=${MLV2_WAIT:-180}
QUIET=${MLV2_QUIET:-10}
STRIKES=2
STOCK='STATE hooks=stock v1_build=-1 shim=zero'

up() { u=; read u rest < "$R/proc/uptime" 2>/dev/null; echo "${u:-?}"; }
log() { echo "$(up) $*" >> "$LOG"; }
U=$P/util
nap() { [ -n "$MLV2_TEST_ROOT" ] || "$U" sleep "$1"; }
flush() { "$U" sync; }

[ -e "$R/setting/disable_mlv2_boot" ] && exit 0
[ -d "$P" ] || exit 0

# /tmp_bt is mounted a little after the debugger starts.
i=0
until grep -q ' /tmp_bt tmpfs rw[, ]' "$R/proc/mounts" 2>/dev/null; do
    i=$((i + 1)); [ "$i" -le "$WAIT" ] || exit 0
    nap 1
done
mkdir "$T/mlv2boot.lock" 2>/dev/null || exit 0
log "boot.sh start"

if [ -e "$FAILED" ]; then
    log "SKIP boot_failed is set: delete $FAILED (or install_mlv2_boot.py enable) to try again"
    exit 0
fi
n=0
[ -e "$PENDING" ] && read n rest < "$PENDING"
case "$n" in ''|*[!0-9]*) n=$STRIKES ;; esac
if [ "$n" -ge "$STRIKES" ]; then
    mv -f "$PENDING" "$FAILED"; flush
    log "SKIP $n starts in a row ended within ${SETTLE}s of install: boot_failed set, camera left stock"
    exit 0
fi

# Exactly one im.elf, with both libraries the shim hooks already mapped.
i=0
while :; do
    pid=; count=0
    for c in "$R"/proc/[0-9]*/comm; do
        [ -r "$c" ] || continue
        read name rest < "$c" 2>/dev/null
        if [ "$name" = im.elf ]; then
            count=$((count + 1)); d=${c%/comm}; pid=${d##*/}
        fi
    done
    if [ "$count" = 1 ] && grep -q '/libtestcmd\.so$' "$R/proc/$pid/maps" 2>/dev/null &&
        grep -q '/viewUnified2\.so$' "$R/proc/$pid/maps" 2>/dev/null; then
        break
    fi
    i=$((i + 1)); [ "$i" -le "$WAIT" ] || { log "SKIP im.elf not ready (count=$count)"; exit 0; }
    nap 1
done
log "im.elf pid=$pid ready; quiet ${QUIET}s"
nap "$QUIET"

# Payload integrity (flash): every file listed, every hash right.
if ! (cd "$P" && "$U" check MANIFEST) >> "$LOG" 2>&1; then
    log "SKIP payload hash mismatch, nothing installed"
    exit 0
fi

out=$("$P/guard" check "$P/mlv2.req" 2>&1)
echo "$out" >> "$LOG"
case "$out" in
    *"STATE hooks=v2 "*) log "DONE loader already in RAM"; exit 0 ;;
    *"$STOCK"*) ;;
    *) log "SKIP hooks not stock, nothing installed"; exit 0 ;;
esac

# Stage core and mods first (temp + rename), as install_mlv2.py does.
mkdir -p "$T/mlv2" "$T/mods"
cat "$P/core.bin" > "$T/mlv2/core.bin.tmp" && mv -f "$T/mlv2/core.bin.tmp" "$T/mlv2/core.bin" ||
    { log "SKIP core copy failed"; exit 0; }
for f in "$P"/mods/*; do
    [ -f "$f" ] || continue
    b=${f##*/}
    cat "$f" > "$T/mods/$b.tmp" && mv -f "$T/mods/$b.tmp" "$T/mods/$b" || { log "SKIP copy $b failed"; exit 0; }
    case "$b" in *.mod|*.cfg|*.txt) chmod 600 "$T/mods/$b" ;; *) chmod 700 "$T/mods/$b" ;; esac
done

echo $((n + 1)) > "$PENDING"; flush
tries=0
while :; do
    tries=$((tries + 1))
    out=$("$P/guard" install "$P/mlv2.req" 2>&1); rc=$?
    echo "$out" >> "$LOG"
    case "$out" in
        *"MLV2_RESULT=-17 "*) [ "$tries" -lt 5 ] && { log "guard busy, retry $tries"; nap 2; continue; } ;;
    esac
    break
done
case "$rc:$out" in
    0:*INSTALLED*) log "INSTALLED after $tries try(s)" ;;
    *) log "FAILED guard rc=$rc"; rm -f "$PENDING"; flush; exit 0 ;;
esac

nap "$SETTLE"
rm -f "$PENDING"; flush
log "SETTLED ${SETTLE}s after install"
