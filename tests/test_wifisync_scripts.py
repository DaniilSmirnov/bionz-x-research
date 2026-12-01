"""Guard tests for the WiFiSync camera-side AP script and configuration.

These are static contract checks: the script must keep the physically verified
module order, AP-mode wpa_supplicant settings and the no-internet DHCP shape,
must only write under /tmp_bt/wifisync, and must stay POSIX-shell clean.
"""
from __future__ import annotations

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MOD = ROOT / "mods" / "wifisync"
SCRIPT = MOD / "wifisync_ap.sh"
CFG = MOD / "wifisync.cfg"


class WifiSyncScriptTest(unittest.TestCase):
    def test_script_exists_and_is_posix(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertTrue(text.startswith("#!/bin/sh\n"))
        shell = shutil.which("sh")
        if shell:
            subprocess.run([shell, "-n", str(SCRIPT)], check=True, timeout=30)

    def test_module_order_matches_verified_sequence(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        order = [
            "ins_if wlanIrq /usr/kmod/wlanIrq.ko",
            "ins_if compat /usr/kmod/compat.ko",
            "ins_if cfg80211 /usr/kmod/cfg80211.ko",
            "ins_if mmc_core /usr/kmod/mmc_core.ko",
            "ins_if mmcioWrapper /usr/kmod/mmcioWrapper.ko",
            "ins_if bcmdhd /usr/kmod/bcmdhd.ko",
        ]
        positions = [text.index(item) for item in order]
        self.assertEqual(positions, sorted(positions))
        self.assertIn("firmware_path=/usr/wlan/bcm/bcm4339.bin", text)
        self.assertNotIn("dhd_irq=144", text)

    def test_ap_mode_wpa_settings(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        for needle in (
            "mode=2",
            "max_num_sta=1",
            "key_mgmt=WPA-PSK",
            "proto=RSN",
            "pairwise=CCMP",
            "group=CCMP",
            "beacon_int=100",
            "ctrl_interface=$DIR/ctrl",
        ):
            self.assertIn(needle, text)

    def test_non_dfs_channels_and_width_fallback(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("36|40|44|48", text)
        self.assertIn("for w in 40 20", text)
        self.assertIn('spec="$chan/$width"', text)

    def test_no_internet_dhcp_shape(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("192.168.122.1", text)
        self.assertIn("range 192.168.122.10 192.168.122.20;", text)
        self.assertNotIn("option routers", text)
        self.assertNotIn("option domain-name-servers", text)

    def test_standby_and_active_use_wl_pm(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('standby) wl -i "$IFACE" pm 2', text)
        self.assertIn('active) wl -i "$IFACE" pm 0', text)

    def test_writes_stay_in_tmp_bt(self) -> None:
        import re

        text = SCRIPT.read_text(encoding="utf-8")
        for target in re.findall(r'>>?\s*("[^"]+"|[^\s;&|)]+)', text):
            clean = target.strip('"')
            self.assertTrue(
                clean.startswith("$DIR/") or clean in ("$LOG", "$STATE", "/dev/null"),
                f"unexpected redirect target: {target}",
            )

    def test_config_example_covers_every_key(self) -> None:
        text = CFG.read_text(encoding="utf-8")
        for key in (
            "ssid=", "channel=", "width=", "idle_sec=",
            "folder=", "nvram=", "country=", "allow_2g=", "min_jpg=", "min_arw=",
        ):
            self.assertIn(key, text)
        values = dict(
            line.split("=", 1) for line in text.splitlines()
            if "=" in line and not line.strip().startswith("#")
        )
        # The AP passphrase is built into the mod (build_wsl.sh) and standby
        # always keeps the AP up, so the example sets neither key.
        self.assertNotIn("psk", values)
        self.assertNotIn("standby", values)
        self.assertIn(values["channel"], ("36", "40", "44", "48"))
        self.assertIn(values["width"], ("20", "40", "80"))



class WifiSyncAdapterMemoryTest(unittest.TestCase):
    def test_worker_stack_is_not_executable(self) -> None:
        # ml_mmap() only maps the worker's stack: read-write, never RWX.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        mm = text[text.index("static uint32_t ml_mmap(uint32_t len) {"):]
        mm = mm[:mm.index("\n}\n")]
        self.assertIn("3 /*RW: a stack, never code*/", mm)
        self.assertNotIn("7 /*RWX*/", mm)


class WifiSyncAdapterListingTest(unittest.TestCase):
    """Card listings: on the thread's stack, stoppable, bounded, used whole
    or not at all (poc/wifisync-final-2 runs them under its host shim)."""

    def test_listing_walk(self) -> None:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        self.assertNotIn("find_buf", text)
        walk = text[text.index("static int fsys_walk("):]
        walk = walk[:walk.index("\n}\n")]
        self.assertIn("uint8_t fb[2112]", walk)
        self.assertIn("platform_should_stop(0)", walk)
        self.assertIn("return WS_WALK_ABANDONED;", walk)
        disc = text[text.index("static int discover_dcim_dir("):]
        disc = disc[:disc.index("\n}\n")]
        # The result is applied only after both walks completed.
        self.assertLess(disc.rindex("if (rc == WS_WALK_ABANDONED) return rc;"),
                        disc.index("ws_memcpy(c->dcim_dir, dir"))
        # ON's listing, a rediscovery, and the folder-mode listing at ON (one deadline for its walks)
        self.assertEqual(text.count("platform_now() + WS_LIST_BUDGET_MS"), 3)


class WifiSyncAdapterConfigTest(unittest.TestCase):
    def test_cfg_reread_keeps_folder_mode(self) -> None:
        # ws_cfg() re-reads the cfg on the menu thread while the worker reads
        # custom_folder: load_config() must not touch it, only ON stores it.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        load = text[text.index("static int load_config(ws_config *c) {"):]
        load = load[:load.index("\n}\n")]
        self.assertNotIn("custom_folder", load)
        self.assertIn("WS_STATE->custom_folder = (uint32_t)load_config(&cfg);", text)
        cfg = text[text.index("void ws_cfg(int reason)"):]
        self.assertIn("(void)load_config(&cfg);", cfg[:cfg.index("\n}\n")])


class WifiSyncApCfgTest(unittest.TestCase):
    def test_ap_cfg_replaced_whole(self) -> None:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        self.assertNotIn('write_file("/tmp_bt/wifisync/wifisync.cfg", out', text)
        self.assertIn('(int)"/tmp_bt/wifisync/wifisync.cfg.m", (int)"/tmp_bt/wifisync/wifisync.cfg"', text)


class WifiSyncLogCapTest(unittest.TestCase):
    def test_up_rotates_its_logs(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        up = text[text.index("up() {"):]
        self.assertLess(up.index('rotate "$LOG"'), up.index("ssid=$(val ssid)"))
        self.assertIn('rotate "$DIR/wpa.log"', up)

    def test_worker_caps_the_ap_logs(self) -> None:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        self.assertIn('ap_log_cap("/tmp_bt/wifisync/ap.log");', text)
        self.assertIn('ap_log_cap("/tmp_bt/wifisync/wpa.log");', text)
        health = text[text.index("uint32_t h = ap_health_bits();"):]
        self.assertIn("ap_logs_cap();", health[:300])


class WifiSyncAdapterSeqTest(unittest.TestCase):
    def test_off_saves_the_highest_seq_assigned(self) -> None:
        # The next ON restores the saved value as watermark and head: it must
        # be the head, or the seqs listed but not acked are handed out again.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        # (the third argument, worker or menu thread, comes from the atomic state.txt fix)
        # (the second argument became ws_saved_floor() with per-file acks)
        self.assertEqual(text.count("save_state(ws_seq_floor(&WS_STATE->srv), "), 2)
        self.assertNotIn("save_state(WS_STATE->srv.q.ack,", text)


class WifiSyncAdapterStateFileTest(unittest.TestCase):
    def test_state_file_written_whole(self) -> None:
        # The worker and OFF can both save after a worker_stop_timeout: each
        # writes its own temporary and renames it over state.txt.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        save = text[text.index("static void save_state("):]
        save = save[:save.index("\n}\n")]
        self.assertIn('"/tmp_bt/wifisync/state.txt.w"', save)
        self.assertIn('"/tmp_bt/wifisync/state.txt.m"', save)
        self.assertIn("SYS_rename", save)
        self.assertNotIn('write_file("/tmp_bt/wifisync/state.txt", line', save)


class WifiSyncAdapterSocketTest(unittest.TestCase):
    """No suite executes wifisync_mod.c here (poc/wifisync-final has a host
    shim that runs these paths): guard the socket calls on the source."""

    def test_worker_never_blocks_in_a_socket_call(self) -> None:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        ready = text[text.index("static int sock_ready(int fd, short events) {"):]
        ready = ready[:ready.index("\n}\n")]
        self.assertIn("if (platform_should_stop(0)) return -1;", ready)
        self.assertIn("sc3(SYS_poll, (int)&p, 1, 200)", ready)
        self.assertIn("MSG_NOSIGNAL | MSG_DONTWAIT", text)
        self.assertIn("SYS_recvfrom, fd, (int)buf, (int)len, MSG_DONTWAIT", text)

class WifiSyncApBehaviourTest(unittest.TestCase):
    """Runs ap.sh's own functions in a sandbox: /proc, the module list and
    every command that would touch the system (kill, ifconfig, rmmod, sleep,
    usleep) are replaced, and each call is recorded."""

    def setUp(self) -> None:
        self.shell = shutil.which("sh")
        if not self.shell:
            self.skipTest("no POSIX sh")
        self.tmp = tempfile.TemporaryDirectory()
        self.root = Path(self.tmp.name)
        (self.root / "dir").mkdir()
        (self.root / "proc").mkdir()
        text = SCRIPT.read_text(encoding="utf-8")
        cut = text.index('case "${1:-status}" in')
        (self.root / "lib.sh").write_text(text[:cut], encoding="utf-8", newline="\n")

    def tearDown(self) -> None:
        self.tmp.cleanup()

    def proc(self, pid: int, comm: str) -> None:
        d = self.root / "proc" / str(pid)
        d.mkdir()
        (d / "comm").write_text(comm + "\n", encoding="utf-8", newline="\n")

    def run_ap(self, body: str, modules: str = "", usleep: bool = True) -> list[str]:
        (self.root / "modules").write_text(modules, encoding="utf-8", newline="\n")
        nap = 'usleep() { echo "usleep $*" >> "$T/calls"; }' if usleep else "usleep() { return 127; }"
        script = f"""
. "$T/lib.sh"
DIR="$T/dir"; LOG="$DIR/ap.log"; STATE="$DIR/ap.state"; PROC="$T/proc"
loaded() {{ grep -q "^$1 " "$T/modules" 2>/dev/null; }}
kill() {{ echo "kill $*" >> "$T/calls"; }}
sleep() {{ echo "sleep $*" >> "$T/calls"; }}
{nap}
ifconfig() {{ echo "ifconfig $*" >> "$T/calls"; }}
rmmod() {{ echo "rmmod $*" >> "$T/calls"; }}
: > "$T/calls"
{body}
"""
        env = dict(os.environ, T=str(self.root))
        subprocess.run([self.shell, "-c", script], check=True, timeout=30, env=env)
        return (self.root / "calls").read_text(encoding="utf-8").splitlines()

    def test_down_leaves_sony_wifi_alone(self) -> None:
        # Sony's Wi-Fi is on: bcmdhd loaded, no `owned`, its daemons running.
        self.proc(100, "wpa_supplicant")
        self.proc(101, "dhcpd")
        calls = self.run_ap("down", modules="bcmdhd 1 0 - Live 0x0\n")
        self.assertEqual([c for c in calls if c.split()[0] in ("kill", "ifconfig", "rmmod")], [])

    def test_stop_user_kills_only_our_pidfiles(self) -> None:
        self.proc(100, "wpa_supplicant")          # Sony's: no pidfile of ours
        self.proc(200, "wpa_supplicant")
        self.proc(300, "im.elf")                  # a stale dhcpd.pid, pid reused
        d = self.root / "dir"
        (d / "owned").write_text("", encoding="utf-8")
        (d / "wpa.pid").write_text("200\n", encoding="utf-8", newline="\n")
        (d / "dhcpd.pid").write_text("300\n", encoding="utf-8", newline="\n")
        calls = self.run_ap("down", modules="bcmdhd 1 0 - Live 0x0\n")
        kills = [c for c in calls if c.startswith("kill")]
        self.assertEqual(kills, ["kill 200", "kill -9 200"])
        self.assertIn("ifconfig wlan0 down", calls)
        self.assertIn("rmmod bcmdhd", calls)
        self.assertFalse((d / "wpa.pid").exists())
        self.assertFalse((d / "dhcpd.pid").exists())

    def test_waits_stay_bounded_without_usleep(self) -> None:
        # `up` waits 3 s for wlan0 and 5 s for the AP: 30 + 25 pauses with
        # usleep, and whole seconds (3 + 5) without it, never 30 + 25 s.
        calls = self.run_ap("retry_ms 3000 100 false; retry_ms 5000 200 false; true", usleep=False)
        self.assertEqual(calls, ["sleep 1"] * 8)
        calls = self.run_ap("retry_ms 3000 100 false; retry_ms 5000 200 false; true")
        self.assertEqual(calls, ["usleep 100000"] * 30 + ["usleep 200000"] * 25)
        calls = self.run_ap("retry_ms 3000 100 true")
        self.assertEqual(calls, [])

    def test_up_uses_the_bounded_waits(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn("retry_ms 3000 100 wlan_present", text)
        self.assertIn("retry_ms 5000 200 ap_completed", text)
        self.assertNotIn("|| sleep 1; i=$((i+1))", text)


    def test_stop_user_pauses_once_for_both(self) -> None:
        # At OFF this runs on the camera's menu thread: one pause, not one
        # per daemon.
        self.proc(200, "wpa_supplicant")
        self.proc(201, "dhcpd")
        d = self.root / "dir"
        (d / "owned").write_text("", encoding="utf-8")
        (d / "wpa.pid").write_text("200\n", encoding="utf-8", newline="\n")
        (d / "dhcpd.pid").write_text("201\n", encoding="utf-8", newline="\n")
        calls = self.run_ap("down", modules="")
        self.assertEqual([c for c in calls if c.startswith("sleep")], ["sleep 1"])
        self.assertEqual(sorted(c for c in calls if c.startswith("kill")),
                         ["kill -9 200", "kill -9 201", "kill 200", "kill 201"])

    def run_up(self, wpa_starts: bool) -> tuple[int, list[str]]:
        cfg = self.root / "dir" / "wifisync.cfg"
        cfg.write_text("ssid=T\npsk=testtest1\nchannel=36\nwidth=80\n", encoding="utf-8", newline="\n")
        self.proc(400, "wpa_supplicant")
        start = 'echo 400 > "$DIR/wpa.pid"' if wpa_starts else "return 1"
        calls = self.run_ap(f"""
CFG="$DIR/wifisync.cfg"
insmod() {{ echo "insmod $1" >> "$T/calls"; }}
wlan_present() {{ true; }}
ap_completed() {{ false; }}
tee() {{ cat > /dev/null; }}
wl() {{ case "$*" in *bands*) echo "b a" ;; *chanspec) echo "36/80" ;; esac; }}
wpa_supplicant() {{ {start}; }}
up; echo "rc=$?" >> "$T/calls"
""")
        return int([c for c in calls if c.startswith("rc=")][-1][3:]), calls

    def test_up_fails_without_wpa_supplicant(self) -> None:
        rc, _ = self.run_up(wpa_starts=False)
        self.assertEqual(rc, 5)
        self.assertIn("wpa_not_running", (self.root / "dir" / "ap.log").read_text(encoding="utf-8"))

    def test_up_succeeds_with_wpa_supplicant(self) -> None:
        rc, _ = self.run_up(wpa_starts=True)
        self.assertEqual(rc, 0)

    def test_standby_and_active_report_wl_failure(self) -> None:
        text = SCRIPT.read_text(encoding="utf-8")
        self.assertIn('standby) wl -i "$IFACE" pm 2 2>>"$LOG" && set_state STANDBY', text)
        self.assertIn('active) wl -i "$IFACE" pm 0 2>>"$LOG" && set_state ACTIVE', text)

class WifiSyncAdapterLifecycleTest(unittest.TestCase):
    """No suite executes wifisync_mod.c (raw ARM syscalls), so the ON gate is
    guarded on the source: ws_on() must refuse while the previous worker
    thread is still alive, before it touches the shared state."""

    def _on_path(self) -> str:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        body = text[text.index("void ws_on(int on)"):]
        body = body[:body.index("void ws_cfg(int reason)")]
        return body[body.index('platform_log("mod_on", 0);'):]

    def test_on_refuses_while_the_old_worker_is_alive(self) -> None:
        on = self._on_path()
        self.assertIn("ws_on_gate(WS_STATE->ready, WS_STATE->worker_running)", on)
        self.assertIn('platform_log("on_refused_worker"', on)
        gate = on.index("ws_on_gate(")
        # ws_init() zeroes ws_server (fs and platform callbacks included) and
        # bind_listener()/ml_clone() replace the listener and reuse the stack:
        # none of them may run before the gate.
        for later in ("fsys_resolve()", "ws_init(&WS_STATE->srv", "bind_listener(8765)",
                      "WS_STATE->stop_flag = 0", "ml_clone(ws_worker"):
            self.assertLess(gate, on.index(later), later)
        # The flag is raised before the clone, so an OFF/ON pressed before the
        # new thread has run still sees it.
        self.assertLess(on.index("WS_STATE->worker_running = 1;"), on.index("ml_clone(ws_worker"))

    def test_on_asks_the_worker_file(self) -> None:
        # Mod Loader v2 runs load_code() at every ON, which zeroes the mod's
        # bss: worker_running is 0 whatever the old worker does. ON must also
        # look for the worker's own file, before it touches anything.
        on = self._on_path()
        check = on.index("worker_alive()")
        for later in ("fsys_resolve()", "ws_init(&WS_STATE->srv", "bind_listener(8765)", "ml_clone(ws_worker"):
            self.assertLess(check, on.index(later), later)
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        self.assertIn('ws_comm_is(b, n, "wifisync")', text)
        self.assertIn('(int)"wifisync", 0);', text)
        self.assertIn("while (!WS_STATE->stop_flag && session && WS_STATE->session == session)", text)

    def test_worker_closes_the_listener_it_was_started_with(self) -> None:
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        worker = text[text.index("static void ws_worker(void)"):]
        worker = worker[:worker.index("/* -------------------------------------------------------------- config */")]
        self.assertIn("int lfd = WS_STATE->listen_fd;", worker)
        self.assertIn("ml_close(lfd);", worker)
        self.assertNotIn("ml_close(WS_STATE->listen_fd)", worker)



class WifiSyncAdapterStackTest(unittest.TestCase):
    def test_worker_stack_found_again(self) -> None:
        # worker_stack is zeroed by the loader at every ON: the address must
        # come back from the file, after the checks for a live worker.
        text = (MOD / "wifisync_mod.c").read_text(encoding="utf-8")
        self.assertIn("WS_STATE->worker_stack = worker_stack_get();", text)
        get = text[text.index("static uint32_t worker_stack_get(void) {"):]
        get = get[:get.index("\n}\n")]
        self.assertIn("maps_rw_covers(a, WS_STACK_SIZE)", get)
        self.assertIn("(WS_STACK_COOKIE ^ a)", get)
        on = text[text.index("void ws_on(int on)"):]
        self.assertLess(on.index("worker_alive()"), on.index("worker_stack_get()"))

if __name__ == "__main__":
    unittest.main()
