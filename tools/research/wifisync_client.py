#!/usr/bin/env python3
"""Reference client for the WiFiSync camera-side HTTP server (TCP :8765).

It is the PC-side counterpart of the camera mod: it discovers unacknowledged
photos, resumes interrupted transfers with `Range`, verifies size and CRC-32,
renames `.part` files atomically, POSTs the acknowledgement only after the
bytes are on disk, and records a local dedup database keyed by DCF folder
and name (the folder when the server names it in the manifest).

The same code backs the offline host-server test matrix
(`mods/wifisync/test_wifisync_host.py`) and a real camera session.

Examples:
    python -m tools.research.wifisync_client --host 192.168.122.1 --out .\\photos --once
    python -m tools.research.wifisync_client --host 192.168.122.1 --watch
    python -m tools.research.wifisync_client --discover --watch   (camera in mode=sta)
"""
from __future__ import annotations

import argparse
import http.client
import json
import os
import socket
import sys
import time
import zlib
from pathlib import Path

DEFAULT_PORT = 8765
DEFAULT_OUT = Path("A6400Sync")
DEFAULT_STATE = Path(".wifisync-state.json")
CHUNK = 256 * 1024


class WifiSyncError(RuntimeError):
    pass


class WifiSyncClient:
    def __init__(
        self,
        host: str,
        port: int = DEFAULT_PORT,
        out_dir: Path = DEFAULT_OUT,
        state_path: Path = DEFAULT_STATE,
        timeout: float = 30.0,
    ) -> None:
        self.host = host
        self.port = port
        self.out_dir = Path(out_dir)
        self.state_path = Path(state_path)
        self.timeout = timeout
        self.state = self._load_state()

    # ---------------------------------------------------------------- state
    def _load_state(self) -> dict:
        try:
            if self.state_path.is_file():
                return json.loads(self.state_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            pass
        return {"cameras": {}}

    def _save_state(self) -> None:
        tmp = self.state_path.with_suffix(self.state_path.suffix + ".tmp")
        tmp.write_text(json.dumps(self.state, indent=2), encoding="utf-8")
        os.replace(tmp, self.state_path)

    def _camera_state(self, camera_id: str) -> dict:
        cams = self.state.setdefault("cameras", {})
        return cams.setdefault(camera_id, {"ack": 0, "files": {}})

    @staticmethod
    def file_key(item: dict) -> str:
        """A photo's identity on the card: its DCF folder and its name. Two
        folders can hold the same name (100MSDCF/DSC00001.JPG and
        101MSDCF/DSC00001.JPG). A server that does not name the folder gives
        the bare name, as records written before folders did."""
        folder = str(item.get("folder") or "")
        return f"{folder}/{item['name']}" if folder else str(item["name"])

    @staticmethod
    def local_name(cam: dict, key: str, item: dict) -> str:
        """File name under the output folder: the DCF name, or "DSC00001
        (101).JPG" when a photo of another folder was already saved under it,
        so it is never overwritten."""
        name = str(item["name"])
        taken = {str(rec.get("saved") or k.rsplit("/", 1)[-1])
                 for k, rec in cam["files"].items() if k != key}
        if name not in taken:
            return name
        stem, _, ext = name.rpartition(".")
        tag = str(item.get("folder") or "")[:3] or f"seq {item['seq_id']}"
        return f"{stem} ({tag}).{ext}"
    
    # ----------------------------------------------------------------- http
    def _conn(self) -> http.client.HTTPConnection:
        return http.client.HTTPConnection(self.host, self.port, timeout=self.timeout)

    def status(self) -> dict:
        c = self._conn()
        try:
            c.request("GET", "/status")
            r = c.getresponse()
            body = r.read()
            if r.status != 200:
                raise WifiSyncError(f"status HTTP {r.status}")
            return json.loads(body)
        finally:
            c.close()

    def manifest(self, since: int = 0) -> dict:
        c = self._conn()
        try:
            c.request("GET", f"/manifest?since={since}")
            r = c.getresponse()
            body = r.read()
            if r.status != 200:
                raise WifiSyncError(f"manifest HTTP {r.status}")
            return json.loads(body)
        finally:
            c.close()

    def _manifest_crc(self, seq: int) -> str:
        """CRC-32 the server holds for `seq` (lowercase hex), or "" if unknown."""
        for item in self.manifest(seq - 1).get("files", []):
            if int(item["seq_id"]) == seq:
                return (item.get("crc32") or "").lower()
        return ""

    def manifest_all(self, since: int = 0) -> dict:
        """Follow the server's bounded pages until the manifest is exhausted."""
        files: list[dict] = []
        cur = int(since)
        head = 0
        for _ in range(64):
            page = self.manifest(cur)
            head = int(page.get("head", head))
            chunk = page.get("files", [])
            if not chunk:
                break
            files.extend(chunk)
            nxt = int(chunk[-1]["seq_id"])
            if nxt <= cur:
                break
            cur = nxt
        return {"since": int(since), "head": head, "files": files}

    def wait_event(self, since: int, timeout: float = 25.0) -> dict:
        old = self.timeout
        # The server holds the request for up to 20 s; give the socket more.
        self.timeout = timeout + 5.0
        try:
            c = self._conn()
            try:
                c.request("GET", f"/events?since={since}")
                r = c.getresponse()
                body = r.read()
                if r.status != 200:
                    raise WifiSyncError(f"events HTTP {r.status}")
                return json.loads(body)
            finally:
                c.close()
        finally:
            self.timeout = old

    def ack(self, seq: int, size: int, crc32: str | None) -> dict:
        payload = {"size": size}
        if crc32:
            payload["crc32"] = crc32
        raw = json.dumps(payload).encode()
        c = self._conn()
        try:
            c.request("POST", f"/ack/{seq}", body=raw,
                      headers={"Content-Type": "application/json",
                               "Content-Length": str(len(raw))})
            r = c.getresponse()
            body = r.read()
            if r.status != 200:
                raise WifiSyncError(f"ack HTTP {r.status}: {body[:120]!r}")
            return json.loads(body)
        finally:
            c.close()

    # --------------------------------------------------------------- files
    def download(self, seq: int, dest: Path, resume: bool = True) -> dict:
        """Download one file to `dest` with Range resume, CRC-32 and size checks.

        Returns {"path", "size", "crc32", "sha256", "resumed_from", "server_crc32"}.
        The `.part` file is kept on failure so the next call resumes.
        """
        dest = Path(dest)
        dest.parent.mkdir(parents=True, exist_ok=True)
        part = dest.with_suffix(dest.suffix + ".part")
        offset = 0
        if resume and part.is_file():
            offset = part.stat().st_size

        c = self._conn()
        try:
            headers = {}
            if offset:
                headers["Range"] = f"bytes={offset}-"
            c.request("GET", f"/file/{seq}", headers=headers)
            r = c.getresponse()
            if r.status == 416:
                part.unlink(missing_ok=True)
                raise WifiSyncError("range not satisfiable; restarting")
            if r.status not in (200, 206):
                raise WifiSyncError(f"file HTTP {r.status}")
            server_size = int(r.getheader("X-File-Size") or "0")
            server_crc = (r.getheader("X-CRC32") or "").lower()
            name = r.getheader("X-File-Name") or ""
            content_length = int(r.getheader("Content-Length") or "0")
            if r.status == 200 and offset:
                offset = 0          # server ignored Range: start over
            mode = "ab" if offset else "wb"
            written = 0
            with open(part, mode) as fh:
                while True:
                    chunk = r.read(CHUNK)
                    if not chunk:
                        break
                    fh.write(chunk)
                    written += len(chunk)
                fh.flush()
                os.fsync(fh.fileno())
            if written + offset != content_length + offset:
                raise WifiSyncError("short body")
            total = part.stat().st_size
            if server_size and total != server_size:
                raise WifiSyncError(f"size mismatch: local {total} server {server_size}")
            local_crc = _crc32_file(part)
            if server_crc == "pending":
                # A transfer (whole file or resume) of a file whose CRC was
                # not cached starts with `X-CRC32: pending`: the server
                # computes the CRC during that same stream and stores it once
                # the last byte is sent. Ask the manifest for it now and compare.
                server_crc = self._manifest_crc(seq)
            if server_crc and local_crc != server_crc:
                part.unlink(missing_ok=True)
                raise WifiSyncError(f"crc mismatch: local {local_crc} server {server_crc}")
            os.replace(part, dest)
            return {
                "path": str(dest),
                "name": name,
                "size": total,
                "crc32": local_crc,
                "sha256": _sha256_file(dest) if _ENABLE_SHA else None,
                "resumed_from": offset,
                "server_crc32": server_crc,
            }
        finally:
            c.close()

    # ---------------------------------------------------------------- sync
    def sync_once(self, ack: bool = True, verbose: bool = True) -> list[dict]:
        st = self.status()
        camera_id = st.get("camera_id", "unknown")
        cam = self._camera_state(camera_id)
        since = int(cam.get("ack", 0))
        manifest = self.manifest_all(since)
        done = []
        for item in manifest.get("files", []):
            seq = int(item["seq_id"])
            key = self.file_key(item)
            if key in cam["files"]:
                continue
            name = self.local_name(cam, key, item)
            dest = self.out_dir / name
            if verbose:
                print(f"[wifisync] {seq}: {key} ({item['size']} bytes)")
            info = self.download(seq, dest)
            cam["files"][key] = {
                "saved": name,
                "size": info["size"],
                "crc32": info["crc32"],
                "sha256": info["sha256"],
                "timestamp": time.time(),
            }
            if ack:
                res = self.ack(seq, info["size"], info["crc32"])
                cam["ack"] = max(int(cam.get("ack", 0)), int(res.get("ack", 0)))
            self._save_state()
            done.append(info)
        return done


_ENABLE_SHA = True


def _crc32_file(path: Path) -> str:
    crc = 0
    with open(path, "rb") as fh:
        while True:
            chunk = fh.read(CHUNK)
            if not chunk:
                break
            crc = zlib.crc32(chunk, crc)
    return format(crc & 0xFFFFFFFF, "08x")


def _sha256_file(path: Path) -> str:
    import hashlib

    h = hashlib.sha256()
    with open(path, "rb") as fh:
        while True:
            chunk = fh.read(CHUNK)
            if not chunk:
                break
            h.update(chunk)
    return h.hexdigest()


def sha256_file(path: Path) -> str:
    return _sha256_file(Path(path))


def local_ipv4_networks() -> list:
    """IPv4 networks of this host's up interfaces (no loopback, at most /22)."""
    import ipaddress
    import re
    import subprocess

    nets = []
    try:
        out = subprocess.run(["ifconfig"], capture_output=True, text=True, timeout=5).stdout
    except (OSError, subprocess.SubprocessError):
        out = ""
    for addr, mask in re.findall(r"inet (?:addr:)?(\d+\.\d+\.\d+\.\d+)\s+(?:netmask|Mask:)\s*(0x[0-9a-f]+|[\d.]+)", out):
        if addr.startswith("127.") or addr.startswith("169.254."):
            continue
        if mask.startswith("0x"):
            mask = str(ipaddress.IPv4Address(int(mask, 16)))
        net = ipaddress.IPv4Network(f"{addr}/{mask}", strict=False)
        if net.prefixlen < 22:
            net = ipaddress.IPv4Network(f"{addr}/24", strict=False)
        nets.append((ipaddress.IPv4Address(addr), net))
    return nets


def discover(port: int = DEFAULT_PORT, timeout: float = 0.4) -> list:
    """Find WiFiSync cameras on the local networks: TCP :port, then /status."""
    from concurrent.futures import ThreadPoolExecutor

    def probe(host: str):
        try:
            with socket.create_connection((host, port), timeout=timeout):
                pass
            c = http.client.HTTPConnection(host, port, timeout=3)
            c.request("GET", "/status")
            r = c.getresponse()
            st = json.loads(r.read())
            c.close()
            if r.status == 200 and "camera_id" in st:
                return host, st
        except (OSError, ValueError, http.client.HTTPException):
            return None
        return None

    hosts = []
    for own, net in local_ipv4_networks():
        hosts += [str(h) for h in net.hosts() if h != own]
    with ThreadPoolExecutor(max_workers=64) as pool:
        return [r for r in pool.map(probe, hosts) if r]


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--host")
    g.add_argument("--discover", action="store_true",
                   help="find the camera on this host's networks (camera joined a hotspot/router)")
    ap.add_argument("--port", type=int, default=DEFAULT_PORT)
    ap.add_argument("--out", type=Path, default=DEFAULT_OUT)
    ap.add_argument("--state", type=Path, default=DEFAULT_STATE)
    ap.add_argument("--once", action="store_true", help="one manifest pass, then exit")
    ap.add_argument("--watch", action="store_true", help="long-poll /events and sync")
    ap.add_argument("--no-ack", action="store_true")
    ap.add_argument("--timeout", type=float, default=30.0)
    a = ap.parse_args(argv)
    if not a.once and not a.watch:
        a.once = True
    if a.discover:
        found = discover(a.port)
        if not found:
            print("wifisync: no camera found on " +
                  ", ".join(str(n) for _, n in local_ipv4_networks()), file=sys.stderr)
            return 1
        a.host = found[0][0]
        print(f"wifisync: camera at {a.host}", file=sys.stderr)

    client = WifiSyncClient(a.host, a.port, a.out, a.state, a.timeout)
    try:
        if a.once:
            done = client.sync_once(ack=not a.no_ack)
            print(json.dumps({"synced": len(done),
                              "files": [d["name"] for d in done]}, indent=2))
            return 0
        while True:
            st = client.status()
            client.sync_once(ack=not a.no_ack)
            try:
                ev = client.wait_event(int(st.get("queue_head", 0)))
                if not ev.get("woke"):
                    time.sleep(0.2)
            except (OSError, socket.timeout, WifiSyncError):
                time.sleep(1.0)
    except KeyboardInterrupt:
        return 0
    except (OSError, socket.timeout, WifiSyncError) as exc:
        print(f"wifisync: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
