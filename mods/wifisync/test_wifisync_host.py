#!/usr/bin/env python3
"""End-to-end test of the WiFiSync camera-side server against the reference client.

Builds the x86-64 host server from the same `wifisync_core.c` the camera mod
embeds, then runs the real protocol matrix over TCP:

  * discovery + Smart Single-Best (JPG -> JPG, ARW -> ARW, RAW+JPG -> ARW only)
  * full download with size/CRC-32/SHA-256 agreement
  * interrupted transfer resumed with `Range: bytes=<offset>-`
  * resume with the CRC not known yet (--no-crc-step, as on the camera): one
    pass, `X-CRC32: pending`, CRC in /manifest after it, checked at /ack;
    RFC 7233 edges (end below start, end 2^32-1, start past the end)
  * POST /ack watermark, duplicate ack, 409 on a wrong size
  * per-file acks: a newer photo acked first does not pass older pending
    ones; holes, OFF/ON with holes, ack_mode/acked_ahead/ring_free in /status
  * /events long-poll wake on a new photo (and the head advancing)
  * a .ARW written after its sibling .JPG was queued supersedes the JPG
  * 15-photo mixed burst, no duplicates, every file bit-identical
  * repeated manifest pass adds nothing
  * B17: folder-mode OFF/ON re-queues the photos never acknowledged, and only those
  * GET /preview/<seq> on synthetic ARW-like TIFFs: valid, JPG, truncated,
    offset past EOF, IFD loop, no preview, not a TIFF, fallback under the cap
  * the shipped wifisync.cfg and a hostile one parse and the server starts

Receipts: artifacts/tests/wifisync-host-matrix/receipt.json (+ server.log).
Run from the repository root:

    wsl.exe --exec bash -lc "cd '/mnt/c/.../a6400 project' && python3 mods/wifisync/test_wifisync_host.py"
"""
from __future__ import annotations

import hashlib
import http.client
import json
import os
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT))

from tools.research.wifisync_client import WifiSyncClient  # noqa: E402

MOD = ROOT / "mods" / "wifisync"
OUT = ROOT / "artifacts" / "tests" / "wifisync-host-matrix"

CHECKS: list[dict] = []


def check(name: str, cond: bool, detail: str = "") -> None:
    CHECKS.append({"name": name, "pass": bool(cond), "detail": detail})
    print(("PASS " if cond else "FAIL ") + name + (("  " + detail) if detail and not cond else ""))
    if not cond:
        raise AssertionError(name + (" " + detail if detail else ""))


def free_port() -> int:
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


def build_server() -> Path:
    OUT.mkdir(parents=True, exist_ok=True)
    exe = OUT / "wifisync_host"
    cmd = [
        "gcc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
        "-I", str(MOD), "-o", str(exe),
        str(MOD / "wifisync_core.c"), str(MOD / "wifisync_host.c"),
    ]
    subprocess.run(cmd, check=True)
    return exe


def crc32_file(path: Path) -> str:
    crc = 0
    with open(path, "rb") as fh:
        while True:
            b = fh.read(256 * 1024)
            if not b:
                break
            crc = zlib.crc32(b, crc)
    return format(crc & 0xFFFFFFFF, "08x")


def make_photo(card: Path, index: int, ext: str, size: int) -> Path:
    path = card / f"DSC0{index:04d}.{ext}"
    data = bytearray(size)
    for i in range(size):
        data[i] = (index * 131 + i * 31 + 7) & 0xFF
    path.write_bytes(data)
    return path


def wait_until(fn, timeout: float = 25.0, interval: float = 0.2):
    end = time.time() + timeout
    last = None
    while time.time() < end:
        last = fn()
        if last:
            return last
        time.sleep(interval)
    return last


def main() -> int:
    server_exe = build_server()
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-host-"))
    card = tmp / "card"
    card.mkdir()
    out = tmp / "out"
    state = tmp / "state.json"
    port = free_port()
    log = open(OUT / "server.log", "w", encoding="utf-8")

    # Initial card: JPG only, ARW only, and RAW+JPG.
    src = {
        1: {"JPG": make_photo(card, 1, "JPG", 6000)},
        2: {"ARW": make_photo(card, 2, "ARW", 150000)},
        3: {"JPG": make_photo(card, 3, "JPG", 5000),
            "ARW": make_photo(card, 3, "ARW", 200000)},
    }

    proc = subprocess.Popen(
        [str(server_exe), "--root", str(card), "--port", str(port), "--duration", "120"],
        stdout=log, stderr=subprocess.STDOUT,
    )
    try:
        ready = wait_until(lambda: _probe(port), timeout=10)
        check("server_ready", bool(ready))

        client = WifiSyncClient("127.0.0.1", port, out, state, timeout=10.0)

        # --- discovery + Smart Single-Best -------------------------------
        def manifest_names():
            m = client.manifest_all(0)
            return [f["name"] for f in m["files"]]

        names = wait_until(lambda: manifest_names() or None, timeout=20) or []
        check("discover_three_stems", sorted(names) ==
              ["DSC00001.JPG", "DSC00002.ARW", "DSC00003.ARW"],
              repr(names))
        check("smart_jpg_only", "DSC00001.JPG" in names)
        check("smart_arw_only", "DSC00002.ARW" in names)
        check("smart_raw_plus_jpg_skips_jpg", "DSC00003.JPG" not in names)

        # The stem right after the last discovered photo must be found: the
        # discovery sweep's trailing misses must not push the watch window past it.
        make_photo(card, 4, "JPG", 5500)
        check("next_stem_after_discovery", bool(wait_until(
            lambda: "DSC00004.JPG" in manifest_names(), timeout=15)))

        st = client.status()
        for key in ("camera_id", "fw", "queue_len", "power_state", "ap_chanspec", "uptime_ms"):
            check(f"status_has_{key}", key in st, repr(st))
        check("status_power_active", st["power_state"] == 2)

        # --- full download with independent hash -------------------------
        info = client.download(1, out / "DSC00001.JPG")
        check("download_size", info["size"] == src[1]["JPG"].stat().st_size)
        check("download_crc", info["crc32"] == crc32_file(src[1]["JPG"]))
        check("download_sha256",
              info["sha256"] == hashlib.sha256(src[1]["JPG"].read_bytes()).hexdigest())

        # --- interrupted transfer resumed with Range ---------------------
        seq = next(f["seq_id"] for f in client.manifest_all(0)["files"] if f["name"] == "DSC00003.ARW")
        total = src[3]["ARW"].stat().st_size
        part = out / "DSC00003.ARW.part"
        part.parent.mkdir(parents=True, exist_ok=True)
        conn = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
        conn.request("GET", f"/file/{seq}")
        r = conn.getresponse()
        first = r.read(64 * 1024)
        conn.close()
        part.write_bytes(first)
        check("resume_partial_written", part.stat().st_size == 64 * 1024)
        info = client.download(seq, out / "DSC00003.ARW")
        check("resume_used_range", info["resumed_from"] == 64 * 1024, str(info["resumed_from"]))
        check("resume_size", info["size"] == total)
        check("resume_sha256",
              info["sha256"] == hashlib.sha256(src[3]["ARW"].read_bytes()).hexdigest())
        check("part_removed", not part.exists())

        # --- ack / duplicate ack / 409 ----------------------------------
        acks = {1: client.ack(1, info["size"] if False else src[1]["JPG"].stat().st_size,
                              crc32_file(src[1]["JPG"]))}
        check("ack_1", acks[1]["acked"] is True)
        dup = client.ack(1, src[1]["JPG"].stat().st_size, crc32_file(src[1]["JPG"]))
        check("ack_idempotent", dup.get("duplicate") is True and dup["ack"] == 1)
        bad = _post_ack(port, seq + 1000, {"size": 1})
        check("ack_unknown_404", bad[0] == 404, str(bad[0]))
        bad = _post_ack(port, seq, {"size": 1})
        check("ack_size_mismatch_409", bad[0] == 409, str(bad[0]))

        # --- /events long-poll wake -------------------------------------
        st = client.status()
        base = int(st["next_index"]) + 1
        woke: dict = {}

        def poll():
            try:
                woke["r"] = client.wait_event(st["queue_head"], timeout=20)
            except Exception as exc:  # noqa: BLE001
                woke["err"] = repr(exc)

        t = threading.Thread(target=poll)
        t.start()
        time.sleep(0.5)
        make_photo(card, base, "ARW", 160000)
        t.join(timeout=25)
        check("events_woke", bool(woke.get("r", {}).get("woke")), repr(woke))
        # The wake can come from the capture notice (events++ in
        # ws_note_capture) before the scan has queued the photo, so a wake alone
        # does not prove a new entry: require the head to advance, and let the
        # scan catch up so the next stems do not collide with this one.
        check("events_photo_queued", bool(wait_until(
            lambda: int(client.status()["next_index"]) > base and
            int(client.status()["queue_head"]) > int(st["queue_head"]), timeout=15)))

        # --- late ARW sibling of an already queued JPG --------------------
        # The JPG is seen by a scan first; the ARW of the same stem lands later
        # and must still supersede it. The camera gets the resync from its
        # capture hook; the host harness approximates it with the directory mtime.
        st = client.status()
        late = int(st["next_index"]) + 1
        make_photo(card, late, "JPG", 6500)
        late_jpg = f"DSC0{late:04d}.JPG"
        late_arw = f"DSC0{late:04d}.ARW"
        check("late_jpg_queued_first", bool(wait_until(
            lambda: late_jpg in {f["name"] for f in client.manifest_all(0)["files"]}, timeout=15)))
        # Margin beyond one 300 ms scan tick plus the 300 ms burst quiet window, so
        # the ARW below is a distinct later write and not part of the same scan.
        time.sleep(1.0)
        make_photo(card, late, "ARW", 180000)
        check("late_arw_queued", bool(wait_until(
            lambda: late_arw in {f["name"] for f in client.manifest_all(0)["files"]}, timeout=15)))
        # Re-read: manifest_all() spans several requests, so the snapshot that
        # first showed the ARW can still carry the JPG fetched one page earlier.
        names_now = {f["name"] for f in client.manifest_all(0)["files"]}
        check("late_arw_supersedes_jpg", late_jpg not in names_now, repr(sorted(names_now)))
        # The superseded .JPG still counts in queue_len; the progress fields
        # match what the manifest lists.
        files_now = client.manifest_all(0)["files"]
        st = client.status()
        check("status_queue_ready_matches_manifest",
              st["queue_ready"] == len(files_now) and st["queue_len"] > st["queue_ready"], repr(st))
        check("status_bytes_pending_matches_manifest",
              st["bytes_pending"] == sum(f["size"] for f in files_now), repr(st))

        # --- 15-photo mixed burst ---------------------------------------
        st = client.status()
        base = int(st["next_index"]) + 1
        burst = {}
        for i in range(15):
            idx = base + i
            mode = i % 3
            if mode == 0:
                burst[idx] = {"JPG": make_photo(card, idx, "JPG", 7000 + i)}
            elif mode == 1:
                burst[idx] = {"ARW": make_photo(card, idx, "ARW", 150000 + i * 1000)}
            else:
                burst[idx] = {"JPG": make_photo(card, idx, "JPG", 6000 + i),
                              "ARW": make_photo(card, idx, "ARW", 170000 + i * 1000)}
        expected = {f"DSC0{idx:04d}.{'ARW' if 'ARW' in f else 'JPG'}"
                    for idx, f in burst.items()}

        def burst_ready():
            got = {f["name"] for f in client.manifest_all(0)["files"]}
            return got if expected <= got else None

        got = wait_until(burst_ready, timeout=40) or set()
        if not (expected <= got):
            st2 = client.status()
            m2 = client.manifest_all(0)
            print("DEBUG status", st2)
            print("DEBUG manifest", [f["name"] for f in m2["files"]])
        check("burst_all_discovered", expected <= got, repr(sorted(expected - got)))
        check("burst_no_jpg_duplicates",
              not any(f["name"].endswith(".JPG") for f in client.manifest_all(0)["files"]
                      if f["name"].startswith("DSC0") and int(f["name"][4:8]) in burst and
                      "ARW" in burst[int(f["name"][4:8])]))

        pending_before = [f["name"] for f in client.manifest_all(0)["files"]]
        synced = client.sync_once(ack=True, verbose=False)
        check("burst_sync_count", len(synced) == len(pending_before), str(len(synced)))
        ok_hashes = 0
        for idx, fmts in burst.items():
            ext = "ARW" if "ARW" in fmts else "JPG"
            name = f"DSC0{idx:04d}.{ext}"
            local = out / name
            check(f"burst_present_{name}", local.is_file())
            if local.is_file():
                check(f"burst_sha_{name}",
                      hashlib.sha256(local.read_bytes()).hexdigest() ==
                      hashlib.sha256(fmts[ext].read_bytes()).hexdigest())
                ok_hashes += 1
        check("burst_all_hashes", ok_hashes == len(expected))

        m = client.manifest_all(0)
        check("manifest_empty_after_ack", m["files"] == [], repr(m["files"]))
        st = client.status()
        check("status_queue_drained", st["queue_len"] == 0 and st["ack"] == st["queue_head"])
        # Worker scheduling fields (the host server is never real-time) and the stop counter.
        check("status_worker_sched", all(isinstance(st.get(k), int) for k in (
            "worker_policy", "worker_policy_was", "worker_prio_was", "client_gone")), repr(st))
        # Transfer timing: the streams above are counted, the socket buffer is read back.
        check("status_transfer_timing", st["xfer_kib"] > 0 and st["xfer_reads"] > 0 and
              st["tcp_sndbuf"] > 0 and all(isinstance(st[k], int) for k in (
                  "xfer_read_ms", "xfer_crc_ms", "xfer_send_ms", "xfer_read_max_ms",
                  "xfer_skip_ms", "xfer_precrc_ms")), repr(st))

        # --- repeated scan adds nothing ---------------------------------
        time.sleep(2.0)
        m = client.manifest_all(0)
        check("repeat_scan_no_duplicates", m["files"] == [], repr(m["files"]))

        log.flush()
        run_range(server_exe)
        run_backfill(server_exe)
        run_per_file(server_exe)
        run_all_delivered(server_exe)
        run_legacy_state(server_exe)
        run_preview(server_exe)
        run_growing(server_exe)
        run_cfg(server_exe)
        run_cfg_values(server_exe)
        run_network(server_exe)
        _write_receipt(tmp, port, proc, state)
        failures = [c for c in CHECKS if not c["pass"]]
        print(f"checks={len(CHECKS)} failures={len(failures)}")
        return 1 if failures else 0
    finally:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
        log.close()


class HostServer:
    """One host server process; stop() is the mod's OFF, start() again is ON."""

    def __init__(self, exe: Path, card: Path, log_path: Path, *args: str) -> None:
        self.exe, self.card, self.args = exe, card, args
        self.log = open(log_path, "a", encoding="utf-8")
        self.proc: subprocess.Popen | None = None
        self.port = 0

    def start(self) -> None:
        self.port = free_port()
        self.proc = subprocess.Popen(
            [str(self.exe), "--root", str(self.card), "--port", str(self.port),
             "--duration", "120", *self.args],
            stdout=self.log, stderr=subprocess.STDOUT,
        )
        if not wait_until(lambda: _probe(self.port), timeout=10):
            raise AssertionError("host server did not start")

    def stop(self) -> None:
        if self.proc is not None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                self.proc.kill()
            self.proc = None
        self.log.flush()

    def close(self) -> None:
        self.stop()
        self.log.close()

    def json(self, path: str) -> dict:
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=10)
        c.request("GET", path)
        r = c.getresponse()
        body = r.read()
        c.close()
        return json.loads(body)

    def names(self) -> list[str]:
        return [f["name"] for f in self.json("/manifest?since=0")["files"]]

    def settled_manifest(self, timeout: float = 25.0) -> dict[str, int]:
        """Name -> seq once the first discovery sweep is over."""
        wait_until(lambda: int(self.json("/status")["discovering"]) == 0, timeout=timeout)
        return {f["name"]: f["seq_id"] for f in self.json("/manifest?since=0")["files"]}


def _ack_file(srv: HostServer, seq: int, path: Path) -> dict:
    status, body = _post_ack(srv.port, seq, {"size": path.stat().st_size, "crc32": crc32_file(path)})
    if status != 200:
        raise AssertionError(f"ack {seq} -> HTTP {status} {body[:80]!r}")
    return json.loads(body)


def run_backfill(server_exe: Path) -> None:
    """B17: in folder mode, an OFF/ON in the same camera session must queue the
    older photos the phone never acknowledged, and only those.

    Camera folder-mode values (--camera-cfg) and the mod's OFF/ON state file
    (--state-dir). The phone acknowledges seq 1-3 in order, then seq 8 while
    seq 4-7 are still pending: this is what the Android app does when its
    stored watermark is ahead of the camera's (camera_id is constant and seq
    restarts at 1 in every camera session), and what a newest-first client
    would do. Acks are per file: the watermark stays at 3. The phone then
    acknowledges seq 5 too (a normal ack). The OFF/ON must bring back 4, 6
    and 7, and not 1-3, 5 or 8."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-b17-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(server_exe, card, OUT / "server-backfill.log", "--camera-cfg", "--state-dir", str(state))
    try:
        srv.start()
        run1 = srv.settled_manifest()
        check("b17_run1_queues_card", sorted(run1) == [f"DSC0{i:04d}.JPG" for i in range(1, 13)],
              repr(sorted(run1)))
        for i in (1, 2, 3, 8):
            res = _ack_file(srv, run1[f"DSC0{i:04d}.JPG"], photos[i])
        check("b17_late_ack_keeps_watermark", res["ack"] == run1["DSC00003.JPG"], repr(res))
        # seq 5 is still pending (per-file acks do not pass it): a normal ack.
        res = _ack_file(srv, run1["DSC00005.JPG"], photos[5])
        check("b17_older_seq_ack_recorded", res.get("duplicate") is None and
              res["ack"] == run1["DSC00003.JPG"], repr(res))
        srv.stop()                                             # OFF
        photos[13] = make_photo(card, 13, "JPG", 3013)         # shot while OFF
        srv.start()                                            # ON
        run2 = srv.settled_manifest()
        names = {int(n[4:8]) for n in run2}
        check("b17_unacked_requeued_after_off_on", {4, 6, 7} <= names, repr(sorted(names)))
        check("b17_acked_not_resent", not names & {1, 2, 3, 5, 8}, repr(sorted(names)))
        check("b17_rest_requeued", {9, 10, 11, 12, 13} <= names, repr(sorted(names)))
        check("b17_seq_continues_after_watermark", min(run2.values()) > run1["DSC00008.JPG"],
              repr(sorted(run2.values())))
        photos[14] = make_photo(card, 14, "JPG", 3014)         # shot after ON
        check("b17_new_shot_after_on", bool(wait_until(
            lambda: "DSC00014.JPG" in srv.names(), timeout=15)))
    finally:
        srv.close()


def _get_range(port: int, path: str, rng: str) -> tuple[int, dict, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("GET", path, headers={"Range": rng})
    r = c.getresponse()
    body = r.read()
    headers = {k.lower(): v for k, v in r.getheaders()}
    c.close()
    return r.status, headers, body


def run_range(server_exe: Path) -> None:
    """Resume of a file whose CRC is not known yet, as on the camera (the mod
    runs no background CRC): the 206 says `X-CRC32: pending`, the CRC is in
    /manifest once the stream ends, and /ack checks it. Then the Range edges."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-range-"))
    card = tmp / "card"
    card.mkdir()
    arw = make_photo(card, 1, "ARW", 3 * 1024 * 1024 + 123)
    jpg = make_photo(card, 2, "JPG", 200_000)
    data = arw.read_bytes()
    srv = HostServer(server_exe, card, OUT / "server-range.log", "--no-crc-step")
    try:
        srv.start()
        files = srv.settled_manifest()
        seq = files["DSC00001.ARW"]
        check("range_crc_unknown_at_start",
              [f["crc32"] for f in srv.json("/manifest?since=0")["files"] if f["seq_id"] == seq] == [None])
        status, headers, body = _get_range(srv.port, f"/file/{seq}", "bytes=65536-")
        check("range_resume_206_pending", status == 206 and headers.get("x-crc32") == "pending" and
              headers.get("content-range") == f"bytes 65536-{len(data) - 1}/{len(data)}", repr(headers))
        check("range_resume_body", body == data[65536:])
        crc = f"{zlib.crc32(data) & 0xFFFFFFFF:08x}"
        listed = [f["crc32"] for f in srv.json("/manifest?since=0")["files"] if f["seq_id"] == seq]
        check("range_resume_crc_in_manifest", listed == [crc], repr(listed))
        bad = _post_ack(srv.port, seq, {"size": len(data), "crc32": f"{int(crc, 16) ^ 1:08x}"})
        check("range_resume_ack_checks_crc", bad[0] == 409, str(bad[0]))
        ok = _post_ack(srv.port, seq, {"size": len(data), "crc32": crc})
        check("range_resume_ack_ok", ok[0] == 200, str(ok[0]))
        # RFC 7233 edges, on the .JPG
        seq2 = files["DSC00002.JPG"]
        jdata = jpg.read_bytes()
        status, headers, body = _get_range(srv.port, f"/file/{seq2}", "bytes=100-50")
        check("range_end_below_start_ignored", status == 200 and body == jdata and
              "content-range" not in headers, str(status))
        status, headers, body = _get_range(srv.port, f"/file/{seq2}", "bytes=10-4294967295")
        check("range_end_max_is_rest", status == 206 and body == jdata[10:] and
              headers.get("content-range") == f"bytes 10-{len(jdata) - 1}/{len(jdata)}", repr(headers))
        status, headers, _ = _get_range(srv.port, f"/file/{seq2}", "bytes=4294967295-")
        check("range_start_max_416", status == 416 and headers.get("content-range") == f"bytes */{len(jdata)}",
              str(status))
    finally:
        srv.close()


def _fetch_file(port: int, seq: int) -> tuple[int, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("GET", f"/file/{seq}")
    r = c.getresponse()
    body = r.read()
    c.close()
    return r.status, body


def run_per_file(server_exe: Path) -> None:
    """Per-file acks over TCP with real files, as a priority-lane client
    would use them: the newest photo first, then holes filled, then an
    OFF/ON with holes still open."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-perfile-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(server_exe, card, OUT / "server-perfile.log", "--camera-cfg", "--state-dir", str(state))
    try:
        srv.start()
        run1 = srv.settled_manifest()
        seq = {int(n[4:8]): s for n, s in run1.items()}
        st = srv.json("/status")
        check("pf_status_ack_mode", st.get("ack_mode") == "per_file" and st.get("acked_ahead") == 0 and
              st.get("ring_free") == 1024 - 12, repr(st))
        # The newest photo first: fetched, verified, acked; the watermark stays.
        code, body = _fetch_file(srv.port, seq[12])
        check("pf_newest_file_bytes", code == 200 and body == photos[12].read_bytes(), str(code))
        res = _ack_file(srv, seq[12], photos[12])
        check("pf_newest_ack_keeps_watermark", res["ack"] == 0 and res.get("duplicate") is None, repr(res))
        names = set(srv.names())
        check("pf_acked_ahead_not_listed", "DSC00012.JPG" not in names and "DSC00001.JPG" in names and
              len(names) == 11, repr(sorted(names)))
        check("pf_acked_ahead_file_404", _fetch_file(srv.port, seq[12])[0] == 404)
        res = _ack_file(srv, seq[12], photos[12])
        check("pf_repeat_ack_duplicate", res.get("duplicate") is True and res["ack"] == 0, repr(res))
        st = srv.json("/status")
        check("pf_status_acked_ahead", st["acked_ahead"] == 1 and st["queue_len"] == 12 and
              st["ack"] == 0, repr(st))
        # Holes: 10 and 5 acked; filling 1 moves the watermark to 1 only.
        for i in (10, 5, 1):
            res = _ack_file(srv, seq[i], photos[i])
        check("pf_fill_bottom_moves_to_next_hole", res["ack"] == seq[1], repr(res))
        srv.stop()                                             # OFF with holes 2-4, 6-9, 11
        srv.start()                                            # ON
        run2 = srv.settled_manifest()
        got = sorted(int(n[4:8]) for n in run2)
        check("pf_off_on_holes_requeued", got == [2, 3, 4, 6, 7, 8, 9, 11], repr(got))
        check("pf_off_on_seq_after_acked", min(run2.values()) > seq[12], repr(sorted(run2.values())))
        # An old client from here: in order, every ack moves the watermark.
        acks = []
        for name, s2 in sorted(run2.items(), key=lambda kv: kv[1]):
            acks.append(_ack_file(srv, s2, photos[int(name[4:8])])["ack"])
        check("pf_in_order_after_on", acks == sorted(run2.values()), repr(acks))
        st = srv.json("/status")
        check("pf_drained", st["queue_len"] == 0 and st["acked_ahead"] == 0 and st["ring_free"] == 1024,
              repr(st))
    finally:
        srv.close()


def run_all_delivered(server_exe: Path) -> None:
    """Folder mode, every photo acknowledged in order, OFF/ON, then one new
    shot: the watch cursor must land after the last photo on the card, not back
    on first_index where the forward window only meets delivered photos."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-delivered-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(server_exe, card, OUT / "server-backfill.log", "--camera-cfg", "--state-dir", str(state))
    try:
        srv.start()
        run1 = srv.settled_manifest()
        for i in range(1, 13):
            _ack_file(srv, run1[f"DSC0{i:04d}.JPG"], photos[i])
        srv.stop()                                             # OFF
        srv.start()                                            # ON
        check("all_delivered_nothing_queued", srv.settled_manifest(timeout=40) == {},
              repr(srv.names()))
        make_photo(card, 13, "JPG", 3013)
        got = wait_until(lambda: srv.names() or None, timeout=15)
        check("all_delivered_new_shot_found", got == ["DSC00013.JPG"], repr(got))
    finally:
        srv.close()


def run_legacy_state(server_exe: Path) -> None:
    """ON with the state an older build leaves in /tmp_bt (state.txt, no
    delivered.bin), then with a torn delivered.bin: the old acked_index floor
    applies, nothing acknowledged is sent twice, and new shots are found."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-legacy-"))
    card, state = tmp / "card", tmp / "state"
    card.mkdir()
    state.mkdir()
    photos = {i: make_photo(card, i, "JPG", 3000 + i) for i in range(1, 13)}
    srv = HostServer(server_exe, card, OUT / "server-backfill.log", "--camera-cfg", "--state-dir", str(state))
    try:
        srv.start()
        run1 = srv.settled_manifest()
        for i in (1, 2, 3, 8):
            _ack_file(srv, run1[f"DSC0{i:04d}.JPG"], photos[i])
        srv.stop()
        record = (state / "delivered.bin").read_bytes()
        (state / "delivered.bin").unlink()                     # as left by the upstream build
        srv.start()
        names = sorted(int(n[4:8]) for n in srv.settled_manifest())
        check("legacy_state_old_floor", names == [9, 10, 11, 12], repr(names))
        make_photo(card, 13, "JPG", 3013)
        check("legacy_state_new_shot", bool(wait_until(lambda: "DSC00013.JPG" in srv.names(), timeout=15)))
        srv.stop()
        (state / "delivered.bin").write_bytes(record[:100])    # torn write
        srv.start()
        names = sorted(int(n[4:8]) for n in srv.settled_manifest())
        check("torn_record_old_floor", names and min(names) > 8 and not set(names) & {1, 2, 3, 8},
              repr(names))
    finally:
        srv.close()


def fake_jpeg(length: int) -> bytes:
    return b"\xff\xd8" + bytes((i * 7 + 1) & 0xFF for i in range(length - 4)) + b"\xff\xd9"


def _write_ifd(data: bytearray, off: int, pair: tuple[int, int] | None, nxt: int) -> None:
    entries = [(0x0100, 3, 1, 1616)]
    if pair:
        entries += [(0x0201, 4, 1, pair[0]), (0x0202, 4, 1, pair[1])]
    struct.pack_into("<H", data, off, len(entries))
    for i, (tag, typ, cnt, val) in enumerate(entries):
        struct.pack_into("<HHII", data, off + 2 + 12 * i, tag, typ, cnt, val)
    struct.pack_into("<I", data, off + 2 + 12 * len(entries), nxt)


def make_arw(card: Path, index: int, size: int, ifds: list[tuple[int, tuple[int, int] | None, int]],
             jpegs: list[tuple[int, int]], truncate: int | None = None, header: bytes = b"II*\x00") -> Path:
    """Synthetic ARW-like TIFF: `ifds` is [(offset, (jpeg_off, jpeg_len) | None, next)],
    IFD0 first; `jpegs` are fake JPEG bodies [(offset, length)] written into the file."""
    data = bytearray((i * 13 + 5) & 0xFF for i in range(size))
    data[0:8] = header + struct.pack("<I", ifds[0][0])
    for off, pair, nxt in ifds:
        _write_ifd(data, off, pair, nxt)
    for off, length in jpegs:
        data[off:off + length] = fake_jpeg(length)
    path = card / f"DSC0{index:04d}.ARW"
    path.write_bytes(bytes(data[:truncate] if truncate else data))
    return path
def _start_with_cfg(server_exe: Path, card: Path, cfg: Path, log) -> subprocess.Popen:
    port = free_port()
    proc = subprocess.Popen([str(server_exe), "--root", str(card), "--port", str(port),
                             "--duration", "30", "--cfg", str(cfg)], stdout=log, stderr=subprocess.STDOUT)
    proc.port = port  # type: ignore[attr-defined]
    return proc


CFG_CASES = {
    # name: (file bytes, expected folder flag, expected "key=value" pieces of --print-cfg)
    "starts_with_comment": (b"# WiFiSync\nchannel=40\n", 0, ["channel=40"]),
    "indented_comment": (b"   # indented\n\t# tab\nwidth=40\n", 0, ["width=40"]),
    "blank_line": (b"ssid=Cam-5G\n\nidle_sec=90\n", 0, ["ssid=Cam-5G", "idle_sec=90"]),
    "line_without_equals": (b"not a key\nchannel=44\n", 0, ["channel=44"]),
    "crlf": (b"# c\r\n\r\nfolder=100MSDCF\r\nwidth=20\r\n", 1,
             ["dcim_dir=A:/DCIM/100MSDCF", "width=20"]),
    "last_line_unterminated": (b"# c\nchannel=48", 0, ["channel=48"]),
    "only_comments": (b"# a\n# b\n", 0, ["ssid=A6400-5G-SYNC", "channel=36"]),
    "empty": (b"", 0, ["ssid=A6400-5G-SYNC"]),
}


def _print_cfg(server_exe: Path, cfg: Path) -> str:
    """Parse `cfg` with the server's --print-cfg; '' when it does not return in 5 s."""
    try:
        r = subprocess.run([str(server_exe), "--root", str(cfg.parent), "--cfg", str(cfg), "--print-cfg"],
                           capture_output=True, text=True, timeout=5)
    except subprocess.TimeoutExpired:
        return ""
    return r.stdout.strip()


def run_cfg_values(server_exe: Path) -> None:
    """Every line shape a wifisync.cfg can hold parses and returns, and the
    shipped example yields its values, folder= included (it sits past byte
    767, where the mod used to stop reading)."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-cfgv-"))
    for name, (data, folder, pieces) in CFG_CASES.items():
        f = tmp / f"{name}.cfg"
        f.write_bytes(data)
        out = _print_cfg(server_exe, f)
        check(f"cfg_case_{name}", out.startswith(f"folder={folder} ") and
              all(piece in out + " " for piece in pieces), repr(out))
    out = _print_cfg(server_exe, MOD / "wifisync.cfg")
    for piece in ("folder=1 ", "dcim_dir=A:/DCIM/100MSDCF ", "ssid=A6400-5G-SYNC ", "psk=wifisync-test-psk ",
                  "channel=36 ", "width=80 ", "idle_sec=45 ", "standby=0 ", "min_jpg=1024 ", "min_arw=100000 "):
        check(f"cfg_shipped_{piece.strip().split('=')[0]}", piece in out + " ", repr(out))


def run_cfg(server_exe: Path) -> None:
    """The shipped wifisync.cfg (comments, blank lines) and a hostile one are
    parsed and the server starts. Before the fix, parse_cfg() never returned
    on the first comment or blank line: on the camera that loop ran inside
    ws_on() on the menu thread and froze the whole system."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-cfg-"))
    card = tmp / "card"
    card.mkdir()
    hostile = tmp / "hostile.cfg"
    hostile.write_bytes(b"# comment\r\n\r\n   \nnot a key\n\t\ncamera_id=a6400abc\r\n"
                        b"folder=100MSDCF\n" + b"#" * 900)
    own = tmp / "own.cfg"
    own.write_bytes(b"psk=a-passphrase-of-our-own\n")
    short = tmp / "short.cfg"
    short.write_bytes(b"psk=short\n")
    # The sample passphrase, and a psk under 8 characters (it becomes the
    # built-in default), are public: flagged. The hostile file sets no psk, so
    # the host keeps its own test passphrase.
    # The shipped cfg has no psk= any more (the mod builds its passphrase in), so the
    # host server keeps its own test passphrase: not a published one.
    weak = {"shipped": 0, "hostile": 0, "own_psk": 0, "short_psk": 1}
    with open(OUT / "server-cfg.log", "w", encoding="utf-8") as log:
        for name, cfg in (("shipped", MOD / "wifisync.cfg"), ("hostile", hostile), ("own_psk", own),
                          ("short_psk", short)):
            proc = _start_with_cfg(server_exe, card, cfg, log)
            try:
                ok = wait_until(lambda: _probe(proc.port), timeout=10)
                check(f"cfg_{name}_parsed_server_up", bool(ok))
                st = json.loads(_get(proc.port, "/status")[2])
                if name == "hostile":
                    check("cfg_hostile_key_after_junk_applied", st["camera_id"] == "a6400abc", repr(st))
                check(f"cfg_{name}_weak_passphrase", st.get("weak_passphrase") == weak[name],
                      repr(st.get("weak_passphrase")))
            finally:
                proc.terminate()
                proc.wait(timeout=5)


def run_growing(server_exe: Path) -> None:
    """A photo fetched while the camera is still writing it: the copy the
    client checked is complete for the size it was served, so its size and
    CRC agree, but the file has grown since. The ack must be refused and the
    next /file must send the whole photo."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-grow-"))
    card = tmp / "card"
    card.mkdir()
    photo = make_photo(card, 1, "JPG", 6000)
    port = free_port()
    with open(OUT / "server-grow.log", "w", encoding="utf-8") as log:
        proc = subprocess.Popen([str(server_exe), "--root", str(card), "--port", str(port),
                                 "--duration", "30"], stdout=log, stderr=subprocess.STDOUT)
        try:
            check("grow_server_up", bool(wait_until(lambda: _probe(port), timeout=10)))
            check("grow_queued", bool(wait_until(
                lambda: json.loads(_get(port, "/manifest?since=0")[2]).get("files"), timeout=10)))
            status, _, first = _get(port, "/file/1")
            check("grow_first_copy", status == 200 and first == photo.read_bytes(), str(status))
            with open(photo, "ab") as fh:          # the camera is still writing
                fh.write(bytes((i * 7) & 0xFF for i in range(4000)))
            code, body = _post_ack(port, 1, {"size": len(first),
                                             "crc32": format(zlib.crc32(first) & 0xFFFFFFFF, "08x")})
            check("grow_ack_of_short_copy_409", code == 409, f"{code} {body!r}")
            status, _, full = _get(port, "/file/1")
            check("grow_refetch_whole_photo", status == 200 and full == photo.read_bytes(),
                  f"{status} {len(full)}")
            code, body = _post_ack(port, 1, {"size": len(full),
                                             "crc32": format(zlib.crc32(full) & 0xFFFFFFFF, "08x")})
            check("grow_ack_of_whole_photo", code == 200, f"{code} {body!r}")
        finally:
            proc.terminate()
            proc.wait(timeout=5)


def _get(port: int, path: str, method: str = "GET") -> tuple[int, dict, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request(method, path)
    r = c.getresponse()
    body = r.read()
    headers = {k.lower(): v for k, v in r.getheaders()}
    c.close()
    return r.status, headers, body


def wsyn_packet(ssid: bytes, psk: bytes, join: bool = True) -> bytes:
    """The packet of wifisync_ble.h, as the iPhone app builds it."""
    import zlib
    b = b"WSYN" + bytes([1, 1 if join else 0, len(ssid), len(psk)]) + ssid + psk
    return b + struct.pack("<I", zlib.crc32(b) & 0xFFFFFFFF)


def _post(port: int, path: str, body: bytes) -> tuple[int, bytes]:
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=10)
    c.request("POST", path, body=body, headers={"Content-Type": "application/octet-stream"})
    r = c.getresponse()
    data = r.read()
    c.close()
    return r.status, data


def run_network(server_exe: Path) -> None:
    """POST /network: the phone hands over a Wi-Fi network on the camera's AP."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-net-"))
    card = tmp / "card"
    card.mkdir()
    log_path = OUT / "network.log"
    log_path.write_text("", encoding="utf-8")
    srv = HostServer(server_exe, card, log_path)
    try:
        srv.start()
        st, body = _post(srv.port, "/network", wsyn_packet("Домашняя сеть".encode(), b"correct horse"))
        check("network_post_ok", st == 200 and json.loads(body) == {"ok": True}, f"{st} {body!r}")
        st, body = _post(srv.port, "/network", wsyn_packet(b"OpenNet", b"", join=False))
        check("network_post_open_no_join", st == 200, f"{st} {body!r}")
        bad = bytearray(wsyn_packet(b"Home", b"password1"))
        bad[-1] ^= 0xFF
        st, body = _post(srv.port, "/network", bytes(bad))
        check("network_bad_crc_400", st == 400 and json.loads(body).get("reason") == 6, f"{st} {body!r}")
        st, body = _post(srv.port, "/network", wsyn_packet(b"Home", b"short"))
        check("network_bad_psk_400", st == 400 and json.loads(body).get("reason") == 5, f"{st} {body!r}")
        st, body = _post(srv.port, "/network", b"x" * 200)
        check("network_too_long_400", st == 400 and b"length" in body, f"{st} {body!r}")
        st, _, body = _get(srv.port, "/network")
        check("network_get_405", st == 405, f"{st}")
        check("network_server_alive", int(srv.json("/status").get("pending", 0)) >= 0)
        srv.stop()
        text = log_path.read_text(encoding="utf-8")
        check("network_logged", "network ssid=Домашняя сеть psk_len=13 join=1" in text and
              "network ssid=OpenNet psk_len=0 join=0" in text, text[-400:])
    finally:
        srv.close()


def run_preview(server_exe: Path) -> None:
    """GET /preview/<seq> on synthetic ARW-like files (no camera image is committed)."""
    tmp = Path(tempfile.mkdtemp(prefix="wifisync-preview-"))
    card = tmp / "card"
    card.mkdir()
    # 1: IFD0 preview (as on the A6400) and an IFD1 thumbnail.
    valid = make_arw(card, 1, 200000, [(8, (70000, 30000), 400), (400, (2000, 1500), 0)],
                     [(70000, 30000), (2000, 1500)])
    make_photo(card, 2, "JPG", 6000)
    # 3: the file ends inside the preview (cut short).
    make_arw(card, 3, 240000, [(8, (150000, 80000), 0)], [(150000, 80000)], truncate=180000)
    # 4: the preview offset is past the end of the file.
    make_arw(card, 4, 150000, [(8, (5_000_000, 30000), 0)], [])
    # 5: IFD0 -> IFD1 -> IFD0, no preview anywhere.
    make_arw(card, 5, 150000, [(8, None, 400), (400, None, 8)], [])
    # 6: well-formed TIFF without a preview pair.
    make_arw(card, 6, 150000, [(8, None, 0)], [])
    # 7: not a TIFF at all.
    make_arw(card, 7, 150000, [(8, None, 0)], [], header=b"XX*\x00")
    # 8: no IFD0 pair; IFD1 thumbnail, IFD2 larger preview, IFD3 over the 2 MiB cap.
    make_arw(card, 8, 3_000_000, [(8, None, 400), (400, (2000, 1500), 600), (600, (90000, 40000), 800),
                                  (800, (200000, 2_200_000), 0)],
             [(2000, 1500), (90000, 40000), (200000, 2_200_000)])
    # 9: IFD0 without a pair whose next-IFD pointer is past the end of the file.
    make_arw(card, 9, 150000, [(8, None, 10_000_000)], [])
    # 10: IFD0 claims 300 entries (cap 256).
    p10 = make_arw(card, 10, 150000, [(8, None, 0)], [])
    raw = bytearray(p10.read_bytes())
    struct.pack_into("<H", raw, 8, 300)
    p10.write_bytes(bytes(raw))
    # 11: the only pair is over the 2 MiB cap.
    make_arw(card, 11, 2_400_000, [(8, (100000, 2_200_000), 0)], [(100000, 2_200_000)])

    srv = HostServer(server_exe, card, OUT / "server-preview.log")
    try:
        srv.start()
        seqs = srv.settled_manifest()
        check("preview_fixtures_queued", len(seqs) == 11, repr(sorted(seqs)))

        def seq(i: int, ext: str = "ARW") -> int:
            return seqs[f"DSC0{i:04d}.{ext}"]

        status, hdr, body = _get(srv.port, f"/preview/{seq(1)}")
        expected = valid.read_bytes()[70000:100000]
        check("preview_valid_200", status == 200 and hdr.get("content-type") == "image/jpeg", str(status))
        check("preview_valid_length", int(hdr.get("content-length", -1)) == 30000 and len(body) == 30000)
        check("preview_valid_bytes", body == expected)
        check("preview_valid_offset_header", hdr.get("x-preview-offset") == "70000")
        status, _, body = _get(srv.port, f"/preview/{seq(2, 'JPG')}")
        check("preview_jpg_404", status == 404 and b"not_arw" in body, f"{status} {body!r}")
        for i, code, err in ((3, 422, b"preview_out_of_range"), (4, 422, b"preview_out_of_range"),
                             (5, 422, b"ifd_loop"), (6, 404, b"no_preview"), (7, 422, b"not_tiff"),
                             (9, 422, b"bad_ifd"), (10, 422, b"ifd_too_many_entries"),
                             (11, 422, b"preview_too_large")):
            status, _, body = _get(srv.port, f"/preview/{seq(i)}")
            check(f"preview_{i}_{err.decode()}", status == code and err in body, f"{status} {body!r}")
        status, hdr, body = _get(srv.port, f"/preview/{seq(8)}")
        check("preview_fallback_largest_under_cap",
              status == 200 and hdr.get("x-preview-offset") == "90000" and len(body) == 40000,
              f"{status} {hdr.get('x-preview-offset')} {len(body)}")
        status, _, _ = _get(srv.port, f"/preview/{seq(1)}", method="POST")
        check("preview_post_405", status == 405, str(status))
        status, _, body = _get(srv.port, "/preview/9999")
        check("preview_unknown_seq_404", status == 404 and b"unknown_seq" in body, f"{status} {body!r}")
        # The new route reads only: the queue and the full file are unchanged.
        st = srv.json("/status")
        check("preview_queue_untouched", st["ack"] == 0 and st["queue_len"] == 11, repr(st))
        check("preview_counted_in_status", st.get("previews_served") == 2, repr(st))
        status, hdr, body = _get(srv.port, f"/file/{seq(1)}")
        check("preview_file_route_intact", status == 200 and body == valid.read_bytes())
    finally:
        srv.close()


def _probe(port: int) -> bool:
    try:
        c = http.client.HTTPConnection("127.0.0.1", port, timeout=1)
        c.request("GET", "/status")
        r = c.getresponse()
        r.read()
        c.close()
        return r.status == 200
    except OSError:
        return False


def _post_ack(port: int, seq: int, payload: dict) -> tuple[int, bytes]:
    raw = json.dumps(payload).encode()
    c = http.client.HTTPConnection("127.0.0.1", port, timeout=5)
    c.request("POST", f"/ack/{seq}", body=raw,
              headers={"Content-Type": "application/json", "Content-Length": str(len(raw))})
    r = c.getresponse()
    body = r.read()
    c.close()
    return r.status, body


def _write_receipt(tmp: Path, port: int, proc: subprocess.Popen, state: Path) -> None:
    receipt = {
        "status": "wifisync_host_matrix",
        "port": port,
        "checks": CHECKS,
        "failures": [c for c in CHECKS if not c["pass"]],
        "state_json": json.loads(state.read_text()) if state.is_file() else None,
        "modcore_sha256": hashlib.sha256((MOD / "wifisync_core.c").read_bytes()).hexdigest(),
        "client_sha256": hashlib.sha256(
            (ROOT / "tools" / "research" / "wifisync_client.py").read_bytes()).hexdigest(),
        "temp_root": str(tmp),
    }
    OUT.mkdir(parents=True, exist_ok=True)
    (OUT / "receipt.json").write_text(json.dumps(receipt, indent=2), encoding="utf-8")


if __name__ == "__main__":
    raise SystemExit(main())
