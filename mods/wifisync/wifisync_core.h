/* WiFiSync camera-side core: portable, freestanding, host-testable.
 *
 * The same code is compiled twice:
 *   - into the SMOD v2 mod for im.elf (Cortex-A5, -nostdlib), and
 *   - into the x86-64 host reference server used by the reference client test.
 *
 * Everything platform-specific (Sony Fsys read API, sockets, threads, Wi-Fi
 * power control) is behind the callbacks below, so the queue, Smart
 * Single-Best filter, HTTP/1.1 subset, Range handling and CRC-32 can be
 * verified offline without a camera.
 */
#ifndef WIFISYNC_CORE_H
#define WIFISYNC_CORE_H

#include <stdint.h>

#define WS_QUEUE_CAP        1024u
#define WS_NAME_MAX         13u          /* "DSC01234.ARW" + NUL */
#define WS_PATH_MAX         72u
#define WS_CHUNK_DEFAULT    (256u * 1024u)
#define WS_REQ_MAX          2048u
#define WS_EVENT_TIMEOUT_MS 20000u
#define WS_EVENT_SLICE_MS   200u
#define WS_BURST_QUIET_MS   300u
#define WS_MAX_RANGE        4096u        /* probe steps for the first catch-up */
#define WS_LOG_LINES        32u          /* RAM log ring served at /log */
#define WS_LOG_MSG          24u          /* message bytes kept per line, NUL included */
#define WS_STATUS_MAX       1536u        /* /status body buffer (on the worker's stack) */
#define WS_STATUS_MARGIN    256u         /* room the widest /status must leave for new fields */
#define WS_REQ_DEADLINE_MS  10000u       /* a request's head and /ack body, in all */
#define WS_CFG_MAX          2048u        /* wifisync.cfg bytes read, NUL included */
#define WS_CFG_MAX_LINES    2048u        /* lines ws_parse_cfg() looks at, at most */
/* Pacing of long file loops on the worker (read, CRC, skip, stream): the
 * worker inherits a real-time class from the camera's menu thread, so it
 * pauses (ws_platform.yield) at least this often while it keeps working. */
#define WS_YIELD_MS         50u
#define WS_YIELD_BYTES      (1024u * 1024u)

/* GET /preview/<seq>: the embedded JPEG of a queued .ARW. Every bound below is
 * a hard limit; a file outside them gets a 4xx and is not parsed further. */
#define WS_PREVIEW_HEAD     65536u       /* bytes read from the file start to find the IFDs */
#define WS_PREVIEW_MAX      (2u * 1024u * 1024u)  /* largest embedded JPEG served */
#define WS_PREVIEW_MIN      4u           /* SOI + EOI; a shorter pair means "no preview" */
#define WS_PREVIEW_IFDS     8u           /* IFDs visited per file (IFD0 chain + SubIFDs) */
#define WS_PREVIEW_ENTRIES  256u         /* entries allowed in one IFD */

/* Stems the phone acknowledged in this camera session: one bit per DCF index
 * 0..9999. Carried across OFF/ON by the adapter as a record of
 * WS_DELIVERED_REC bytes: magic, folder key, bitmap, CRC-32 (ws_delivered_*). */
#define WS_DELIVERED_BYTES  1250u
#define WS_DELIVERED_MAGIC  0x31445357u  /* "WSD1" little-endian */
#define WS_DELIVERED_REC    (8u + WS_DELIVERED_BYTES + 4u)

/* DCF extension of a queued file. */
enum ws_ext {
    WS_EXT_NONE = 0,
    WS_EXT_JPG  = 1,
    WS_EXT_ARW  = 2
};

/* CRC state of a queued file. */
enum ws_crc_state {
    WS_CRC_NONE    = 0,   /* not computed and not requested */
    WS_CRC_PENDING = 1,   /* enqueued, background CRC not finished */
    WS_CRC_KNOWN   = 2
};

/* Power state machine (plan section 4.1). */
enum ws_power {
    WS_POWER_OFF     = 0,
    WS_POWER_STANDBY = 1,
    WS_POWER_ACTIVE  = 2
};

/* One queue record. 40 bytes; the plan budget allows 128 B, so the ring plus
 * the streaming buffer stays inside the 512 KiB envelope. */
typedef struct ws_entry {
    uint32_t seq;                    /* manifest id, 1-based, never reused */
    uint32_t index;                  /* DCF stem index (DSC0<index>) */
    uint32_t size;                   /* bytes reported by Fsys_Stat */
    uint32_t crc32;                  /* valid when crc_state == WS_CRC_KNOWN */
    uint32_t mtime;                  /* opaque timestamp from Fsys_Stat */
    uint16_t crc_state;
    uint8_t  ext;                    /* enum ws_ext */
    uint8_t  ready;                  /* 1 = size confirmed, safe to serve */
    char     name[WS_NAME_MAX];
    uint8_t  done;                   /* 1 = acknowledged by its own /ack (it may sit above
                                      * the watermark until the older records are acked) */
} ws_entry;

typedef struct ws_queue {
    ws_entry slot[WS_QUEUE_CAP];
    uint32_t head;                   /* next seq to assign */
    uint32_t ack;                    /* watermark: every seq <= ack is acknowledged or
                                      * superseded; records above it may be acked too (done) */
} ws_queue;

/* Read-only filesystem view (Sony Fsys on the camera, a RAM tree on the host). */
typedef struct ws_fs_ops {
    void *ctx;
    /* 0 on success, negative on error. `size` and `mtime` are written only on success. */
    int (*stat)(void *ctx, const char *path, uint32_t *size, uint32_t *mtime);
    /* 0 on success and *handle set; negative on error. Read-only open. */
    int (*open)(void *ctx, const char *path, void **handle);
    /* > 0 bytes read, 0 = EOF, < 0 = error. */
    int (*read)(void *ctx, void *handle, void *buf, uint32_t len);
    int (*close)(void *ctx, void *handle);
} ws_fs_ops;

/* Connection used by the HTTP layer; the adapter owns the socket. */
typedef struct ws_conn {
    void *ctx;
    /* > 0 bytes, 0 = peer closed, < 0 = error. May block. */
    int (*recv)(void *ctx, void *buf, uint32_t len);
    /* 0 on success, negative on error. Must send everything or fail. */
    int (*send)(void *ctx, const void *buf, uint32_t len);
    /* 1 = readable, 0 = timeout, < 0 = error. */
    int (*wait)(void *ctx, uint32_t timeout_ms);
    /* Optional: called between long-poll slices so the adapter can run its
     * maintenance loop (scan, CRC step, power tick) while a client waits.
     * This keeps the long poll single-threaded and race-free. */
    void (*idle)(void *ctx);
    /* Optional: non-zero when the peer is gone (a poll that does not wait
     * sees POLLHUP, POLLERR or POLLRDHUP). Long file loops check it between
     * reads and stop at once. May be NULL. */
    int (*gone)(void *ctx);
} ws_conn;

/* Clock, logging and AP control callbacks supplied by the adapter. */
typedef struct ws_platform {
    void *ctx;
    uint32_t (*now_ms)(void *ctx);
    void (*log)(void *ctx, const char *msg, uint32_t value);
    /* Change the 5 GHz AP power state (OFF / STANDBY / ACTIVE). 0 on success.
     * Called only on a real transition, never for the same state twice. */
    int (*set_power)(void *ctx, uint32_t state);
    /* Non-zero when the adapter wants the long poll to return immediately
     * (MLV2 OFF / USB mode change). May be NULL. */
    int (*should_stop)(void *ctx);
    /* A short real sleep, so threads of lower priority get the CPU. Called
     * inside every long file loop at least every WS_YIELD_MS of work or
     * WS_YIELD_BYTES read. May be NULL. */
    void (*yield)(void *ctx);
    /* POST /network: a "WSYN" packet (wifisync_ble.h) from the phone on the
     * camera's own AP. 0 when taken, otherwise a WS_BLE_* reason. The
     * adapter joins the network after the reply has gone out. May be NULL
     * (the route then answers 404). */
    int (*set_network)(void *ctx, const uint8_t *pkt, uint32_t len);
} ws_platform;

typedef struct ws_config {
    char     ssid[33];
    char     psk[64];
    char     dcim_dir[WS_PATH_MAX];  /* e.g. "A:/DCIM/100MSDCF" */
    char     prefix[5];              /* 4-char DCF filename prefix, default "DSC0" */
    uint32_t first_index;            /* fallback start when no cursor is known */
    uint32_t probe_forward;          /* steady-state window per scan */
    uint32_t probe_back;             /* resync window behind the cursor */
    uint32_t discover_span;          /* first-sweep span from first_index */
    uint32_t discover_miss_limit;    /* stop the first sweep after this many misses */
    uint32_t scan_budget;            /* probes per scan call (keeps the worker responsive) */
    uint32_t min_jpg;                /* completeness floor, bytes */
    uint32_t min_arw;                /* completeness floor, bytes */
    uint16_t idle_sec;               /* ACTIVE -> STANDBY timeout */
    uint8_t  channel;                /* non-DFS 5 GHz channel (36/40/44/48) */
    uint8_t  width;                  /* 80 / 40 / 20 */
    uint8_t  standby_mode;           /* 0 = low-power Wi-Fi, 1 = deep sleep */
    uint8_t  reserved;
    uint32_t camera_id;              /* stable identity reported by /status */
} ws_config;

#define WS_LIVE 0x4556494Cu   /* "LIVE": set by ws_init(); 0 once the loader zeroed the state */
typedef struct ws_server {
    uint32_t    live;                /* WS_LIVE while this server is set up */
    ws_config   cfg;
    ws_queue    q;
    ws_fs_ops   fs;
    ws_platform plat;

    uint8_t  *io;                  /* streaming buffer, WS_CHUNK_DEFAULT */
    uint32_t    io_cap;
    uint32_t    crc_table[4][256];   /* slice-by-4, built at runtime (not .rodata) */
    uint32_t    crc_ready;

    uint32_t    power;               /* enum ws_power, last state applied */
    uint32_t    start_ms;
    uint32_t    last_activity_ms;
    uint32_t    last_capture_ms;
    uint32_t    last_scan_ms;
    uint32_t    events;              /* bumped on enqueue and on ack */
    uint32_t    capture_count;
    uint32_t    files_served;
    uint32_t    bytes_sent;
    uint32_t    errors;
    uint32_t    next_index;          /* DCF cursor: next stem to probe (0 = discovery not started) */
    uint32_t    scan_end;            /* exclusive end of the current probe window */
    uint32_t    miss_run;            /* consecutive misses in the current window */
    uint32_t    acked_index;         /* highest DCF index acknowledged; also a skip floor:
                                      * stems <= acked_index are never queued */
    uint8_t     discovering;         /* 1 while the bounded first sweep is running */
    uint8_t     window_added;        /* 1 when the current window saw an existing photo
                                      * (queued, or already delivered) */
    uint8_t     pad2[2];
    uint32_t    boot_id;
    char        fw[24];              /* firmware/kernel identity string */
    uint32_t    watch_index;         /* during the first sweep: next stem above the listed
                                      * range, probed every tick for new captures (0 = off) */
    uint32_t    present_hi;          /* highest stem the folder listing found (0 = no listing) */
    uint8_t     present[WS_DELIVERED_BYTES];  /* stems the listing found, up to present_hi */
    uint32_t    refused_index;       /* backfill cursor: next stem the full queue refused,
                                      * walked behind next_index as room appears (0 = none) */
    uint32_t    previews_served;
    uint8_t     delivered[WS_DELIVERED_BYTES];  /* stems acknowledged this camera session */
    uint32_t    pace_ms;             /* clock at the last pause of a long file loop */
    uint32_t    pace_bytes;          /* bytes read since that pause */
    uint32_t    yields;              /* pauses taken (ws_platform.yield calls) */
    uint32_t    ap_up;               /* set by the adapter: 1 while it believes the AP is up */
    uint32_t    ap_rc;               /* set by the adapter: last ap.sh exit code (124 = timed out) */
    /* Observability, set by the adapter and reported by /status and /log. */
    uint32_t    standby_deep;        /* effective standby mode (the submenu overrides standby=) */
    uint32_t    weak_passphrase;     /* 1: the AP passphrase is a public one (ws_psk_is_public) */
    uint32_t    ap_health;           /* bits: 1 wlan0 exists, 2 operstate up, 4 bcmdhd loaded,
                                      * 8 wpa_supplicant alive */
    const char *last_ap_action;      /* "up", "down", "standby", "active" or 0 */
    uint32_t    last_ap_ms;          /* uptime ms when that ap.sh call started */
    uint32_t    worker_beat_ms;      /* uptime ms of the worker's last loop pass */
    /* Set by the adapter when the worker starts: the scheduling class it
     * inherited from the menu thread, and the class it runs in after leaving
     * it (0 = SCHED_OTHER). */
    uint32_t    worker_policy_was;
    uint32_t    worker_prio_was;
    uint32_t    worker_policy;
    uint32_t    client_gone;         /* long loops stopped because the client left or OFF came */
    uint32_t    log_head;            /* lines ever pushed; the ring keeps the last WS_LOG_LINES */
    struct {
        uint32_t ms;
        uint32_t value;
        char     msg[WS_LOG_MSG];
    } log_ring[WS_LOG_LINES];
    uint32_t    acked_hi;            /* highest stem acknowledged by any /ack, in or out of
                                      * order; saved as the OFF/ON floor (ws_saved_floor) */
    uint32_t    acks;                /* accepted acks (per file); the adapters save the
                                      * delivered record when it changes */
    uint32_t    acked_seq_hi;        /* highest seq acknowledged (ws_saved_ack) */
    /* Transfer timing since ON, summed over every /file stream (aborted ones
     * included), for /status: where the time of a transfer goes. */
    uint64_t    xfer_bytes;          /* body bytes sent by /file */
    uint32_t    xfer_read_ms;        /* in fs.read (Fsys_Read on the camera) */
    uint32_t    xfer_crc_ms;         /* CRC-32 while streaming */
    uint32_t    xfer_send_ms;        /* in conn.send (blocks while the socket buffer is full) */
    uint32_t    xfer_reads;          /* fs.read calls while streaming */
    uint32_t    xfer_read_max_ms;    /* slowest single fs.read */
    uint32_t    xfer_skip_ms;        /* reading the prefix a Range skips (no seek) */
    uint32_t    xfer_precrc_ms;      /* whole-file CRC pass outside a stream (an /ack with a
                                      * CRC for a file only fetched in bounded ranges) */
    uint32_t    tcp_sndbuf;          /* set by the adapter: SO_SNDBUF the kernel granted */
} ws_server;

/* ---- initialisation ---------------------------------------------------- */
void ws_init(ws_server *s, const ws_config *cfg, const ws_fs_ops *fs,
             const ws_platform *plat, uint8_t *io, uint32_t io_cap);
void ws_crc_init(ws_server *s);

/* ---- CRC-32 (IEEE 802.3, reflected, init/final 0xFFFFFFFF) -------------- */
uint32_t ws_crc32(const ws_server *s, const void *buf, uint32_t len);
uint32_t ws_crc32_update(const ws_server *s, uint32_t crc, const void *buf, uint32_t len);

/* ---- queue ------------------------------------------------------------- */
void ws_queue_reset(ws_server *s);
/* Append one selected file. Returns the new seq, or 0 when the queue is full,
 * the entry is a duplicate, or the file fails the completeness floor. */
uint32_t ws_queue_push(ws_server *s, uint32_t index, uint8_t ext,
                       const char *name, uint32_t size, uint32_t mtime);
int32_t  ws_queue_find(const ws_server *s, uint32_t seq);       /* slot or -1 */
uint32_t ws_queue_pending(const ws_server *s);
uint32_t ws_queue_next_pending(const ws_server *s);             /* seq or 0 */
/* Acknowledge one record (per file): mark `seq` delivered (its stem too), then
 * advance the watermark over the contiguous run of delivered or superseded
 * records from the bottom. A newer seq acked first does not pass older pending
 * ones; acking in order moves the watermark exactly as the cumulative ack did.
 * No-op for 0, a seq above head, at or below the watermark, superseded, or
 * already done. */
void ws_queue_ack(ws_server *s, uint32_t seq);
/* Records acked above the watermark (they hold ring slots until it passes them). */
uint32_t ws_queue_acked_ahead(const ws_server *s);
/* The acked_index value the adapters save for OFF/ON: the highest stem the
 * phone acknowledged, in or out of order, so a fallback to the legacy floor
 * (no usable delivered record) never sends an acknowledged photo twice. */
uint32_t ws_saved_floor(const ws_server *s);
/* The ack value the adapters save for OFF/ON: the highest seq acknowledged
 * (the watermark, or a record acked above it), so the seq numbering of the
 * next ON never reuses a seq the phone already acknowledged. Equal to the
 * watermark for an in-order client, as before. */
uint32_t ws_saved_ack(const ws_server *s);
/* The value the adapters save for OFF/ON ("ack=" in state.txt), which the
 * next ON restores as both watermark and head: the highest seq ever assigned
 * (head), so the next ON never hands out again a seq a client saw in a
 * manifest, acknowledged or not (a reused seq could name another photo). */
uint32_t ws_seq_floor(const ws_server *s);

/* ---- folder mode: list the card once at ON ---------------------------- */
typedef struct ws_dir_ops {
    void *ctx;
    /* Call each(arg, name) for every entry of `dir` ("A:/DCIM/<folder>").
     * 0 when the directory could be read, < 0 when not (missing, no API). */
    int (*list)(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg);
    /* "A:/DCIM/<highest-named DCF folder>" into out; 0, or < 0 when none. May be NULL. */
    int (*newest_folder)(void *ctx, char *out, uint32_t cap);
} ws_dir_ops;
#define WS_PLAN_FOLDER     0   /* the configured folder holds photos */
#define WS_PLAN_FALLBACK   1   /* it held none: the newest DCF folder (with photos) is used */
#define WS_PLAN_NO_PHOTO   2   /* listing worked, no photo anywhere: tiny first sweep */
#define WS_PLAN_NO_LISTING (-1)  /* nothing could be listed: the caller caps the blind sweep */
/* Folder mode at ON (after ws_init): list cfg.dcim_dir and mark the stems
 * that have a .JPG or .ARW. When it holds none (empty or missing), switch
 * cfg.dcim_dir to the newest DCF folder and list that. The first sweep then
 * covers [lowest, highest] stem found, skips unlisted stems without probing,
 * and new captures above the highest are watched from the first tick.
 * *files gets the number of photos listed. Returns a WS_PLAN_* value. */
int ws_folder_plan(ws_server *s, const ws_dir_ops *ops, uint32_t *files);

/* ---- delivered stems (survive OFF/ON through the adapter) -------------- */
int      ws_delivered_test(const ws_server *s, uint32_t index);
void     ws_delivered_clear(ws_server *s);
/* FNV-1a of dcim_dir and the effective filename prefix ("DSC0" when the
 * configured one is empty): a record from another folder does not apply. */
uint32_t ws_delivered_key(const ws_server *s);
/* The 8-byte record header (magic, key), little-endian; the bitmap follows,
 * then the 4-byte trailer: CRC-32 of header + bitmap. */
void     ws_delivered_header(const ws_server *s, uint8_t out[8]);
void     ws_delivered_trailer(const ws_server *s, uint8_t out[4]);
/* Serialise the whole record into out (cap >= WS_DELIVERED_REC). Returns bytes or 0. */
uint32_t ws_delivered_save(const ws_server *s, uint8_t *out, uint32_t cap);
/* Apply a record. Returns 1 when it is well formed (exact length, magic and
 * CRC): the bitmap is then taken when the folder key matches, or cleared when
 * it does not. Returns 0 (state unchanged) for anything else. */
int      ws_delivered_load(ws_server *s, const uint8_t *rec, uint32_t len);
/* Restore what survives an OFF/ON in one camera session (call after
 * ws_init(); the mod's ws_on() and the host harness both use it):
 *   saved_ack          the ack watermark from state.txt; seq continues after it
 *   saved_acked_index  the legacy high-water mark from state.txt
 *   rec, rec_len       the delivered record (rec may be NULL)
 *   folder_mode        folder= is set: a well-formed record replaces the
 *                      acked_index floor
 *   disc_max_idx       without folder=: the card's highest stem at ON (0 =
 *                      none); only newer photos are sent
 * Returns 1 when the record was applied. */
int      ws_restore(ws_server *s, uint32_t saved_ack, uint32_t saved_acked_index,
                    const uint8_t *rec, uint32_t rec_len, int folder_mode, uint32_t disc_max_idx);

/* ---- embedded preview of a TIFF/ARW file ------------------------------- */
enum ws_preview_rc {
    WS_PV_OK           = 0,
    WS_PV_NONE         = -1,   /* well formed, no usable JPEG pair   -> 404 no_preview */
    WS_PV_NOT_TIFF     = -2,   /* not "II*\0" / "MM\0*", or < 8 bytes -> 422 not_tiff */
    WS_PV_BAD_IFD      = -3,   /* IFD offset or extent past the file -> 422 bad_ifd */
    WS_PV_TOO_MANY     = -4,   /* IFD entry count over the cap       -> 422 ifd_too_many_entries */
    WS_PV_LOOP         = -5,   /* an IFD pointer revisits an IFD     -> 422 ifd_loop */
    WS_PV_OUT_OF_RANGE = -6,   /* JPEG offset/length past the file   -> 422 preview_out_of_range */
    WS_PV_TOO_LARGE    = -7    /* only JPEGs over WS_PREVIEW_MAX     -> 422 preview_too_large */
};
typedef struct ws_preview_loc {
    uint32_t offset;
    uint32_t length;
    uint32_t ifd;                    /* file offset of the IFD that held the pair */
} ws_preview_loc;
/* Locate the preview JPEG from the first `head_len` bytes of a file of
 * `file_size` bytes. Choice, in order:
 *   1. the JPEGInterchangeFormat pair (0x0201/0x0202) of IFD0, Sony's ARW
 *      preview slot (1616x1080 on the A6400 per E0789);
 *   2. otherwise the largest valid pair of the IFD0 chain and IFD0's SubIFDs.
 * Valid: WS_PREVIEW_MIN..WS_PREVIEW_MAX bytes, wholly inside the file. Larger
 * embedded JPEGs (near full-size ones some bodies keep in IFD2) are never
 * chosen. IFDs that start or end past `head_len` are skipped, not parsed.
 * A structural error found after a valid pair does not hide that pair.
 * Returns WS_PV_OK and fills *out, or a negative WS_PV_* code. */
int ws_preview_find(const uint8_t *head, uint32_t head_len, uint32_t file_size,
                    ws_preview_loc *out);

/* ---- capture hook and scanning ---------------------------------------- */
/* Called from the ConPutWriteStill interposition: O(1), no I/O, no locks. */
void ws_note_capture(ws_server *s);
/* Probe the DCIM directory read-only and enqueue newly completed photos.
 * Returns the number of entries added, or a negative error. */
int ws_scan(ws_server *s);
/* One bounded background step: compute the CRC of the oldest pending record.
 * Returns 1 when work was done, 0 when idle, negative on error. */
int ws_crc_step(ws_server *s);

/* ---- power state machine ---------------------------------------------- */
/* OFF -> ACTIVE on the MLV2 menu ON press; ACTIVE -> STANDBY after the idle
 * timeout with an empty queue; any state -> OFF on the MLV2 OFF press. */
void ws_power_on(ws_server *s);
void ws_power_off(ws_server *s);
/* Apply transition rules. `now_ms` comes from the platform clock. */
void ws_power_tick(ws_server *s, uint32_t now_ms);
uint32_t ws_power_state(const ws_server *s);

/* ---- HTTP/1.1 subset --------------------------------------------------- */
/* Serve exactly one request on `c` and return. The adapter closes the socket. */
int ws_http_serve(ws_server *s, ws_conn *c);

/* ---- configuration ----------------------------------------------------- */
/* Parse wifisync.cfg text (key=value lines; '#' comments, blank lines, CRLF
 * and lines without '=' are skipped) into `c`, which holds the defaults.
 * Every line advances the cursor, so the loop ends at the text's NUL; it
 * also stops after WS_CFG_MAX_LINES lines. Returns 1 when a folder= key was applied. */
int ws_parse_cfg(ws_config *c, const char *text);
/* 1 when `psk` is a passphrase published in this repository: the built-in
 * default (also what a psk under 8 characters becomes) or the sample one of
 * wifisync.cfg. Anyone nearby who knows it can join the AP, list and fetch
 * the photos and acknowledge them. ws_init() records it as weak_passphrase. */
int ws_psk_is_public(const char *psk);

/* ---- bounded wait for a helper process ---------------------------------- */
/* The adapter runs ap.sh as a child from the camera's real-time menu thread
 * (ON/OFF) and from the worker (standby/active). An unbounded wait there froze
 * the camera when the script blocked in the Wi-Fi driver, so every wait is
 * capped: poll the child, and past the cap kill its process group. */
#define WS_WAIT_TIMED_OUT   124u
#define WS_WAIT_LOST        125u     /* child reaped elsewhere and no result file: unknown */
typedef struct ws_child_ops {
    void *ctx;
    /* waitpid(pid, WNOHANG): > 0 exited (*status set), 0 still running, < 0 -errno.
     * -ECHILD is expected on the camera: im.elf has a SIGCHLD handler that
     * reaps children, so it can collect ours between two polls. */
    int  (*poll_exit)(void *ctx, int pid, int *status);
    void (*kill_group)(void *ctx, int pid);      /* SIGKILL to the child's process group */
    void (*sleep_ms)(void *ctx, uint32_t ms);
    /* The exit code the child's wrapper wrote to a file: 1 and *rc when the
     * complete file is there, 0 when not (yet). May be NULL. */
    int  (*read_rc)(void *ctx, uint32_t *rc);
    /* A clock (ms) for the cap. May be NULL: the cap then counts the sleeps
     * asked for, which overruns when a sleep lasts longer than asked. */
    uint32_t (*now_ms)(void *ctx);
} ws_child_ops;
/* Wait at most cap_ms (polling every step_ms) for child `pid`. Returns its
 * exit code 0..255 (128 + signal when killed by a signal) from wait4, or
 * from read_rc once wait4 says the child is gone (someone else reaped it);
 * WS_WAIT_TIMED_OUT after killing its group when it outlived the cap;
 * WS_WAIT_LOST when it is gone and no result file came before the cap.
 * *wait_err (may be NULL) gets the first negative wait4 result, 0 if none.
 * Never waits longer than cap_ms plus a short reap window. */
uint32_t ws_wait_bounded(const ws_child_ops *ops, int pid, uint32_t cap_ms, uint32_t step_ms,
                         int *wait_err);

/* Wait until *flag reads 0, by clock: at most timeout_ms of now_ms() time,
 * whatever each sleep really lasts (with HZ=100 a 1 ms sleep can take 10 ms,
 * so counting sleeps is not a time bound). Returns 0 when the flag cleared,
 * -1 on timeout. */
typedef struct ws_clock_ops {
    void *ctx;
    uint32_t (*now_ms)(void *ctx);
    void (*sleep_ms)(void *ctx, uint32_t ms);
} ws_clock_ops;
int ws_wait_flag_clear(const volatile uint32_t *flag, uint32_t timeout_ms, uint32_t step_ms,
                       const ws_clock_ops *ops);

/* What the worker does with one poll() result on its listening socket. */
enum ws_poll_step {
    WS_POLL_IDLE    = 0,   /* timeout or EINTR: poll already waited */
    WS_POLL_ACCEPT  = 1,   /* POLLIN: a connection is pending */
    WS_POLL_BACKOFF = 2    /* error, or ready without POLLIN (POLLERR/POLLHUP/POLLNVAL):
                            * poll returns at once, so sleep before the next pass */
};
int ws_poll_step(int poll_rc, uint32_t revents);

/* ap.sh `up` exit code when Sony's own Wi-Fi holds the chip (bcmdhd loaded,
 * not by ap.sh): nothing of ours was started. */
#define WS_AP_SONY_BUSY     3u
/* After an ON that could not bring the AP up: 1 when the adapter must undo
 * its own partial bring-up with `ap.sh down`, 0 when ap.sh refused because
 * Sony's Wi-Fi holds the chip (a `down` would touch Sony's daemons). */
int ws_on_refused_needs_down(uint32_t ap_rc);

/* What the adapter's ON may do, from its own flags. The worker can outlive
 * the bounded OFF wait (a socket timeout is longer, a slow client keeps a
 * send going), and it works on the same ws_server, listener and stack that
 * ON sets up again: ON must refuse until that thread has really ended. */
enum ws_on_gate {
    WS_ON_START        = 0,   /* nothing running: set up and start */
    WS_ON_ALREADY      = 1,   /* already ON */
    WS_ON_WORKER_ALIVE = 2    /* OFF was pressed, the old worker has not ended yet */
};
int ws_on_gate(uint32_t ready, uint32_t worker_running);
/* Is `comm` (what /proc/<pid>/comm holds, len bytes, a trailing newline or
 * none) exactly the name `name`? */
int ws_comm_is(const char *comm, uint32_t len, const char *name);

/* ---- RAM log ring ---------------------------------------------------- */
/* Keep one log line (message truncated to WS_LOG_MSG - 1 bytes). GET /log
 * returns the kept lines, oldest first, as "ms msg value". */
void ws_log_push(ws_server *s, uint32_t ms, const char *msg, uint32_t value);

/* ---- helpers shared with the adapters and tests ----------------------- */
uint32_t ws_strlen(const char *s);
int      ws_streq(const char *a, const char *b);
int      ws_strneq(const char *a, const char *b, uint32_t n);
void     ws_memcpy(void *dst, const void *src, uint32_t n);
void     ws_memset(void *dst, uint8_t v, uint32_t n);
int      ws_memcmp(const void *a, const void *b, uint32_t n);
int      ws_parse_u32(const char *s, uint32_t *out);
/* Build "<dir>/DSC0<index>.<EXT>" into out (WS_PATH_MAX). Returns 0 on success. */
int      ws_build_path(const ws_config *cfg, uint32_t index, uint8_t ext, char *out);
/* Build "DSC0<index>.<EXT>" into out (WS_NAME_MAX). */
int      ws_build_name(uint32_t index, uint8_t ext, char *out);
const char *ws_ext_name(uint8_t ext);

#endif /* WIFISYNC_CORE_H */
