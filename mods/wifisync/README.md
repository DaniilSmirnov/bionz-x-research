# WiFiSync — camera-side `.JPG` / `.ARW` background transfer

| | |
| :--- | :--- |
| **Status** | **The public-updater `8.2.5.7` target has run on an ILCE-6400** (test builds of this code with later, unmerged WiFiSync changes on top, from 2026-11-29: ON/OFF, a multi-GB backlog to a phone; see #808, #809 and the PRs after them). The original 2.00 (`8.2.6.0`) target has not run on a camera. Offline evidence when the mod was first written: [E0698](../../docs/evidence/0698-wifisync-camera-side-mod.md) (72 core assertions, 93 Unicorn checks, 67 end-to-end TCP checks); the current counts are under Tests and receipts. [Receipt of the `8.2.5.7` build](../../docs/evidence/external-wifisync-retail-200/README.md). |
| **Tested on** | Nothing yet on hardware |
| **Known issues** | None reported; the physical 5 GHz AP gate is open |
| **Not tested yet** | The 5 GHz access point on a camera, transfer speed, battery drain |
| **How to revert** | Turn it OFF in `MENU → Mods`, or power off (RAM-only) |
| **What to send back** | The `/status` JSON, the AP channel, files transferred and time taken, via a [physical test report](../../.github/ISSUE_TEMPLATE/physical-test-report.yml) |

A RAM-only `SMOD v2` mod for the Sony **ILCE-6400** (`CXD90045`, firmware 2.00;
one package per internal build, see [Build](#build)) that turns the camera into a 5 GHz Wi-Fi access point and serves newly captured
photos over an HTTP/1.1 subset on TCP `:8765`, so a phone can fetch them in the
background without leaving the shooting mode.

This directory is the **camera half** of the plan; the Android application is a
separate workstream.

| Item | State |
| --- | --- |
| Camera-side core (queue, Smart Single-Best, HTTP/Range/CRC-32, power machine) | written, host-tested (303 checks), Cortex-A5 Unicorn-tested |
| `WiFiSync.mod` build (SMOD v2 + RLC1 + SMNU, 1 hook) | builds reproducibly; packaging checked offline; `8.2.5.7` target built and packaging-checked offline, **not run on a camera** |
| Read-only Sony Fsys contract (`Open/Read/Close/Stat`) | disassembly-verified; prologue identity checks in the mod |
| 5 GHz AP script (`bcmdhd` + `wpa_supplicant` AP mode + `dhcpd`) | written, POSIX-checked; **not yet run on a camera** |
| Reference PC client (`tools/research/wifisync_client.py`) | end-to-end tested against the host server (158 checks, including OFF/ON, progress fields, `/preview`, per-file acks, resume with the CRC unknown) |
| Physical camera validation (Phase 1/2 gates) | **open** — needs one supervised session |

## Files

| File | Role |
| --- | --- |
| `wifisync_core.[ch]` | Portable, freestanding core: ring queue, discovery, Smart Single-Best, CRC-32 slice-by-4, HTTP/1.1 subset (`/status`, `/events`, `/manifest`, `/file`, `/ack`), Range, power state machine. No libc, no heap. |
| `wifisync_mod.c` | in-`im.elf` adapter: raw syscalls, Sony Fsys backend with identity checks, `ConPutWriteStill` interposition, WL_REG_ON GPIO ioctl, `/tmp_bt/wifisync/ap.sh` control, SMOD lifecycle. |
| `wifisync_hook.S` | 12-byte `ConPutWriteStill` interposition trampoline (calls the counter, replays the prologue, resumes at `+8`). |
| `wifisync_ble.h` | `WSYN` packet of `POST /network` (another network from the phone); `test_ble_parse.c` checks it on the host. |
| `wifisync_dhcpc.c` | Static, libc-free ARM DHCP client for joining that network; `test_wifisync_dhcpc_unicorn.py`, `tests/test_wifisync_dhcpc.py`. |
| `test_wlan_unicorn.py` | Sony Wi-Fi guard (`startWlan` hook) in Unicorn. |
| `wifisync_ap.sh` | Canonical camera-side AP script (RAM-only, `/tmp_bt/wifisync` only). |
| `wifisync.cfg` | Example `E:\mods\wifisync.cfg`. |
| `build_wsl.sh` | Cross-build + pack (`SMOD v2`, `--bss 311296`, RLC1 for `libmpr.so`); `--target ilce_6400` (default) or `ilce_6400_8257`. |
| `build_checks_arm_wsl.sh` | Builds the Cortex-A5 check binary used by Unicorn. |
| `wifisync_host.c` | x86-64 reference server (same core, real sockets/files); `--state-dir` stands in for OFF/ON, `--camera-cfg` applies the camera's folder-mode values. `--cfg` parses a `wifisync.cfg` like the mod, `--print-cfg` prints the result and exits. |
| `test_wifisync_host.py` | Protocol matrix over TCP (discovery, Smart rule, resume, ack, events, burst). |
| `test_wifisync_unicorn.py` | Runs the core on Cortex-A5 Thumb in Unicorn + strict `.mod` packaging checks. |
| `test_checks_host.c`, `wifisync_checks.c` | 298 portable assertions shared by both runners; `test_checks_host.c` adds 5 host-only checks with real processes. |
| `fuzz_preview.c` | Fuzz harness for the `/preview` TIFF walker under AddressSanitizer; a tool, not run by the suite (build line in its header). |

## Build

```bash
wsl.exe --exec bash mods/wifisync/build_wsl.sh artifacts/tests/wifisync-build
wsl.exe --exec bash mods/wifisync/build_wsl.sh artifacts/tests/wifisync-build-8257 --target ilce_6400_8257
```

Both internal builds of firmware 2.00 show 2.00 in the menu. The default target
pins the live camera build (Sony CE Linux `8.2.6.0`); `--target ilce_6400_8257`
pins the build that Sony's public updater installs (`8.2.5.7`; values in the
[receipt](../../docs/evidence/external-wifisync-retail-200/README.md)). The
default package on an `8.2.5.7` body meets other bytes at its hook site, so
Mod Loader v2's original-byte check refuses to switch it ON (read from
`tools/native_camera/mlv2/core.c`, not run). The reverse case was not checked:
the bytes at `+0x008791A4` of the `8.2.6.0` `libmpr.so` were not read. The
mod's library size check is a second barrier for the worker only; it does not
remove a hook.

The output is `artifacts/tests/wifisync-build/WiFiSync.mod` (29,672 bytes,
SHA-256 `8fcbb90ece61da70b565e045483cf0a2687432643ba88ec2424ce7f6b90b930a` for
the receipt in this commit) plus `pack.json`, the disassembly and the symbol
map. The build enforces: no absolute/GOT relocations, no libc/`__aeabi_*`
helpers, a single RLC1 word (the hook resume address), and an exact `--bss`
derived from `sizeof(struct ws_mod_state)`.

## Install (RAM-only)

1. Copy to the card root:
   - `WiFiSync.mod` → `E:\mods\WiFiSync.mod`
   - `wifisync.cfg` → `E:\mods\wifisync.cfg` (edit SSID/PSK first; `#` comments,
     blank lines and CRLF line ends are fine; up to 2,047 bytes are read. Builds
     before this fix froze the camera at ON as soon as the file had a comment, a
     blank line or a line without `=` (the parser looped forever inside `ws_on()`
     on the menu thread), and read only 767 bytes, so `folder=` in this example
     was never reached; it is now applied, so the example runs in folder mode
     on `100MSDCF`: delete that line to send only new photos)
   - optional `wifisync_ap.sh` → `E:\mods\wifisync_ap.sh` (overrides the embedded script)
2. Install/load Mod Loader v2 as usual (`tools/research/install_mlv2.py` or the
   Mod Manager GUI). The `.mod` is RAM-only; a camera restart unloads it.
3. Camera menu → tab 7 (`Mods`) → `WiFiSync` → press center to switch **ON**.
   The first ON takes a few seconds (module load + AP start).
4. Join `A6400-5G-SYNC` from the phone/PC and open `http://192.168.122.1:8765/status`.

### AP password

The AP passphrase is compiled into the mod and shown as the `AP Password`
item of the WiFiSync submenu (8..17 letters or digits, so it fits a menu
option); a `psk=` line in `wifisync.cfg` is ignored. It is not in the repo:
`build_wsl.sh` reads `WIFISYNC_AP_PSK`, or the first line of the git-ignored
`mods/wifisync/ap_psk.local`, and stops if neither is set.

### Another network from the phone (`POST /network`)

The phone, joined to the camera AP, can send the camera another network
(a phone hotspot or a home router): `POST /network` with the `WSYN` packet of
`wifisync_ble.h` (SSID, passphrase, CRC-32; the `ble_` names are historical).
The mod writes it to `/tmp_bt/wifisync/sta.cfg` and, with the join flag set,
restarts Wi-Fi: `ap.sh up`
loads `bcmdhd` in station mode (`op_mode=1`), joins with `wpa_supplicant` and
takes an address with `wifisync_dhcpc` (`wifisync_dhcpc.c`: a static,
libc-free ARM DHCP client, one DISCOVER/OFFER/REQUEST/ACK exchange; no lease
renewal). `ap.state` then holds `mode=sta ssid=... ip=...`. The network stays
in RAM only: after a camera restart, or if the join fails, WiFiSync is back on
its own AP. The PC client finds the camera on that network with `--discover`.
Push `wifisync_dhcpc` to `/tmp_bt/mods/wifisync_dhcpc` next to the mod.
Tested on the host (`tests/test_wifisync_dhcpc.py`), in Unicorn
(`test_wifisync_dhcpc_unicorn.py`) and on an ILCE-6400 (build 8.2.5.7).

### Sony Wi-Fi guard

While WiFiSync owns the radio, Sony's own Wi-Fi start (for example the
smartphone transfer after a shot) would reload the driver under it and the
camera rebooted. At ON the mod puts a 12-byte jump on `libWlanResource.so`
`startWlan` (+0x4E28 on build 8.2.5.7); while `/tmp_bt/wifisync/owned` exists
it returns -1, otherwise it replays the original prologue. OFF restores the
bytes. If the library or the bytes differ, the guard is skipped and ON goes
on. `test_wlan_unicorn.py` runs stock and hooked `startWlan` in Unicorn.

**Turn WiFiSync OFF before powering the camera off.** OFF drops the AP,
unloads `bcmdhd` and drives WL_REG_ON low.

## Protocol (TCP `:8765`, no TLS — WPA2-CCMP protects the link)

| Endpoint | Method | Purpose |
| --- | --- | --- |
| `/status` | GET | JSON: `camera_id`, `fw`, `queue_len`, `queue_head`, `ack`, `power_state`, `ap_chanspec`, `ap_width`, `captures`, `files_served`, `errors`, `uptime_ms`, `next_index`, `discovering`, `ap_up` (the mod's view of the AP), `ap_rc` (last `ap.sh` exit code; 124 = timed out and killed), `standby_deep` (effective standby mode; the submenu overrides `standby=`), `weak_passphrase` (1: the AP passphrase is a published one, the built-in default, which a `psk` under 8 characters also becomes, or the sample of `wifisync.cfg`; anyone nearby who knows it can join, fetch and acknowledge photos; ON is not refused, `weak_passphrase 1` is logged), `ap_health` (checked every 5 s without forking: 1 wlan0 exists, 2 operstate up, 4 bcmdhd loaded, 8 wpa_supplicant alive, 16 operstate down), `last_ap_action`, `last_ap_ms` and `worker_beat_ms` (uptime ms), and for a progress bar `queue_ready` (files still to fetch; unlike `queue_len` it skips a `.JPG` superseded by its `.ARW`) and `bytes_pending` (their total size, may exceed 2^32), and `ack_mode` (`"per_file"`: a client may download and ack out of order), `acked_ahead` (records acked above the watermark) and `ring_free` (records the queue can still take, `1024 - queue_len`), and the transfer timing since ON (see [Transfer timing](#transfer-timing)), `worker_policy` (the worker's scheduling class, 0 = SCHED_OTHER), `worker_policy_was` and `worker_prio_was` (the class and priority it inherited from the menu thread), `client_gone` (long file loops stopped because the client left or OFF came), `ap_recoveries` (AP recoveries since ON) and `last_recover_rc` (0 = AP back; otherwise `ap.sh up`'s code, 122 = refused, the chip may be dead, 123 = an older `ap.sh` call of ours still alive, 126 = stopped by OFF, 254 = WLAN chip not powered), `chip_dead` (0, or why the chip may be dead: 1 the kernel logged SDIO failures, 2 the driver stayed loaded across a camera suspend, 3 found dead before an OFF), `restart_needed` (1: the chip is dead with our modules loaded, Wi-Fi stays off until the camera restarts), `wakes` (camera wakes seen since ON), `suspend_hook` (1: the pre-suspend teardown is armed), `presuspends` and `last_presuspend_rc` (`ap.sh suspend`'s code, 0 = nothing of ours loaded, 122 = chip already dead, 123 = an older call still alive) |
| `/log` | GET | The last 32 log lines kept in RAM, oldest first, as `ms_since_boot message value` (CLOCK_MONOTONIC; `/status` `uptime_ms` counts from ON) (`ap_call_up` is logged before each `ap.sh` call, `ap_timeout` and `ap_rc` after it); each request adds `req <route> <seq> <range start>` before it is served and `req_end <rc> <ms>` after it. The same lines go to `/tmp_bt/mods/wifisync.log`, which stops just under 64 KiB with one `log_full` line |
| `/events?since=N` | GET | Long poll (20 s): returns immediately when a scan enqueues a photo or the capture hook fires (`"woke":true`; after a bare capture notice `head` may not have advanced yet) |
| `/manifest?since=N` | GET | Bounded page of unacknowledged files (`seq_id`, `name`, `ext`, `size`, `mtime`, `crc32` or `null`) |
| `/file/<seq>` | GET | Stream with `X-File-Size`, whole-file `X-CRC32`, `Accept-Ranges: bytes`; `Range: bytes=<start>[-<end>]` returns `206` (an end past the file means the rest of it, an end below the start makes the Range ignored, a start at or past the end gives `416`) |
| `/ack/<seq>` | POST | Body `{"size":N,"crc32":"hex"}`; verifies and acknowledges that one file; the watermark `ack` in the answer moves over the run of acknowledged files from the bottom; idempotent. The size on the card is read again first: a file that changed since it was served (still being written) answers `409` `file_changed`, and the next `/file` sends the whole photo |
| `/preview/<seq>` | GET | Embedded JPEG of a queued `.ARW` (`image/jpeg`, exact `Content-Length`, `X-Preview-Offset`); `404` for a `.JPG`, an unknown seq or no preview; `422` with an error code for a malformed file; read-only, the queue is not touched |

### Transfer timing

Summed over every `/file` stream since ON, aborted ones included, so a slow
transfer can be split into card reads and network sends:

| Field | Meaning |
| --- | --- |
| `xfer_kib` | body bytes sent by `/file`, in KiB |
| `xfer_read_ms` | time in `Fsys_Read` while streaming (card read rate: `xfer_kib / xfer_read_ms`) |
| `xfer_crc_ms` | time computing CRC-32 while streaming |
| `xfer_send_ms` | time in `send`; it grows when the socket buffer is full, i.e. when the network is slower than the card |
| `xfer_reads`, `xfer_read_max_ms` | `Fsys_Read` calls while streaming (cost per call: `xfer_read_ms / xfer_reads`) and the slowest one |
| `xfer_skip_ms` | reading the prefix a `Range` skips (Fsys has no qualified seek) |
| `xfer_precrc_ms` | whole-file CRC passes outside a stream: an `/ack` with a CRC for a file only fetched in bounded ranges (a resume no longer needs one) |
| `tcp_sndbuf` | `SO_SNDBUF` the kernel granted on the last connection (the mod asks for 512 KiB) |

The RAM log (`/log`) keeps the same split per file (`serve_read_ms`,
`serve_crc_ms`, `serve_send_ms`, `serve_ms`) for the last few files.

The PC client resumes with `Range: bytes=<.part size>-`, verifies size + CRC-32,
renames atomically and only then POSTs the ack.

`X-CRC32` on `/file/<seq>` is the literal `pending` when the server does not
hold the file's CRC yet: it computes the CRC during that same stream and has
it once the last byte is sent. This holds for a whole file and for a resume
(`Range: bytes=<start>-`): the skipped prefix is read once, for the skip and
the CRC together, instead of a whole-file CRC pass first. A client must not
compare the header with `pending`; the reference client then reads the CRC from
`/manifest?since=<seq-1>` before renaming the `.part` file, and `/ack` checks
the CRC it sends. A bounded range that stops before the end of the file leaves
the CRC pending; an `/ack` carrying a CRC then computes it (one read of the
file) before comparing.

## Embedded preview (`/preview/<seq>`)

For the phone's instant preview of a RAW file. A Sony `.ARW` is a TIFF file;
the mod reads its first 64 KiB, walks the IFDs and streams one embedded JPEG
in a single forward pass (Fsys has no qualified seek).

Which JPEG: the `JPEGInterchangeFormat` pair (`0x0201`/`0x0202`) of **IFD0**,
the ARW preview slot (1616x1080 on the A6400 per E0789; also 1616x1080, 218 to
559 KB, in five ILCE-7M5 files checked locally; a real A6400 `.ARW` is still to be
checked). Only if IFD0 has no usable
pair: the largest pair of the IFD0 chain and IFD0's SubIFDs. A pair over
2 MiB is never chosen, so a near full-size JPEG (the ILCE-7M5 keeps a 2.5 to
5 MB one in IFD2) is not sent as a preview.

| Answer | When |
| --- | --- |
| `200` | the JPEG, exactly `Content-Length` bytes, after its `FF D8` marker was checked |
| `404` `not_arw` / `unknown_seq` / `no_preview` | a `.JPG` entry, a seq not in the queue, or a TIFF without a pair |
| `422` `not_tiff` / `bad_ifd` / `ifd_too_many_entries` / `ifd_loop` / `preview_out_of_range` / `preview_too_large` / `preview_not_jpeg` | a malformed or truncated file |
| `503` `open_failed` / `read_failed` | Fsys refused the read |

Bounds: no heap; the 64 KiB header is read into the existing streaming
buffer; at most 8 IFDs visited and 256 entries per IFD; every offset and
length is checked against the header buffer and the file size before use; a
JPEG must be 4 bytes to 2 MiB. IFDs past the first 64 KiB are skipped.

## Smart Single-Best

One DCF stem (`DSC0xxxx`) produces at most one transfer:

| Camera wrote | Queued |
| --- | --- |
| `.JPG` only | `DSC0xxxx.JPG` |
| `.ARW` only | `DSC0xxxx.ARW` |
| `.JPG` + `.ARW` | `DSC0xxxx.ARW` only |

A late `.ARW` supersedes an already queued `.JPG` of the same stem; the
superseded record is skipped by the ack watermark.

## Per-file acknowledgements

`POST /ack/<seq>` acknowledges that one file (same `size` and CRC checks as
before). The watermark `ack` (every seq at or below it is acknowledged or
superseded) then moves over the contiguous run of acknowledged records from
the bottom, so a newer photo acknowledged first no longer passes older ones
still pending.

* A client that acks in order sees exactly the cumulative behaviour of before:
  each ack moves the watermark to that seq.
* A record acked above the watermark leaves `/manifest` and `/file` answers
  `404` for it; acking it again is a `duplicate` answer.
* It still holds its ring slot until the watermark passes it: the queue holds
  1,024 records from the watermark up. `ring_free` in `/status` says how many
  more the scan can queue. A client that fetches new photos first should keep
  fetching the oldest pending one too, or new photos wait for room once the
  ring is full.
* OFF saves the highest seq acknowledged (not only the watermark), so the next
  ON never reuses a seq the phone acknowledged, and the highest stem
  acknowledged as the legacy `acked_index` floor, used only when
  `delivered.bin` is unusable.

## Discovery model (no directory API)

The mod reads the card through Sony's **read-only Fsys API** (`Fsys_Open` flag
`1`, `Fsys_Read`, `Fsys_Close`, `Fsys_Stat`) and therefore does not enumerate
directories in v1. Instead it probes `DSC0<index>.ARW`/`.JPG` with `Fsys_Stat`:

* first sweep: `first_index` (default 1) + `discover_span` (9999), 128 probes
  per maintenance tick, stopped after 512 consecutive misses once a run was
  found;
* steady state: one bounded forward window (`probe_forward`, default 8) ahead of
  the last known stem — misses never move the cursor, so an idle camera does not
  walk the range;
* a capture event adds one backward resync window (`probe_back`) to catch a
  numbering reset;
* files under `min_arw`/`min_jpg` are ignored, and probing pauses while a burst
  is being written (`last_capture < 300 ms`); the sweep resumes on the same
  stem afterwards;
* a photo that exists but needs nothing (already acknowledged or already
  queued), or that the full queue (1,024 entries) cannot take yet, counts as
  part of the run, not as a miss, so the watch window lands after the last
  photo on the card even when every photo was already sent;
* photos the full queue refused wait on a separate backfill cursor, walked
  behind the watch window as the phone acknowledges: a new capture is offered
  each free slot first, and a missing stem (a deleted shot) only advances the
  walk, so a gap cannot stall it.

### OFF/ON in one camera session

OFF writes `/tmp_bt/wifisync/state.txt` (the highest seq acknowledged, so seq
numbers continue after it) and `delivered.bin` (one bit per DCF stem the phone acknowledged with
`POST /ack`, with a key of the folder and the filename prefix actually used,
and a CRC-32). `/tmp_bt` is a tmpfs, so both live until the camera powers off.

* With `folder=`, the next ON queues every photo of that folder the phone has
  not acknowledged, including photos numbered below an acknowledged one (B17:
  before, everything below the highest acknowledged number was skipped, so a
  phone that acknowledged a later seq first lost the earlier ones). A photo
  the phone acknowledged in this camera session, with or without `folder=`, is
  not queued again.
* Without `folder=`, ON still sends only photos newer than the card's highest
  number at ON.
* A missing, torn or corrupted `delivered.bin` is ignored and the old floor
  (everything up to the highest acknowledged number) applies: photos may be
  skipped, never sent twice.

`POST /ack/<seq>` records that one photo as delivered (see
[Per-file acknowledgements](#per-file-acknowledgements)); the photos below it
that the phone has not acknowledged stay queued in the current session too.

Directory enumeration through `Fsys_FindFirst/Next` is the next contract to
verify; the DTA layout and the third argument are not qualified yet, so v1 does
not guess them.

## Power states

| State | What happens |
| --- | --- |
| `OFF` | AP down, `bcmdhd` unloaded, WL_REG_ON low |
| `ACTIVE` | AP up; `wl pm 0` |
| `STANDBY` (`standby=low`) | `wl pm 2`, AP stays associated, wake < 200 ms |
| `STANDBY` (`standby=deep`) | AP down + WL_REG_ON low; needs the Phase 2.5 BLE wake (not implemented) |

`ACTIVE -> STANDBY` after `idle_sec` (default 45 s) with an empty queue.

The worker is never held by one client: a request's head (and an `/ack`
body) must arrive within 10 s in all, and the worker waits for its sockets in
200 ms polls with a stop check between them (5 s without progress ends the
call), then reads or writes without blocking. OFF therefore ends a transfer
within one poll slice instead of a socket timeout.

OFF waits 4 s for the worker. If the worker is still alive after that (a
socket call, an Fsys read), the next ON is refused (`on_refused_worker`)
until it has ended: it would otherwise set up the server, the listener and
a second worker under it. Mod Loader v2 zeroes the mod's state at every ON,
so the worker also names itself `wifisync` and keeps its tid in
`/tmp_bt/wifisync/worker` while it runs; ON asks that file. A worker whose
state was zeroed (session 0) leaves its loop at the next check.

Every `ap.sh` call is capped: `up` 30 s, `down` 10 s, `standby`/`active` 4 s.
Inside `up`, the waits for `wlan0` (3 s) and for the AP (5 s) are bounded by
time: without `usleep` in the camera's BusyBox they pause in whole seconds
and count each one as a second (8 pauses at most, not 30 + 25).
`up` returns 5 (`wpa_not_running` in `ap.log`) when the `wpa_supplicant` it
started is not running at the end: no AP, no success. Whether the AP reached
`wpa_state=COMPLETED` within 5 s is only logged (`ap_not_completed`), because
that state has not been seen on a camera yet. `standby` and `active` return
`wl`'s exit code.
The caps count 20 ms sleeps, so on a slow kernel tick the wall time can be
longer; they still bound the wait. Past the cap the script's process group is
killed, `ap_timeout` is logged and `ap_rc` reads 124; `wpa_supplicant -B` and
`dhcpd` daemonize out of that group and are stopped by `ap.sh down`, not by the
kill. ON and OFF run on the camera's menu thread, so an `ap.sh`
blocked in the Wi-Fi driver (`ifconfig`, `wl`, `rmmod` on a wedged chip) used
to freeze the camera at OFF; now the menu thread does not wait for it without bound. A new
capture or a request forces `ACTIVE`.

When Sony's own Wi-Fi holds the chip (`bcmdhd` loaded, not by `ap.sh`: no
`/tmp_bt/wifisync/owned`), `up` refuses with 3 and ON logs `on_refused_ap 3`
without calling `down`; `down` itself does nothing in that state. `ap.sh` only
stops the `wpa_supplicant` and `dhcpd` it started, through its own pid files,
and only while `/proc/<pid>/comm` still names that daemon; Sony's daemons are
never stopped by name.

## Tests and receipts

```bash
# 303 core checks on x86-64 (298 shared assertions + 5 host-only process checks; real files/sockets in the matrix below)
wsl.exe --exec bash -lc "cd '/mnt/c/.../a6400 project' && \
  gcc -std=c11 -Wall -Wextra -Werror -O2 -Imods/wifisync \
  -o artifacts/tests/wifisync/host/wifisync_checks \
  mods/wifisync/wifisync_core.c mods/wifisync/wifisync_checks.c \
  mods/wifisync/test_checks_host.c && \
  ./artifacts/tests/wifisync/host/wifisync_checks"

# end-to-end protocol matrix (158 checks) -> artifacts/tests/wifisync-host-matrix/receipt.json
wsl.exe --exec bash -lc "cd '/mnt/c/.../a6400 project' && python3 mods/wifisync/test_wifisync_host.py"

# Cortex-A5 Thumb + packaging (322 checks for 8.2.5.7; 320 + 2 skips without the live libmpr.so) -> artifacts/tests/wifisync-unicorn/receipt.json
.\venv\Scripts\python.exe mods\wifisync\test_wifisync_unicorn.py artifacts\tests\wifisync-build --no-build
# same for the 8.2.5.7 target -> artifacts/tests/wifisync-unicorn/receipt-ilce_6400_8257.json
.\venv\Scripts\python.exe mods\wifisync\test_wifisync_unicorn.py artifacts\tests\wifisync-build-8257 --no-build --target ilce_6400_8257

# Phase 0 firmware contracts (22 checks) -> artifacts/analysis/wifisync-contracts/manifest.json
.\venv\Scripts\python.exe -m tools.research.wifisync_contracts
```

## Safety

* No `/dev/mem`, no flash access, no SD mount; WL_REG_ON uses the `/dev/gpio`
  ioctl only.
* All writes are under `/tmp_bt/wifisync/`; the SD card is read-only through
  Fsys and only `A:/mods/wifisync.cfg` / `A:/mods/wifisync_ap.sh` are read.
* The capture hook is installed by the loader only while the mod is ON and is
  reverted on OFF.
* Identity checks fail closed: a different `libmpr.so`/`libInfraFsys.so` build
  (size, first 4 KiB FNV, function prologues) leaves the mod OFF.

## Known limits

* The 5 GHz AP has not been run on hardware yet; the script logs
  `5g_unavailable` and refuses unless `allow_2g=1` if `wl bands` does not
  expose the `a` band. That gate is the Phase 1 Go/No-Go.
* `Fsys` calls run from the worker thread with shared glibc TLS (the clone does
  not set `CLONE_SETTLS`); only read-only Fsys entry points are called.
* Numbering across DCF folders (`100MSDCF` → `101MSDCF`) is not followed;
  set `folder=` for a different folder.
* The delivered record is keyed by folder name and filename prefix, not by
  card: after swapping in another card with the same folder name in the same
  camera session, photos whose numbers the phone already acknowledged on the
  first card are skipped. Power-cycling the camera clears the record.
* BLE wake-on-demand (Phase 2.5) is not implemented; `standby=deep` is therefore
  only usable with the phone retrying.
* In the `8.2.5.7` package, the recovered BusyBox 1.13.4 applet table lists
  neither `tee` nor `printf` (applet symlinks not checked), so the four
  `printf … | tee` lines of `wifisync_ap.sh` (lines 85-88) would do nothing
  there; `ws_on()` already writes the same `/proc/sys/net` values before
  `ap.sh up` (read from the code).
