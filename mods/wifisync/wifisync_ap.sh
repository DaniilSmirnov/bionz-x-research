#!/bin/sh
# WiFiSync 5 GHz AP control. RAM-only: every write stays in /tmp_bt/wifisync.
set -u
DIR=/tmp_bt/wifisync
CFG=$DIR/wifisync.cfg
IFACE=wlan0
LOG=$DIR/ap.log
STATE=$DIR/ap.state
PROC=/proc
IP=192.168.122.1
say() { echo "[wifisync] $*" >> "$LOG"; }
val() {
  key=$1
  while IFS='=' read -r k v; do
    [ "$k" = "$key" ] && { echo "$v"; return 0; }
  done < "$CFG"
  return 1
}
# Station-mode keys (mode=, sta_*), written by the mod next to the config.
STA_CFG=$DIR/sta.cfg
# The last line of a key wins: the mod appends the submenu choices.
sval() {
  key=$1 found=
  [ -f "$STA_CFG" ] || return 1
  while IFS='=' read -r k v; do
    [ "$k" = "$key" ] && found=1 && out=$v
  done < "$STA_CFG"
  [ -n "$found" ] && echo "$out"
}
loaded() { grep -q "^$1 " /proc/modules 2>/dev/null; }
ins_if() {
  loaded "$1" && return 0
  insmod "$2" $3 2>>"$LOG"
}
# The pid in our pidfile, only while it is still that daemon ($2): a daemon
# that died on its own leaves its pidfile, and the pid may be reused.
ours() {
  [ -f "$1" ] || return 1
  pid=$(cat "$1" 2>/dev/null)
  case "$pid" in ''|*[!0-9]*) return 1 ;; esac
  read -r comm 2>/dev/null < "$PROC/$pid/comm" || return 1
  [ "$comm" = "$2" ]
}
# Only the daemons this script started (their pidfiles in $DIR): Sony's own
# wpa_supplicant and dhcpd are never ours to stop. SIGTERM to both, one
# pause for both (it is on the camera's menu thread at OFF), then SIGKILL to
# any still there.
stop_user() {
  t=0
  ours "$DIR/dhcpd.pid" dhcpd && { kill "$pid" 2>/dev/null; t=1; }
  ours "$DIR/dhcpc.pid" udhcpc && { kill "$pid" 2>/dev/null; t=1; }
  ours "$DIR/dhcpc.pid" dhclient && { kill "$pid" 2>/dev/null; t=1; }
  ours "$DIR/wpa.pid" wpa_supplicant && { kill "$pid" 2>/dev/null; t=1; }
  [ "$t" = 1 ] && sleep 1
  ours "$DIR/dhcpd.pid" dhcpd && kill -9 "$pid" 2>/dev/null
  ours "$DIR/wpa.pid" wpa_supplicant && kill -9 "$pid" 2>/dev/null
  ours "$DIR/dhcpc.pid" udhcpc && kill -9 "$pid" 2>/dev/null
  ours "$DIR/dhcpc.pid" dhclient && kill -9 "$pid" 2>/dev/null
  rm -f "$DIR/dhcpd.pid" "$DIR/wpa.pid" "$DIR/dhcpc.pid"
  ifconfig "$IFACE" down 2>/dev/null
}
# Sony's own Wi-Fi holds the chip: bcmdhd is loaded and ap.sh did not load it.
sony_holds_chip() { loaded bcmdhd && [ ! -f "$DIR/owned" ]; }
# Run "$@" until it succeeds or about $1 ms have passed, $2 ms apart. Without
# usleep in this BusyBox each pause is a whole second and counts as one, so
# the waits of `up` stay inside the mod's 30 s cap either way.
retry_ms() {
  left=$1; step=$2; shift 2
  while :; do
    "$@" && return 0
    [ "$left" -gt 0 ] || return 1
    if usleep $((step * 1000)) 2>/dev/null; then
      left=$((left - step))
    else
      sleep 1; left=$((left - 1000))
    fi
  done
}
wlan_present() { [ -d /sys/class/net/$IFACE ]; }
ap_completed() {
  wpa_cli -p "$DIR/ctrl" -i "$IFACE" status 2>/dev/null | grep -q 'wpa_state=COMPLETED'
}
down() {
  say down
  if sony_holds_chip; then
    say "down skipped: Sony WiFi holds the chip"
    return 0
  fi
  stop_user
  if [ -f "$DIR/owned" ]; then
    for m in bcmdhd mmcioWrapper mmc_core cfg80211 compat wlanIrq; do
      loaded "$m" && rmmod "$m" 2>>"$LOG" || true
    done
  fi
  rm -f "$DIR/owned" "$DIR/opmode"
  echo 'state=OFF' > "$STATE" 2>/dev/null
  return 0
}
# /tmp_bt is a 1 MiB tmpfs: each `up` starts a new ap.log and wpa.log and
# keeps the previous one (the mod also empties them past 64 KiB).
rotate() { [ -f "$1" ] && mv -f "$1" "$1.1"; return 0; }
# Load the Wi-Fi modules with bcmdhd in op_mode $2 (2 = AP, 1 = station).
# bcmdhd that we loaded earlier in the other mode is unloaded first.
load_wlan() {
  if [ -f "$DIR/opmode" ] && [ "$(cat "$DIR/opmode" 2>/dev/null)" != "$2" ] && loaded bcmdhd; then
    stop_user
    rmmod bcmdhd 2>>"$LOG" || { say "rmmod_bcmdhd_failed"; return 1; }
  fi
  if [ ! -d /sys/class/net/$IFACE ]; then
    ins_if wlanIrq /usr/kmod/wlanIrq.ko "" || return 1
    ins_if compat /usr/kmod/compat.ko "" || return 1
    ins_if cfg80211 /usr/kmod/cfg80211.ko "" || return 1
    ins_if mmc_core /usr/kmod/mmc_core.ko "" || return 1
    ins_if mmcioWrapper /usr/kmod/mmcioWrapper.ko "" || return 1
    ins_if bcmdhd /usr/kmod/bcmdhd.ko "firmware_path=/usr/wlan/bcm/bcm4339.bin nvram_path=/usr/share/network/nvram/$1 op_mode=$2" || return 1
    retry_ms 3000 100 wlan_present || { say wlan0_missing; return 1; }
  fi
  echo "$2" > "$DIR/opmode"
}
# Associated and keyed: wpa_cli when the firmware has it, else the carrier
# (operstate goes "up" only after the WPA handshake).
sta_completed() {
  if command -v wpa_cli >/dev/null 2>&1; then
    wpa_cli -p "$DIR/ctrl" -i "$IFACE" status 2>/dev/null | grep -q 'wpa_state=COMPLETED'
  else
    read -r st 2>/dev/null < /sys/class/net/$IFACE/operstate && [ "$st" = up ]
  fi
}
# Shell only: the firmware BusyBox has no sed, head or tail.
wlan_ip() {
  for w in $(ifconfig "$IFACE" 2>/dev/null); do
    case "$w" in addr:[0-9]*) echo "${w#addr:}"; return 0 ;; esac
  done
  return 1
}
# Keep the fields of ap.state (mode, ssid, ip) and change only state=.
set_state() {
  rest=
  if [ -f "$STATE" ]; then
    read -r line < "$STATE"
    for w in $line; do
      case "$w" in state=*) ;; *) rest="$rest $w" ;; esac
    done
  fi
  echo "state=$1$rest" > "$STATE"
}
# Station-mode failure: recorded for the WiFi Status item, then rc.
sta_fail() {
  echo "state=FAIL mode=sta reason=$1 ssid=${ssid:-}" > "$STATE"
  say "sta_fail $1"
  return "$2"
}
have_ip() { [ -n "$(wlan_ip)" ]; }
# Station mode: join an existing network (a phone hotspot, a home router)
# instead of starting the AP. The phone or PC then finds the camera on that
# network (the PC client: --discover). Same caps as `up`: within 30 s.
sta_up() {
  # Network 1 is sta_ssid/sta_psk; 2..4 are sta_ssid_N/sta_psk_N (submenu).
  net=$(sval sta_net) || net=1
  case "$net" in 2|3|4) sfx=_$net ;; *) sfx= ;; esac
  ssid=$(sval "sta_ssid$sfx") || sta_fail config 6 || return 6
  psk=$(sval "sta_psk$sfx") || psk=
  sip=$(sval sta_ip) || sip=
  smask=$(sval sta_mask) || smask=255.255.255.0
  sgw=$(sval sta_gw) || sgw=
  nvram=$(val nvram) || nvram=high/bcm4339_H_14.txt
  country=$(val country) || country=
  [ -n "$ssid" ] || { sta_fail config 6; return 6; }
  case ${#psk} in 0) ;; [8-9]|[1-5][0-9]|6[0-3]) ;; *) sta_fail config 6; return 6 ;; esac
  if sony_holds_chip; then
    say "busy Sony WiFi ON"
    sta_fail busy 3
    return 3
  fi
  echo "state=JOINING mode=sta ssid=$ssid" > "$STATE"
  : > "$DIR/owned"
  load_wlan "$nvram" 1 || return 1
  stop_user
  ifconfig "$IFACE" 0.0.0.0 up
  printf '1048576\n' | tee /proc/sys/net/core/wmem_max >/dev/null 2>&1 || true
  printf '4096 131072 1048576\n' | tee /proc/sys/net/ipv4/tcp_wmem >/dev/null 2>&1 || true
  wl -i "$IFACE" frameburst 1 >/dev/null 2>&1 || true
  [ -n "$country" ] && wl -i "$IFACE" country "$country" 2>>"$LOG"
  {
    echo "ctrl_interface=$DIR/ctrl"
    echo 'ap_scan=1'
    echo 'network={'
    echo "  ssid=\"$ssid\""
    echo '  scan_ssid=1'
    if [ -n "$psk" ]; then
      echo '  key_mgmt=WPA-PSK'
      echo "  psk=\"$psk\""
    else
      echo '  key_mgmt=NONE'
    fi
    echo '}'
  } > "$DIR/wpa.conf"
  chmod 600 "$DIR/wpa.conf"
  wpa_supplicant -B -Dnl80211 -i "$IFACE" -c "$DIR/wpa.conf" -P "$DIR/wpa.pid" -f "$DIR/wpa.log"
  ours "$DIR/wpa.pid" wpa_supplicant || { say wpa_not_running; return 5; }
  retry_ms 12000 500 sta_completed || { sta_fail assoc 7; return 7; }
  if [ -n "$sip" ]; then
    ifconfig "$IFACE" "$sip" netmask "$smask" up
    [ -n "$sgw" ] && route add default gw "$sgw" "$IFACE" 2>>"$LOG"
  else
    # Our own DHCP client (wifisync_dhcpc; the firmware has none), pushed
    # next to the mod, else the system's udhcpc/dhclient if one exists.
    dc=
    for f in "$DIR/wifisync_dhcpc" /tmp_bt/mods/wifisync_dhcpc; do
      [ -f "$f" ] && { dc=$f; break; }
    done
    if [ -n "$dc" ]; then
      chmod 700 "$dc" 2>/dev/null
      lease=$("$dc" "$IFACE" 10 2>>"$LOG")
      rc=$?
      say "dhcpc rc=$rc $lease"
      [ "$rc" = 0 ] || { sta_fail noip 9; return 9; }
      lip=; lmask=255.255.255.0; lgw=
      for kv in $lease; do
        case "$kv" in
          ip=*) lip=${kv#ip=} ;;
          mask=*) lmask=${kv#mask=} ;;
          router=*) lgw=${kv#router=} ;;
        esac
      done
      [ -n "$lip" ] || { sta_fail noip 9; return 9; }
      ifconfig "$IFACE" "$lip" netmask "$lmask" up
      if [ -n "$lgw" ] && [ "$lgw" != 0.0.0.0 ]; then
        route del default 2>/dev/null
        route add default gw "$lgw" "$IFACE" 2>>"$LOG"
      fi
    elif command -v udhcpc >/dev/null 2>&1; then
      {
        echo '#!/bin/sh'
        echo 'case "$1" in bound|renew)'
        echo '  ifconfig "$interface" "$ip" netmask "${subnet:-255.255.255.0}" up'
        echo '  [ -n "$router" ] && { route del default 2>/dev/null; for r in $router; do route add default gw "$r" "$interface"; break; done; }'
        echo ';; esac'
        echo 'exit 0'
      } > "$DIR/udhcpc.sh"
      chmod 700 "$DIR/udhcpc.sh"
      udhcpc -i "$IFACE" -s "$DIR/udhcpc.sh" -p "$DIR/dhcpc.pid" -b -t 5 -T 2 >>"$LOG" 2>&1
    elif command -v dhclient >/dev/null 2>&1; then
      dhclient -pf "$DIR/dhcpc.pid" -lf "$DIR/dhclient.leases" "$IFACE" >>"$LOG" 2>&1 &
    else
      sta_fail noip 8
      return 8
    fi
    [ -n "$dc" ] || retry_ms 10000 500 have_ip || { sta_fail noip 9; return 9; }
  fi
  ip=$(wlan_ip)
  echo "state=ACTIVE mode=sta ssid=$ssid ip=$ip" > "$STATE"
  say "sta ok $ssid $ip"
  return 0
}
up() {
  rotate "$LOG"
  rotate "$DIR/wpa.log"
  mode=$(sval mode) || mode=ap
  if [ "$mode" = sta ]; then
    sta_up
    return $?
  fi
  ssid=$(val ssid) || ssid=A6400-5G-SYNC
  psk=$(val psk) || psk=a6400-wifisync
  chan=$(val channel) || chan=36
  width=$(val width) || width=80
  nvram=$(val nvram) || nvram=high/bcm4339_H_14.txt
  country=$(val country) || country=
  allow_2g=$(val allow_2g) || allow_2g=0
  case "$chan" in 36|40|44|48) ;; *) say "bad_channel $chan"; return 1 ;; esac
  case "$width" in 20|40|80) ;; *) width=80 ;; esac
  if sony_holds_chip; then
    say "busy Sony WiFi ON"
    return 3
  fi
  : > "$DIR/owned"
  load_wlan "$nvram" 2 || return 1
  stop_user
  ifconfig "$IFACE" "$IP" netmask 255.255.255.0 up
  printf '1048576\n' | tee /proc/sys/net/core/wmem_max >/dev/null 2>&1 || true
  printf '1048576\n' | tee /proc/sys/net/core/rmem_max >/dev/null 2>&1 || true
  printf '4096 131072 1048576\n' | tee /proc/sys/net/ipv4/tcp_wmem >/dev/null 2>&1 || true
  printf '4096 131072 1048576\n' | tee /proc/sys/net/ipv4/tcp_rmem >/dev/null 2>&1 || true
  wl -i "$IFACE" frameburst 1 >/dev/null 2>&1 || true
  [ -n "$country" ] && wl -i "$IFACE" country "$country" 2>>"$LOG"
  band=$(wl -i "$IFACE" bands 2>/dev/null)
  say "bands $band"
  case "$band" in
    *a*) ;;
    *) say 5g_unavailable
       [ "$allow_2g" = "1" ] || return 4 ;;
  esac
  spec="$chan/$width"
  wl -i "$IFACE" chanspec "$spec" 2>>"$LOG" || true
  if ! wl -i "$IFACE" chanspec 2>/dev/null | grep -q "$chan"; then
    for w in 40 20; do
      wl -i "$IFACE" chanspec "$chan/$w" 2>>"$LOG" || true
      wl -i "$IFACE" chanspec 2>/dev/null | grep -q "$chan" && { spec="$chan/$w"; break; }
    done
  fi
  say "chanspec $spec"
  {
    echo "ctrl_interface=$DIR/ctrl"
    echo 'ap_scan=2'
    echo 'max_num_sta=1'
    echo 'beacon_int=100'
    echo 'network={'
    echo "  ssid=\"$ssid\""
    echo '  mode=2'
    echo "  frequency=$((5180 + (chan - 36) * 5))"
    echo '  key_mgmt=WPA-PSK'
    echo '  proto=RSN'
    echo '  pairwise=CCMP'
    echo '  group=CCMP'
    echo "  psk=\"$psk\""
    echo '}'
  } > "$DIR/wpa.conf"
  chmod 600 "$DIR/wpa.conf"
  wpa_supplicant -B -Dnl80211 -i "$IFACE" -c "$DIR/wpa.conf" -P "$DIR/wpa.pid" -f "$DIR/wpa.log"
  retry_ms 5000 200 ap_completed || say ap_not_completed
  # No AP without our wpa_supplicant: never report success then.
  ours "$DIR/wpa.pid" wpa_supplicant || { say wpa_not_running; return 5; }
  ifconfig "$IFACE" "$IP" netmask 255.255.255.0 up
  {
    echo 'default-lease-time 600;'
    echo 'max-lease-time 7200;'
    echo 'authoritative;'
    echo 'subnet 192.168.122.0 netmask 255.255.255.0 {'
    echo '  range 192.168.122.10 192.168.122.20;'
    echo '}'
  } > "$DIR/dhcpd.conf"
  : > "$DIR/dhcpd.leases"
  if [ -x /usr/sbin/dhcpd ]; then
    /usr/sbin/dhcpd -cf "$DIR/dhcpd.conf" -lf "$DIR/dhcpd.leases" -pf "$DIR/dhcpd.pid" "$IFACE" 2>>"$LOG" || say dhcpd_failed
  fi
  echo "state=ACTIVE chanspec=$spec ssid=$ssid ip=$IP" > "$STATE"
  say "up ok $spec"
  return 0
}
case "${1:-status}" in
  up) up ;;
  down) down ;;
  standby) wl -i "$IFACE" pm 2 2>>"$LOG" && set_state STANDBY ;;
  active) wl -i "$IFACE" pm 0 2>>"$LOG" && set_state ACTIVE ;;
  status) cat "$STATE" 2>/dev/null || echo 'state=OFF' ;;
  *) echo 'usage: ap.sh up|down|standby|active|status' >&2; exit 2 ;;
esac
exit $?
