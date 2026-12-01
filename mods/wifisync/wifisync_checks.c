/* WiFiSync offline verification suite.
 *
 * Freestanding (no libc) so the same object runs on the x86-64 host and inside
 * Unicorn as Cortex-A5 Thumb. Every check writes one {name, pass} record into
 * the exported table; the Unicorn driver prints them without trusting stdout.
 */
#include "wifisync_core.h"

#ifdef WS_CHECK_DEBUG
#include <stdio.h>
#define WS_DBG(...) do { fprintf(stderr, __VA_ARGS__); fflush(stderr); } while (0)
#else
#define WS_DBG(...) do { } while (0)
#endif

typedef struct ws_check_result {
    const char *name;
    uint32_t pass;
} ws_check_result;

#define WS_MAX_CHECKS 320u

ws_check_result g_checks[WS_MAX_CHECKS];
uint32_t g_check_count;
uint32_t g_check_fail;

static void chk(const char *name, int cond) {
    if (g_check_count >= WS_MAX_CHECKS) return;
    g_checks[g_check_count].name = name;
    g_checks[g_check_count].pass = cond ? 1u : 0u;
    g_check_count++;
    if (!cond) g_check_fail++;
}

/* ---------------------------------------------------------- fake platform */

typedef struct fake_file {
    uint32_t index;
    uint32_t size;
    uint32_t pos;
    uint8_t  ext;
    uint8_t  used;
    const uint8_t *data;             /* optional real bytes; zeros past data_len */
    uint32_t data_len;
} fake_file;

#define FAKE_FILES 16u

typedef struct fake_fs {
    fake_file f[FAKE_FILES];
    uint32_t  now;
    uint32_t  stats;                 /* Fsys_Stat calls, to bound the sweep's cost */
    uint32_t  power_calls;
    uint32_t  last_power;
    uint32_t  log_lines;
    uint32_t  reads;                 /* fs_read calls, to count the passes over a file */
    uint32_t  pace_read_ms;          /* clock advance per fs_read (worker pacing checks) */
    uint32_t  pace_stat_ms;          /* clock advance per fs_stat */
    uint32_t  yields;                /* ws_platform.yield calls */
    uint32_t  read_cost_ms;          /* clock advance per fs_read call (transfer timing) */
} fake_fs;

static fake_fs g_fs;
static void fake_yield(void *ctx) { (void)ctx; g_fs.yields++; }
/* Read faults for the I/O error branches: at most g_read_chunk bytes per read
 * (0 = no limit); -1 once the position reaches g_read_fail_at, 0 (EOF) once
 * it reaches g_read_eof_at (0 = never). */
static uint32_t g_read_chunk, g_read_fail_at, g_read_eof_at;
static uint8_t g_io[4096];
static ws_server g_srv;

static const uint8_t *base_name_of(const char *path) {
    const char *p = path, *b = path;
    while (*p) { if (*p == '/') b = p + 1; p++; }
    return (const uint8_t *)b;
}

static int fake_parse(const char *path, uint32_t *index, uint8_t *ext) {
    const uint8_t *n = base_name_of(path);
    /* DSC0<4 digits>.JPG|ARW */
    uint32_t v = 0, i;
    if (n[0] != 'D' || n[1] != 'S' || n[2] != 'C' || n[3] != '0') return -1;
    for (i = 0; i < 4u; i++) {
        if (n[4 + i] < '0' || n[4 + i] > '9') return -1;
        v = v * 10u + (uint32_t)(n[4 + i] - '0');
    }
    if (n[8] != '.') return -1;
    if (n[9] == 'A' && n[10] == 'R' && n[11] == 'W') *ext = WS_EXT_ARW;
    else if (n[9] == 'J' && n[10] == 'P' && n[11] == 'G') *ext = WS_EXT_JPG;
    else return -1;
    *index = v;
    return 0;
}

/* Optional dense range of JPG stems [lo, hi], for cases with more files than
 * FAKE_FILES (queue-full behaviour). Disabled when range_hi == 0. */
static uint32_t g_range_lo, g_range_hi;
static uint32_t g_range_arw;         /* 1: every range stem also has a .ARW (RAW+JPG) */
static fake_file g_range_file;

static fake_file *fake_lookup(uint32_t index, uint8_t ext) {
    uint32_t i;
    if (g_range_hi && index >= g_range_lo && index <= g_range_hi &&
        (ext == WS_EXT_JPG || (ext == WS_EXT_ARW && g_range_arw))) {
        g_range_file.used = 1;
        g_range_file.index = index;
        g_range_file.ext = ext;
        g_range_file.size = (ext == WS_EXT_ARW) ? 200000u : 2000u;
        return &g_range_file;
    }
    for (i = 0; i < FAKE_FILES; i++)
        if (g_fs.f[i].used && g_fs.f[i].index == index && g_fs.f[i].ext == ext)
            return &g_fs.f[i];
    return 0;
}

static void fake_put_data(uint32_t index, uint8_t ext, uint32_t size,
                          const uint8_t *data, uint32_t data_len) {
    uint32_t i;
    for (i = 0; i < FAKE_FILES; i++) {
        if (!g_fs.f[i].used) {
            g_fs.f[i].used = 1;
            g_fs.f[i].index = index;
            g_fs.f[i].ext = ext;
            g_fs.f[i].size = size;
            g_fs.f[i].data = data;
            g_fs.f[i].data_len = data_len;
            return;
        }
    }
}

static void fake_put(uint32_t index, uint8_t ext, uint32_t size) {
    fake_put_data(index, ext, size, 0, 0);
}

static int fs_stat(void *ctx, const char *path, uint32_t *size, uint32_t *mtime) {
    uint32_t index;
    uint8_t ext;
    fake_file *f;
    (void)ctx;
    g_fs.stats++;
    g_fs.now += g_fs.pace_stat_ms;
    if (fake_parse(path, &index, &ext) != 0) return -1;
    f = fake_lookup(index, ext);
    if (!f) return -1;
    *size = f->size;
    *mtime = 0x20260000u + index;
    return 0;
}

static int fs_open(void *ctx, const char *path, void **handle) {
    uint32_t index;
    uint8_t ext;
    fake_file *f;
    (void)ctx;
    if (fake_parse(path, &index, &ext) != 0) return -1;
    f = fake_lookup(index, ext);
    if (!f) return -2;
    f->pos = 0;
    *handle = f;
    return 0;
}

static uint8_t pattern_byte(uint32_t index, uint32_t pos) {
    return (uint8_t)((index * 131u + pos * 31u + 7u) & 0xFFu);
}

static uint32_t g_reads, g_zero_at_read;   /* zero the server inside that read (0 = never) */
static int fs_read(void *ctx, void *handle, void *buf, uint32_t len) {
    fake_file *f = (fake_file *)handle;
    uint8_t *out = (uint8_t *)buf;
    uint32_t i;
    (void)ctx;
    if (!f) return -1;
    g_fs.reads++;
    g_fs.now += g_fs.pace_read_ms;
    g_fs.now += g_fs.read_cost_ms;
    if (g_read_fail_at && f->pos >= g_read_fail_at) return -1;
    if (g_read_eof_at && f->pos >= g_read_eof_at) return 0;
    if (g_read_eof_at && len > g_read_eof_at - f->pos) len = g_read_eof_at - f->pos;
    if (++g_reads == g_zero_at_read) ws_memset(&g_srv, 0, sizeof(g_srv));   /* the loader at an ON */
    if (f->pos >= f->size) return 0;
    if (len > f->size - f->pos) len = f->size - f->pos;
    if (g_read_chunk && len > g_read_chunk) len = g_read_chunk;
    for (i = 0; i < len; i++) {
        uint32_t at = f->pos + i;
        if (f->data) out[i] = (at < f->data_len) ? f->data[at] : 0u;
        else out[i] = pattern_byte(f->index, at);
    }
    f->pos += len;
    return (int)len;
}

static int fs_close(void *ctx, void *handle) { (void)ctx; (void)handle; return 0; }
static uint32_t now_ms(void *ctx) { (void)ctx; return g_fs.now; }
/* The last log lines, to check the request lines. */
#define CAP_LINES 8u
static struct { char msg[WS_LOG_MSG]; uint32_t value; } g_cap[CAP_LINES];
static uint32_t g_cap_n;

static void plog(void *ctx, const char *msg, uint32_t value) {
    (void)ctx;
    {
        uint32_t i = 0, k = g_cap_n++ % CAP_LINES;
        while (msg[i] && i + 1u < WS_LOG_MSG) { g_cap[k].msg[i] = msg[i]; i++; }
        g_cap[k].msg[i] = 0;
        g_cap[k].value = value;
    }
#ifdef WS_CHECK_DEBUG
    WS_DBG("log %s %u\n", msg, value);
#else
    (void)msg; (void)value;
#endif
    g_fs.log_lines++;
}
static int set_power(void *ctx, uint32_t state) {
    (void)ctx;
    g_fs.power_calls++;
    g_fs.last_power = state;
    return 0;
}

/* --------------------------------------------------------------- fake conn */

typedef struct fake_conn {
    ws_server *srv;
    char  req[1024];
    uint32_t req_len;
    uint32_t req_pos;
    char  resp[320000];
    uint32_t resp_len;
    uint32_t wait_slices;
    uint32_t wait_limit;
    int   wait_wakes;
    int   overflow;
    uint32_t gone_at_read;           /* the client is gone once g_fs.reads reaches it (0 = never) */
} fake_conn;

static fake_conn g_conn;
static uint32_t g_stop_at_read;      /* should_stop() once g_fs.reads reaches it (0 = never) */

static int fc_gone(void *ctx) {
    fake_conn *c = (fake_conn *)ctx;
    return (c->gone_at_read && g_fs.reads >= c->gone_at_read) ? 1 : 0;
}

static int fake_should_stop(void *ctx) {
    (void)ctx;
    return (g_stop_at_read && g_fs.reads >= g_stop_at_read) ? 1 : 0;
}

static int fc_recv(void *ctx, void *buf, uint32_t len) {
    fake_conn *c = (fake_conn *)ctx;
    uint32_t left = c->req_len - c->req_pos;
    uint32_t n = (len < left) ? len : left;
    WS_DBG("fc_recv len=%u left=%u\n", len, left);
    if (n == 0) return 0;
    ws_memcpy(buf, c->req + c->req_pos, n);
    c->req_pos += n;
    return (int)n;
}

static int fc_send(void *ctx, const void *buf, uint32_t len) {
    fake_conn *c = (fake_conn *)ctx;
    if (c->resp_len + len > sizeof(c->resp)) { c->overflow = 1; return -1; }
    ws_memcpy(c->resp + c->resp_len, buf, len);
    c->resp_len += len;
    return 0;
}

static int fc_wait(void *ctx, uint32_t ms) {
    fake_conn *c = (fake_conn *)ctx;
    (void)ms;
    c->wait_slices++;
    /* Emulate a wake-up after N slices by fabricating a capture. */
    if (c->wait_wakes && c->wait_slices == c->wait_limit) {
        ws_note_capture(c->srv);
        return 1;
    }
    return 0;
}

static void conn_init(fake_conn *c, ws_server *s, const char *req) {
    ws_memset(c, 0, sizeof(*c));
    c->srv = s;
    c->req_len = ws_strlen(req);
    ws_memcpy(c->req, req, c->req_len);
}

static ws_conn conn_ops(fake_conn *c) {
    ws_conn k;
    k.ctx = c;
    k.recv = fc_recv;
    k.send = fc_send;
    k.wait = fc_wait;
    k.idle = 0;
    k.gone = fc_gone;
    return k;
}

/* Independent bitwise CRC-32 reference (no table shared with the core). */
static uint32_t ref_crc32(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu, i, b;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8u; b++) crc = (crc & 1u) ? (0xEDB88320u ^ (crc >> 1)) : (crc >> 1);
    }
    return crc ^ 0xFFFFFFFFu;
}

static int contains(const char *hay, const char *needle) {
    uint32_t n = ws_strlen(needle);
    if (!n) return 1;
    while (*hay) {
        if (ws_strneq(hay, needle, n)) return 1;
        hay++;
    }
    return 0;
}

static const char *strstr_local(const char *h, const char *n) {
    uint32_t len = ws_strlen(n);
    if (!len) return h;
    while (*h) {
        if (ws_strneq(h, n, len)) return h;
        h++;
    }
    return 0;
}

/* Parse "Content-Length: N" out of a response head. */
static uint32_t resp_content_length(const char *r) {
    const char *p = r;
    while ((p = strstr_local(p, "Content-Length: ")) != 0) {
        uint32_t v = 0;
        if (ws_parse_u32(p + 16, &v) == 0) return v;
        p += 16;
    }
    return 0xFFFFFFFFu;
}

/* ------------------------------------------------------------------ checks */

static const char *resp_body(const char *resp) {
    const char *p = resp;
    while (*p) {
        if (ws_strneq(p, "\r\n\r\n", 4)) return p + 4;
        p++;
    }
    return 0;
}

static void reset_all(void) {
    ws_config cfg;
    ws_fs_ops fs;
    ws_platform plat;
    ws_memset(&g_fs, 0, sizeof(g_fs));
    ws_memset(&cfg, 0, sizeof(cfg));
    /* deterministic defaults */
    cfg.ssid[0] = 'A'; cfg.ssid[1] = '6'; cfg.ssid[2] = '4';   /* "A64" */
    cfg.psk[0] = 'x';
    cfg.dcim_dir[0] = 'A'; cfg.dcim_dir[1] = ':'; cfg.dcim_dir[2] = '/';
    cfg.dcim_dir[3] = 'D'; cfg.dcim_dir[4] = 'C'; cfg.dcim_dir[5] = 'I';
    cfg.dcim_dir[6] = 'M'; cfg.dcim_dir[7] = '/';
    cfg.dcim_dir[8] = '1'; cfg.dcim_dir[9] = '0'; cfg.dcim_dir[10] = '0';
    cfg.dcim_dir[11] = 'M'; cfg.dcim_dir[12] = 'S'; cfg.dcim_dir[13] = 'D';
    cfg.dcim_dir[14] = 'C'; cfg.dcim_dir[15] = 'F'; cfg.dcim_dir[16] = 0;
    cfg.first_index = 1;
    cfg.probe_forward = 16;
    cfg.probe_back = 4;
    cfg.discover_span = 9999;
    cfg.discover_miss_limit = 32;
    cfg.scan_budget = 128;
    cfg.min_jpg = 1000;
    cfg.min_arw = 100000;
    cfg.idle_sec = 45;
    cfg.channel = 36;
    cfg.width = 80;
    cfg.camera_id = 0xA6400001u;
    fs.ctx = &g_fs; fs.stat = fs_stat; fs.open = fs_open; fs.read = fs_read; fs.close = fs_close;
    ws_memset(&plat, 0, sizeof(plat));
    plat.ctx = &g_fs; plat.now_ms = now_ms; plat.log = plog; plat.set_power = set_power;
    plat.should_stop = fake_should_stop;
    g_stop_at_read = 0;
    plat.yield = fake_yield;
    ws_init(&g_srv, &cfg, &fs, &plat, g_io, sizeof(g_io));
    ws_memcpy(g_srv.fw, "test-1", 7);
    g_fs.now = 100000u;
}

static void run_protocol_checks(void) {
    ws_conn k;
    char req[256];
#define c g_conn

    /* /status */
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\nHost: x\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("http_status_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("http_status_json", contains(c.resp, "\"power_state\":"));
        chk("http_status_identity", contains(c.resp, "a6400001"));
        chk("http_status_queue_len", contains(c.resp, "\"queue_len\":1"));
        chk("http_status_no_overflow", c.overflow == 0);
    }

    /* Manifest lists the queued ARW only. */
    conn_init(&c, &g_srv, "GET /manifest?since=0 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("manifest_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("manifest_arw_only", contains(c.resp, "DSC00001.ARW") && !contains(c.resp, "DSC00001.JPG"));
        chk("manifest_size", contains(c.resp, "\"size\":200000"));
    }

    /* Full file: body length, CRC header and payload. */
    conn_init(&c, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        uint32_t body_len = resp_content_length(c.resp) == 0xFFFFFFFFu ? 0 : resp_content_length(c.resp);
        chk("file_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("file_length", body_len == 200000u);
        chk("file_crc_header", contains(c.resp, "X-CRC32: "));
        chk("file_name_header", contains(c.resp, "X-File-Name: DSC00001.ARW"));
        chk("file_connection_close", contains(c.resp, "Connection: close"));
        chk("file_first_byte", body && (uint8_t)body[0] == pattern_byte(1, 0));
        chk("file_last_byte", body && (uint8_t)body[body_len - 1u] == pattern_byte(1, body_len - 1u));
    }

    /* Range resume: bytes=100000- must be the second half of the same pattern. */
    conn_init(&c, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=100000-\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("range_206", rc == 0 && contains(c.resp, "HTTP/1.1 206 Partial Content"));
        chk("range_content_range", contains(c.resp, "Content-Range: bytes 100000-199999/200000"));
        chk("range_length", resp_content_length(c.resp) == 100000u);
        chk("range_body_starts_at_offset",
            body && (uint8_t)body[0] == pattern_byte(1, 100000u));
        chk("range_body_ends_at_offset",
            body && (uint8_t)body[99999] == pattern_byte(1, 199999u));
    }

    /* Bounded Range with an explicit end. */
    conn_init(&c, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=10-19\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("range_bounded_206", rc == 0 && contains(c.resp, "Content-Range: bytes 10-19/200000"));
        chk("range_bounded_length", resp_content_length(c.resp) == 10u);
        chk("range_bounded_body", body && (uint8_t)body[0] == pattern_byte(1, 10u));
    }

    /* Ack is rejected when the reported size does not match. */
    conn_init(&c, &g_srv, "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":999999}");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("ack_size_mismatch_409", rc == 0 && contains(c.resp, "409"));
        chk("ack_mismatch_keeps_watermark", g_srv.q.ack == 0u);
    }

    /* Ack idempotence and watermark. */
    conn_init(&c, &g_srv, "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":200000}");
    k = conn_ops(&c);
    {
        int rc;
        WS_DBG("ack req_len=%u first=%c\n", c.req_len, c.req[0]);
        rc = ws_http_serve(&g_srv, &k);
        WS_DBG("ack rc=%d resp=%.120s\n", rc, c.resp);
        chk("ack_200", rc == 0 && contains(c.resp, "\"acked\":true"));
        chk("ack_watermark", g_srv.q.ack == 1u);
        chk("ack_index_memory", g_srv.acked_index == 1u);
    }
    conn_init(&c, &g_srv, "POST /ack/1 HTTP/1.1\r\nContent-Length: 0\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("ack_repeat_ok", rc == 0 && contains(c.resp, "\"acked\":true") &&
                             contains(c.resp, "\"duplicate\":true"));
        chk("ack_repeat_stable", g_srv.q.ack == 1u);
    }

    /* Unknown sequence. */
    conn_init(&c, &g_srv, "GET /file/99 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("file_unknown_404", rc == 0 && contains(c.resp, "404"));
    }

    /* Long poll: wakes when a capture is noted inside the wait loop. */
    ws_memset(req, 0, sizeof(req));
    {
        const char *s = "GET /events?since=1 HTTP/1.1\r\n\r\n";
        uint32_t n = ws_strlen(s);
        ws_memcpy(req, s, n);
    }
    conn_init(&c, &g_srv, req);
    c.wait_wakes = 1;
    c.wait_limit = 2;
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        WS_DBG("events rc=%d resp=%.160s\n", rc, c.resp);
        chk("events_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK"));
        chk("events_woke", contains(c.resp, "\"woke\":true"));
        chk("events_bounded", c.wait_slices <= 3u);
    }

    /* Bad request line. */
    conn_init(&c, &g_srv, "nonsense\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        chk("bad_request_400", rc == 0 && contains(c.resp, "400"));
    }
#undef c
}

typedef struct ws_buf_lite { char *p; uint32_t len, cap; } ws_buf_lite;

static void blite_init(ws_buf_lite *b, char *p, uint32_t cap) { b->p = p; b->len = 0; b->cap = cap; p[0] = 0; }

static void blite_puts(ws_buf_lite *b, const char *s) {
    while (*s && b->len + 1u < b->cap) b->p[b->len++] = *s++;
    b->p[b->len] = 0;
}

static void blite_putu(ws_buf_lite *b, uint32_t v) {
    char tmp[10];
    uint32_t i = 0;
    do { tmp[i++] = (char)('0' + (v % 10u)); v /= 10u; } while (v && i < 10u);
    while (i && b->len + 1u < b->cap) b->p[b->len++] = tmp[--i];
    b->p[b->len] = 0;
}

/* Run the bounded first sweep to its end. */
static void sweep(void) {
    uint32_t k;
    g_srv.next_index = 0;
    for (k = 0; k < 400u && (k == 0u || g_srv.discovering); k++) ws_scan(&g_srv);
}

/* Mark stems [lo, hi] as acknowledged in an earlier run, as a restored record would. */
static void mark_delivered(uint32_t lo, uint32_t hi) {
    uint32_t i;
    for (i = lo; i <= hi; i++)
        g_srv.delivered[i >> 3] = (uint8_t)(g_srv.delivered[i >> 3] | (1u << (i & 7u)));
}

static uint32_t queued_stems_between(uint32_t lo, uint32_t hi) {
    uint32_t seq, n = 0;
    for (seq = g_srv.q.ack + 1u; seq <= g_srv.q.head; seq++) {
        const ws_entry *e = &g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP];
        if (e->seq == seq && e->ready && e->index >= lo && e->index <= hi) n++;
    }
    return n;
}

static void post_ack(uint32_t seq, uint32_t size) {
    char req[96], body[24];
    ws_buf_lite b, j;
    ws_conn k;
    blite_init(&j, body, sizeof(body));
    blite_puts(&j, "{\"size\":");
    blite_putu(&j, size);
    blite_puts(&j, "}");
    blite_init(&b, req, sizeof(req));
    blite_puts(&b, "POST /ack/");
    blite_putu(&b, seq);
    blite_puts(&b, " HTTP/1.1\r\nContent-Length: ");
    blite_putu(&b, j.len);
    blite_puts(&b, "\r\n\r\n");
    blite_puts(&b, body);
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

/* An old client: acknowledge every pending seq up to `to`, oldest first. */
static void ack_in_order(uint32_t to) {
    uint32_t seq;
    for (seq = g_srv.q.ack + 1u; seq <= to; seq++) ws_queue_ack(&g_srv, seq);
}

/* B17: what an OFF/ON must and must not bring back, plus the cursor rules.
 * Every restore goes through ws_restore(), the function ws_on() calls. */
static void run_backfill_checks(void) {
    uint8_t rec[WS_DELIVERED_REC];
    uint32_t n, k;

    /* Run 1: ten photos, the phone acknowledges seq 8 while 1-7 are pending.
     * Acks are per file: the watermark stays below the pending photos. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    sweep();
    chk("b17_run1_queued_10", g_srv.q.head == 10u);
    ws_queue_ack(&g_srv, 8);
    chk("b17_late_ack_keeps_watermark", g_srv.q.ack == 0u && g_srv.acked_index == 0u &&
                                        g_srv.acked_hi == 8u);
    chk("b17_delivered_only_acked_stem",
        ws_delivered_test(&g_srv, 8) && !ws_delivered_test(&g_srv, 7) && !ws_delivered_test(&g_srv, 1));

    /* An older pending seq acked afterwards is a normal ack (it was not
     * passed); a wrong size is refused and records nothing. */
    post_ack(3, 2000);
    chk("out_of_order_ack_records_photo", contains(g_conn.resp, "\"acked\":true") &&
                                          !contains(g_conn.resp, "\"duplicate\"") &&
                                          ws_delivered_test(&g_srv, 3) && g_srv.q.ack == 0u);
    post_ack(4, 1999);
    chk("out_of_order_ack_wrong_size_409", contains(g_conn.resp, "409") && !ws_delivered_test(&g_srv, 4));
    n = ws_delivered_save(&g_srv, rec, sizeof(rec));
    chk("b17_record_size", n == WS_DELIVERED_REC && ws_delivered_save(&g_srv, rec, 8) == 0u);

    /* OFF/ON with folder=: the record replaces the acked_index floor. */
    reset_all();
    chk("restore_folder_applies", ws_restore(&g_srv, 8, 8, rec, n, 1, 0) == 1 &&
                                  g_srv.acked_index == 0u && g_srv.q.ack == 8u && g_srv.q.head == 8u);
    sweep();
    chk("b17_unacked_below_requeued", queued_stems_between(1, 7) == 6u &&
                                      queued_stems_between(3, 3) == 0u);
    chk("b17_acked_stem_not_resent", queued_stems_between(8, 8) == 0u);
    chk("b17_rest_requeued", queued_stems_between(9, 10) == 2u && g_srv.q.head == 16u);
    chk("b17_cursor_after_run", g_srv.next_index == 11u);

    /* Without folder=: the record is applied but the floor stays, and the
     * card's highest stem at ON raises it ("new photos only"). */
    reset_all();
    chk("restore_no_folder_keeps_floor", ws_restore(&g_srv, 8, 8, rec, n, 0, 0) == 1 &&
                                         g_srv.acked_index == 8u);
    reset_all();
    chk("restore_disc_max_floor", ws_restore(&g_srv, 0, 0, 0, 0, 0, 20) == 0 && g_srv.acked_index == 20u &&
                                  g_srv.next_index == 21u && g_srv.discovering == 0u);
    /* No usable record: the legacy floor stays, so nothing is sent twice. */
    reset_all();
    chk("restore_no_record_legacy_floor", ws_restore(&g_srv, 8, 8, 0, 0, 1, 0) == 0 &&
                                          g_srv.acked_index == 8u);

    /* Records that must not apply. */
    reset_all();
    chk("record_short_ignored", ws_delivered_load(&g_srv, rec, n - 1u) == 0);
    chk("record_overlong_ignored", ws_delivered_load(&g_srv, rec, n + 1u) == 0);
    rec[0] ^= 0xFFu;
    chk("record_bad_magic_ignored", ws_delivered_load(&g_srv, rec, n) == 0);
    rec[0] ^= 0xFFu;
    rec[8 + 1] ^= 0x01u;                                /* one bitmap bit */
    chk("record_bad_crc_ignored", ws_restore(&g_srv, 8, 8, rec, n, 1, 0) == 0 && g_srv.acked_index == 8u &&
                                  !ws_delivered_test(&g_srv, 8));
    rec[8 + 1] ^= 0x01u;
    reset_all();
    g_srv.cfg.dcim_dir[10] = '1';                       /* A:/DCIM/101MSDCF */
    mark_delivered(5, 5);
    chk("record_other_folder_clears", ws_restore(&g_srv, 8, 8, rec, n, 1, 0) == 1 &&
                                      !ws_delivered_test(&g_srv, 8) && !ws_delivered_test(&g_srv, 5));

    /* A session without folder= (prefix found on the card, "DSC0"), then one
     * with folder= (prefix left empty): the same files, the same key, so the
     * photo acknowledged first is not sent again. */
    reset_all();
    g_srv.cfg.prefix[0] = 'D'; g_srv.cfg.prefix[1] = 'S'; g_srv.cfg.prefix[2] = 'C'; g_srv.cfg.prefix[3] = '0';
    g_range_lo = 1; g_range_hi = 4;
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 4);         /* 1-4 on the card at ON */
    g_range_hi = 5;                                     /* new shot */
    ws_scan(&g_srv);
    chk("mode_switch_new_shot_queued", g_srv.q.head == 1u && g_srv.q.slot[0].index == 5u);
    ws_queue_ack(&g_srv, 1);
    n = ws_delivered_save(&g_srv, rec, sizeof(rec));
    reset_all();                                        /* folder=: cfg.prefix is empty */
    chk("mode_switch_keeps_record", ws_restore(&g_srv, 1, 5, rec, n, 1, 0) == 1 &&
                                    ws_delivered_test(&g_srv, 5));
    g_range_lo = 1; g_range_hi = 5;
    sweep();
    chk("mode_switch_no_resend", queued_stems_between(5, 5) == 0u && queued_stems_between(1, 4) == 4u);

    /* Everything delivered: nothing is queued and the watch cursor lands
     * after the last photo, so the next capture is found. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    mark_delivered(1, 10);
    sweep();
    chk("all_delivered_none_queued", g_srv.q.head == 0u && g_srv.discovering == 0u);
    chk("all_delivered_cursor_after_last", g_srv.next_index == 11u);
    g_range_hi = 11;
    ws_scan(&g_srv);
    chk("all_delivered_next_capture_found", g_srv.q.head == 1u && g_srv.q.slot[0].index == 11u);

    /* Full queue followed by delivered photos: the cursor goes to the end of
     * the card; the refused stems wait on the backfill cursor. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1200;
    mark_delivered(1101, 1200);
    sweep();
    chk("full_then_delivered_stops_at_cap", g_srv.q.head == WS_QUEUE_CAP);
    chk("full_then_delivered_cursor", g_srv.next_index == 1201u && g_srv.refused_index == WS_QUEUE_CAP + 1u);

    /* Full queue, then a gap of 10 deleted shots, then 10 more photos: the
     * steady window (8 stems) could not cross the gap; the backfill cursor
     * walks across it. A new shot gets the first free slot. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    for (k = 1111; k <= 1120u; k++) fake_put(k, WS_EXT_JPG, 3000);
    sweep();
    chk("gap_refused_on_backfill_cursor", g_srv.q.head == WS_QUEUE_CAP &&
                                          g_srv.refused_index == WS_QUEUE_CAP + 1u && g_srv.next_index == 1121u);
    fake_put(1121, WS_EXT_JPG, 3000);                   /* new shot while the queue is full */
    ws_scan(&g_srv);
    chk("gap_full_queue_waits", g_srv.q.head == WS_QUEUE_CAP);
    ack_in_order(g_srv.q.head);
    ws_scan(&g_srv);
    chk("gap_new_shot_first", g_srv.q.slot[0].seq == WS_QUEUE_CAP + 1u &&   /* seq 1025 reuses slot 0 */
                              g_srv.q.slot[0].index == 1121u);
    for (k = 0; k < 8u; k++) ws_scan(&g_srv);
    chk("gap_backfill_crosses_gap", queued_stems_between(1025, 1100) == 76u &&
                                    queued_stems_between(1111, 1120) == 10u && g_srv.refused_index == 0u);
    g_range_lo = g_range_hi = 0;

    /* ---- folder-mode ON paths (camera crash review) ---- */
    /* First ON of a camera session: no state.txt, no delivered.bin. */
    reset_all();
    chk("on_no_state", ws_restore(&g_srv, 0, 0, 0, 0, 1, 0) == 0 && g_srv.acked_index == 0u &&
                       g_srv.q.ack == 0u && g_srv.q.head == 0u && g_srv.next_index == 0u);
    /* A partial (torn) record and one of random bytes are refused. */
    chk("on_partial_record", ws_restore(&g_srv, 0, 0, rec, 100, 1, 0) == 0 && g_srv.acked_index == 0u);
    for (k = 0; k < WS_DELIVERED_REC; k++) rec[k] = (uint8_t)(k * 37u + 11u);
    chk("on_garbage_record", ws_restore(&g_srv, 0, 0, rec, WS_DELIVERED_REC, 1, 0) == 0);
    /* Bitmap edges: stem 0 and 9999 inside, 10000 and up ignored. */
    reset_all();
    mark_delivered(0, 0);
    mark_delivered(9999, 9999);
    chk("bitmap_edges", ws_delivered_test(&g_srv, 0) && ws_delivered_test(&g_srv, 9999) &&
                        !ws_delivered_test(&g_srv, 10000) && !ws_delivered_test(&g_srv, 0xFFFFFFFFu) &&
                        !ws_delivered_test(&g_srv, 9998));
    /* disc_max_idx 9999 (card full) is not applied as a cursor of 10000. */
    reset_all();
    (void)ws_restore(&g_srv, 0, 0, 0, 0, 0, 9999);
    chk("disc_max_9999_ignored", g_srv.acked_index == 0u && g_srv.next_index == 0u);
    /* first_index at the top: the sweep covers stem 9999 only and ends. */
    reset_all();
    g_srv.cfg.first_index = 9999;
    g_range_lo = 9999; g_range_hi = 9999; g_range_arw = 1;
    sweep();
    chk("first_index_9999", g_srv.q.head == 1u && g_srv.q.slot[0].index == 9999u &&
                            g_srv.q.slot[0].ext == WS_EXT_ARW && g_srv.discovering == 0u);
    /* 100 RAW+JPG pairs, fresh session: 100 .ARW queued, cursor after them. */
    reset_all();
    g_range_lo = 1; g_range_hi = 100; g_range_arw = 1;
    sweep();
    chk("on_100_pairs_fresh", g_srv.q.head == 100u && g_srv.q.slot[0].ext == WS_EXT_ARW &&
                              g_srv.q.slot[99].ext == WS_EXT_ARW && g_srv.next_index == 101u);
    /* State written by the upstream build (state.txt, no delivered.bin):
     * the old floor applies, nothing is sent twice, the next shot is found. */
    reset_all();
    chk("on_upstream_state", ws_restore(&g_srv, 100, 100, 0, 0, 1, 0) == 0 && g_srv.acked_index == 100u);
    sweep();
    chk("on_upstream_state_nothing_resent", g_srv.q.head == 100u && g_srv.next_index == 101u);
    g_range_hi = 101;
    ws_scan(&g_srv);
    chk("on_upstream_state_new_shot", g_srv.q.head == 101u && g_srv.q.slot[100].index == 101u);
    g_range_lo = g_range_hi = 0;
    g_range_arw = 0;

    /* A capture's quiet window probes nothing and keeps the sweep position. */
    reset_all();
    g_range_lo = 1; g_range_hi = 3;
    ws_note_capture(&g_srv);
    g_fs.now += 100u;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("quiet_window_keeps_sweep_position", g_srv.next_index == 1u && g_srv.q.head == 0u);
    g_fs.now += 400u;
    ws_scan(&g_srv);
    chk("quiet_window_then_all_found", g_srv.q.head == 3u);
    g_range_lo = g_range_hi = 0;
}

/* ---------------------------------------------------------- TIFF fixtures */
/* Synthetic ARW-like files: a TIFF header, IFDs and a fake JPEG, built with
 * explicit stores (no initialised arrays, so nothing pulls in memcpy). */

#define TIFF_BUF 8192u
static uint8_t g_tiff[TIFF_BUF];
static uint8_t g_tiff2[TIFF_BUF];
static int g_tiff_be;

static void t_put16(uint8_t *p, uint32_t v) {
    if (g_tiff_be) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
    else { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
}

static void t_put32(uint8_t *p, uint32_t v) {
    if (g_tiff_be) {
        p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16); p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
    } else {
        p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
    }
}

static void t_begin(uint8_t *t, int be, uint32_t ifd0) {
    ws_memset(t, 0, TIFF_BUF);
    g_tiff_be = be;
    t[0] = t[1] = (uint8_t)(be ? 'M' : 'I');
    t_put16(t + 2, 42);
    t_put32(t + 4, ifd0);
}

/* IFD at `off` with `n` entries; entries are written by t_entry(). */
static void t_ifd(uint8_t *t, uint32_t off, uint32_t n, uint32_t next) {
    t_put16(t + off, n);
    t_put32(t + off + 2u + n * 12u, next);
}

static void t_entry(uint8_t *t, uint32_t off, uint32_t i, uint32_t tag, uint32_t type,
                    uint32_t count, uint32_t value) {
    uint8_t *e = t + off + 2u + i * 12u;
    t_put16(e, tag);
    t_put16(e + 2, type);
    t_put32(e + 4, count);
    if (type == 3u && count == 1u) t_put16(e + 8, value);
    else t_put32(e + 8, value);
}

/* IFD with one JPEG pair (and an ImageWidth entry in front of it). */
static void t_jpeg_ifd(uint8_t *t, uint32_t off, uint32_t jpeg_off, uint32_t jpeg_len, uint32_t next) {
    t_ifd(t, off, 3, next);
    t_entry(t, off, 0, 0x0100, 3, 1, 160);
    t_entry(t, off, 1, 0x0201, 4, 1, jpeg_off);
    t_entry(t, off, 2, 0x0202, 4, 1, jpeg_len);
}

/* A fake JPEG body: SOI, a byte pattern, EOI. */
static void t_jpeg(uint8_t *t, uint32_t off, uint32_t len) {
    uint32_t i;
    for (i = 0; i < len; i++) t[off + i] = (uint8_t)(i * 7u + 1u);
    t[off] = 0xFF; t[off + 1u] = 0xD8;
    t[off + len - 2u] = 0xFF; t[off + len - 1u] = 0xD9;
}

static int pv(const uint8_t *t, uint32_t head_len, uint32_t file_size, ws_preview_loc *loc) {
    loc->offset = loc->length = loc->ifd = 0;
    return ws_preview_find(t, head_len, file_size, loc);
}

static void run_preview_parser_checks(void) {
    ws_preview_loc loc;
    uint32_t i;
    const uint32_t big = 40000000u;          /* a 40 MB ARW */

    /* IFD0 holds the preview, as on the A6400 (E0789) and the A7 V samples. */
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    chk("pv_ifd0_preview", pv(g_tiff, 4096, big, &loc) == WS_PV_OK &&
                           loc.offset == 5000u && loc.length == 3000u && loc.ifd == 8u);
    chk("pv_head_shorter_than_8", pv(g_tiff, 7, big, &loc) == WS_PV_NOT_TIFF);

    /* IFD0 wins over a larger JPEG in IFD1 (the A7 V keeps a near full-size one in IFD2). */
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 200);
    t_jpeg_ifd(g_tiff, 200, 9000, 900000, 0);
    chk("pv_ifd0_wins_over_larger", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.offset == 5000u);

    /* Without an IFD0 pair: the largest valid pair under WS_PREVIEW_MAX. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 1, 200);
    t_entry(g_tiff, 8, 0, 0x0100, 3, 1, 6000);
    t_jpeg_ifd(g_tiff, 200, 9000, 6000, 400);
    t_jpeg_ifd(g_tiff, 400, 20000, 9000, 600);
    t_jpeg_ifd(g_tiff, 600, 40000, WS_PREVIEW_MAX + 1u, 0);
    chk("pv_fallback_largest_under_cap", pv(g_tiff, 4096, big, &loc) == WS_PV_OK &&
                                         loc.offset == 20000u && loc.ifd == 400u);
    t_ifd(g_tiff, 8, 1, 600);
    chk("pv_only_oversized_refused", pv(g_tiff, 4096, big, &loc) == WS_PV_TOO_LARGE);

    /* A SubIFD of IFD0 is searched too. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 1, 0);
    t_entry(g_tiff, 8, 0, 0x014A, 4, 1, 300);
    t_jpeg_ifd(g_tiff, 300, 7000, 4000, 0);
    chk("pv_subifd", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.ifd == 300u);

    /* Big-endian TIFF, and a SHORT-typed pair. */
    t_begin(g_tiff, 1, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    chk("pv_big_endian", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.offset == 5000u);
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 2, 0);
    t_entry(g_tiff, 8, 0, 0x0201, 3, 1, 5000);
    t_entry(g_tiff, 8, 1, 0x0202, 3, 1, 3000);
    chk("pv_short_pair", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.length == 3000u);

    /* No pair, an empty pair, a pair with count 2: no preview. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 1, 0);
    t_entry(g_tiff, 8, 0, 0x0100, 3, 1, 6000);
    chk("pv_no_pair_404", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
    t_jpeg_ifd(g_tiff, 8, 5000, 0, 0);
    chk("pv_zero_length_404", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_entry(g_tiff, 8, 1, 0x0201, 4, 2, 5000);
    chk("pv_count2_ignored", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);

    /* Not a TIFF. */
    t_begin(g_tiff, 0, 8);
    g_tiff[0] = 'X';
    chk("pv_not_tiff_order", pv(g_tiff, 4096, big, &loc) == WS_PV_NOT_TIFF);
    t_begin(g_tiff, 0, 8);
    g_tiff[2] = 43;
    chk("pv_not_tiff_magic", pv(g_tiff, 4096, big, &loc) == WS_PV_NOT_TIFF);

    /* Offsets past the end of the file (a truncated file). */
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    chk("pv_truncated_file", pv(g_tiff, 4096, 6000, &loc) == WS_PV_OUT_OF_RANGE);
    t_jpeg_ifd(g_tiff, 8, 0xFFFFF000u, 0x2000u, 0);
    chk("pv_offset_wraps", pv(g_tiff, 4096, big, &loc) == WS_PV_OUT_OF_RANGE);
    t_jpeg_ifd(g_tiff, 8, 4, 3000, 0);
    chk("pv_offset_in_header", pv(g_tiff, 4096, big, &loc) == WS_PV_OUT_OF_RANGE);
    t_begin(g_tiff, 0, 0x7FFFFFF0u);
    chk("pv_ifd0_past_eof", pv(g_tiff, 4096, big, &loc) == WS_PV_BAD_IFD);
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_ifd(g_tiff, 8, 10, 0);                 /* 10 entries do not fit in 100 bytes */
    chk("pv_ifd_extent_past_eof", pv(g_tiff, 100, 100, &loc) == WS_PV_BAD_IFD);
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 300, 0);
    chk("pv_too_many_entries", pv(g_tiff, 4096, big, &loc) == WS_PV_TOO_MANY);

    /* Pointer loops end the walk. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 0, 8);
    chk("pv_self_loop", pv(g_tiff, 4096, big, &loc) == WS_PV_LOOP);
    t_ifd(g_tiff, 8, 0, 200);
    t_ifd(g_tiff, 200, 0, 8);
    chk("pv_two_ifd_loop", pv(g_tiff, 4096, big, &loc) == WS_PV_LOOP);
    t_jpeg_ifd(g_tiff, 200, 9000, 6000, 8);
    chk("pv_loop_after_valid_pair_served", pv(g_tiff, 4096, big, &loc) == WS_PV_OK && loc.ifd == 200u);

    /* An IFD past the buffer is skipped, not trusted; a long chain is cut at
     * WS_PREVIEW_IFDS visits. */
    t_begin(g_tiff, 0, 8);
    t_ifd(g_tiff, 8, 0, 5000);
    chk("pv_ifd_past_buffer_skipped", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
    t_begin(g_tiff, 0, 8);
    for (i = 0; i < 20u; i++) t_ifd(g_tiff, 8u + i * 8u, 0, 16u + i * 8u);
    t_jpeg_ifd(g_tiff, 8u + 20u * 8u, 5000, 3000, 0);
    chk("pv_chain_bounded", pv(g_tiff, 4096, big, &loc) == WS_PV_NONE);
}

/* /preview over the protocol: valid, inside the header buffer, JPG, broken. */
static void run_preview_http_checks(void) {
    ws_conn k;
#define c g_conn
    reset_all();
    t_begin(g_tiff, 0, 8);                   /* JPEG past the 4 KiB header buffer */
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_jpeg(g_tiff, 5000, 3000);
    t_begin(g_tiff2, 0, 8);                  /* JPEG straddling the buffer end */
    t_jpeg_ifd(g_tiff2, 8, 3000, 3000, 0);
    t_jpeg(g_tiff2, 3000, 3000);
    fake_put_data(70, WS_EXT_ARW, 120000, g_tiff, TIFF_BUF);
    fake_put(71, WS_EXT_JPG, 5000);
    fake_put(72, WS_EXT_ARW, 120000);        /* pattern bytes: not a TIFF */
    fake_put_data(73, WS_EXT_ARW, 120000, g_tiff2, TIFF_BUF);
    sweep();
    chk("preview_setup_queued", g_srv.q.head == 4u);

    conn_init(&c, &g_srv, "GET /preview/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("preview_200", rc == 0 && contains(c.resp, "HTTP/1.1 200 OK") &&
                           contains(c.resp, "Content-Type: image/jpeg"));
        chk("preview_length", resp_content_length(c.resp) == 3000u);
        chk("preview_body_exact", body && ws_memcmp(body, g_tiff + 5000, 3000) == 0 &&
                                  (uint32_t)(c.resp + c.resp_len - body) == 3000u);
        chk("preview_counted", g_srv.previews_served == 1u);
    }
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_counted_in_status", ws_http_serve(&g_srv, &k) == 0 &&
                                     contains(c.resp, "\"previews_served\":1,"));
    conn_init(&c, &g_srv, "GET /preview/4 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    {
        int rc = ws_http_serve(&g_srv, &k);
        const char *body = resp_body(c.resp);
        chk("preview_straddling_buffer", rc == 0 && resp_content_length(c.resp) == 3000u && body &&
                                         ws_memcmp(body, g_tiff2 + 3000, 3000) == 0);
    }
    conn_init(&c, &g_srv, "GET /preview/2 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_jpg_404", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "404") &&
                           contains(c.resp, "not_arw"));
    conn_init(&c, &g_srv, "GET /preview/3 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_not_tiff_422", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "422") &&
                                contains(c.resp, "not_tiff"));
    conn_init(&c, &g_srv, "GET /preview/99 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_unknown_404", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "unknown_seq"));
    conn_init(&c, &g_srv, "POST /preview/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_post_405", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "405"));
    g_tiff[5000] = 0;                        /* the pair points at something else */
    conn_init(&c, &g_srv, "GET /preview/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("preview_no_soi_422", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "preview_not_jpeg"));
    chk("preview_leaves_queue", g_srv.q.ack == 0u && ws_queue_pending(&g_srv) == 4u);
#undef c
}

/* /preview when Fsys reads come back short, fail or end early. */
static uint32_t errors_before;

static int preview_get(uint32_t seq) {
    ws_conn k;
    char req[48] = "GET /preview/0 HTTP/1.1\r\n\r\n";
    req[13] = (char)('0' + seq);
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    errors_before = g_srv.errors;
    return ws_http_serve(&g_srv, &k);
}

static void run_preview_io_checks(void) {
    const char *body;
    reset_all();
    t_begin(g_tiff, 0, 8);
    t_jpeg_ifd(g_tiff, 8, 5000, 3000, 0);
    t_jpeg(g_tiff, 5000, 3000);
    t_begin(g_tiff2, 0, 8);
    t_jpeg_ifd(g_tiff2, 8, 3000, 3000, 0);
    t_jpeg(g_tiff2, 3000, 3000);
    fake_put_data(70, WS_EXT_ARW, 120000, g_tiff, TIFF_BUF);
    fake_put_data(71, WS_EXT_ARW, 120000, g_tiff2, TIFF_BUF);
    sweep();
    g_read_chunk = 7;                        /* every read returns 7 bytes or fewer */
    body = (preview_get(1) == 0) ? resp_body(g_conn.resp) : 0;
    chk("preview_short_reads_exact", body && resp_content_length(g_conn.resp) == 3000u &&
                                     ws_memcmp(body, g_tiff + 5000, 3000) == 0);
    body = (preview_get(2) == 0) ? resp_body(g_conn.resp) : 0;
    chk("preview_short_reads_straddling", body && ws_memcmp(body, g_tiff2 + 3000, 3000) == 0);
    g_read_chunk = 0;
    g_read_fail_at = 100;                    /* while reading the header */
    chk("preview_read_fail_header_503", preview_get(1) == 0 && contains(g_conn.resp, "503") &&
                                        contains(g_conn.resp, "read_failed") && g_srv.errors == errors_before + 1u);
    g_read_fail_at = 4500;                   /* while skipping to the JPEG */
    chk("preview_read_fail_skip_503", preview_get(1) == 0 && contains(g_conn.resp, "read_failed"));
    g_read_chunk = 512;
    g_read_fail_at = 6000;                   /* after the 200 head: only the close can tell */
    chk("preview_read_fail_stream_aborts", preview_get(1) < 0 && contains(g_conn.resp, "HTTP/1.1 200 OK") &&
                                           g_srv.errors == errors_before + 1u);
    g_read_chunk = 0;
    g_read_fail_at = 0;
    g_read_eof_at = 3000;                    /* file shorter than Fsys_Stat said */
    chk("preview_early_eof_out_of_range", preview_get(1) == 0 && contains(g_conn.resp, "preview_out_of_range"));
    g_read_eof_at = 0;
    chk("preview_io_queue_untouched", g_srv.q.ack == 0u && ws_queue_pending(&g_srv) == 2u);
}

/* wifisync.cfg parsing: every kind of line must advance (comments, blank
 * lines and lines without '=' once spun forever inside ws_on()). Returning
 * from each call is itself the termination check. */
static void run_cfg_checks(void) {
    ws_config c;
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_comments_blank_crlf",
        ws_parse_cfg(&c, "# WiFiSync\n\n   \n# folder=999\r\nssid=Cam-5G\r\n\t\n"
                         "folder=100MSDCF\r\nchannel=40\n") == 1 &&
        ws_streq(c.dcim_dir, "A:/DCIM/100MSDCF") && ws_streq(c.ssid, "Cam-5G") && c.channel == 40u);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_line_without_equals", ws_parse_cfg(&c, "novalue\nwidth=40\n") == 0 && c.width == 40u);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_only_comments", ws_parse_cfg(&c, "# a\n# b\n") == 0 && c.dcim_dir[0] == 0);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_blank_lines_only", ws_parse_cfg(&c, "\n\n\r\n\n") == 0);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_empty", ws_parse_cfg(&c, "") == 0 && ws_streq(c.ssid, "A6400-5G-SYNC"));
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_last_line_unterminated", ws_parse_cfg(&c, "# x\nidle_sec=90") == 0 && c.idle_sec == 90u);
    ws_memset(&c, 0, sizeof(c));
    chk("cfg_truncated_mid_key", ws_parse_cfg(&c, "camera_id=a6400abc\nfol") == 0 &&
                                 c.camera_id == 0xa6400abcu);
    /* A published passphrase is flagged, not refused. */
    chk("psk_public_default", ws_psk_is_public("a6400-wifisync") && ws_psk_is_public("change-this-passphrase"));
    chk("psk_own_not_flagged", !ws_psk_is_public("my-own-long-secret") && !ws_psk_is_public(""));
    {
        ws_config c;
        ws_memset(&c, 0, sizeof(c));
        (void)ws_parse_cfg(&c, "psk=short\n");           /* under 8: becomes the default */
        chk("psk_short_becomes_public", ws_psk_is_public(c.psk));
    }

}

/* /status progress fields: a late .ARW leaves its superseded .JPG in the
 * queue (queue_len 2, as seen on the camera for a RAW+JPG shot); queue_ready
 * and bytes_pending count only what the phone still fetches. */
static void run_status_progress_checks(void) {
    ws_conn k;
#define c g_conn
    reset_all();
    fake_put(40, WS_EXT_JPG, 8000);
    ws_scan(&g_srv);
    fake_put(40, WS_EXT_ARW, 300000);
    g_srv.next_index = 40;
    g_srv.scan_end = 41;
    ws_scan(&g_srv);
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("status_raw_jpg_queue_len_2", ws_http_serve(&g_srv, &k) == 0 && contains(c.resp, "\"queue_len\":2"));
    chk("status_queue_ready_1", contains(c.resp, "\"queue_ready\":1,"));
    chk("status_bytes_pending_arw_only", contains(c.resp, "\"bytes_pending\":300000,"));

    /* Past 4 GiB the 64-bit decimal still reads right. */
    g_srv.q.slot[0].ready = 1;
    g_srv.q.slot[0].size = 0xFFFFFFFFu;
    g_srv.q.slot[1].size = 0xFFFFFFFFu;
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("status_bytes_pending_64bit", ws_http_serve(&g_srv, &k) == 0 &&
                                      contains(c.resp, "\"bytes_pending\":8589934590,"));
    g_srv.q.ack = g_srv.q.head;
    conn_init(&c, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&c);
    chk("status_bytes_pending_zero", ws_http_serve(&g_srv, &k) == 0 &&
                                     contains(c.resp, "\"queue_ready\":0,\"bytes_pending\":0,"));
#undef c
}

/* ws_wait_bounded with a fake child: exits after N polls, or never. */
typedef struct fake_child {
    uint32_t polls, exit_after, killed, slept_ms;
    int status;
    uint32_t reaped_elsewhere;      /* 1: once exited, wait4 says ECHILD (im.elf reaped it) */
    uint32_t rc_file, rc_value, rc_after;   /* result file: present (after N reads) and its value */
    uint32_t rc_reads;
} fake_child;

static int fc_poll(void *ctx, int pid, int *status) {
    fake_child *f = (fake_child *)ctx;
    (void)pid;
    f->polls++;
    if (f->killed) { *status = 9; return 1; }           /* reaped after SIGKILL */
    if (f->exit_after && f->polls >= f->exit_after) {
        if (f->reaped_elsewhere) return -10;            /* -ECHILD */
        *status = f->status;
        return 1;
    }
    return 0;
}

static int fc_read_rc(void *ctx, uint32_t *rc) {
    fake_child *f = (fake_child *)ctx;
    f->rc_reads++;
    if (!f->rc_file || f->rc_reads < f->rc_after) return 0;
    *rc = f->rc_value;
    return 1;
}
static void fc_kill(void *ctx, int pid) { (void)pid; ((fake_child *)ctx)->killed = 1; }
static void fc_sleep(void *ctx, uint32_t ms) { ((fake_child *)ctx)->slept_ms += ms; }
/* A clock on which every sleep lasts half as long again as asked. */
static uint32_t fc_slow_now(void *ctx) { return ((fake_child *)ctx)->slept_ms * 3u / 2u; }

/* A clock that moves 10 ms per 1 ms sleep request (HZ=100 rounding). */
typedef struct fake_clock { uint32_t now, sleeps, clear_after; volatile uint32_t flag; } fake_clock;
static uint32_t fk_now(void *ctx) { return ((fake_clock *)ctx)->now; }
static void fk_sleep(void *ctx, uint32_t ms) {
    fake_clock *k = (fake_clock *)ctx;
    (void)ms;
    k->now += 10u;
    k->sleeps++;
    if (k->clear_after && k->sleeps >= k->clear_after) k->flag = 0;
}

static void run_wait_checks(void) {
    fake_child f;
    ws_child_ops ops;
    int err;
    ops.poll_exit = fc_poll;
    ops.kill_group = fc_kill;
    ops.sleep_ms = fc_sleep;
    ops.read_rc = fc_read_rc;
    ops.now_ms = 0;
    ws_memset(&f, 0, sizeof(f));
    ops.ctx = &f;
    f.exit_after = 3;
    f.status = 0;                                        /* exit(0) */
    chk("wait_child_exits_rc0", ws_wait_bounded(&ops, 42, 10000, 20, &err) == 0u && !f.killed &&
                                f.slept_ms == 40u && err == 0);
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 1;
    f.status = 3 << 8;                                   /* exit(3) */
    chk("wait_child_exit_code", ws_wait_bounded(&ops, 42, 10000, 20, 0) == 3u);
    ws_memset(&f, 0, sizeof(f));                         /* a hung ap.sh: never exits */
    chk("wait_hung_child_times_out", ws_wait_bounded(&ops, 42, 1000, 20, 0) == WS_WAIT_TIMED_OUT);
    chk("wait_hung_child_killed_within_cap", f.killed && f.slept_ms <= 1000u + 20u * 10u);
    /* With a clock the cap is time, not a count of sleeps that each overrun. */
    ws_memset(&f, 0, sizeof(f));
    ops.now_ms = fc_slow_now;
    chk("wait_cap_by_clock_not_sleeps", ws_wait_bounded(&ops, 42, 1000, 20, 0) == WS_WAIT_TIMED_OUT &&
                                        fc_slow_now(&f) <= 1000u + 30u * 11u);
    ops.now_ms = 0;
    /* im.elf reaped our child (ECHILD): the result file gives the code. */
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 2; f.reaped_elsewhere = 1; f.rc_file = 1; f.rc_value = 0;
    chk("wait_echild_reads_rc_file", ws_wait_bounded(&ops, 42, 30000, 20, &err) == 0u && err == -10 &&
                                     !f.killed);
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 1; f.reaped_elsewhere = 1; f.rc_file = 1; f.rc_value = 4; f.rc_after = 3;
    chk("wait_echild_rc_file_late", ws_wait_bounded(&ops, 42, 30000, 20, 0) == 4u && f.rc_reads == 3u);
    /* Gone and no result file: unknown at the cap, no kill (nothing to kill). */
    ws_memset(&f, 0, sizeof(f));
    f.exit_after = 1; f.reaped_elsewhere = 1;
    chk("wait_echild_no_rc_file_unknown", ws_wait_bounded(&ops, 42, 1000, 20, &err) == WS_WAIT_LOST &&
                                          err == -10 && !f.killed && f.slept_ms <= 1000u);

    /* OFF waits for the worker by the clock: 4 s, not 4000 sleeps of 10 ms. */
    {
        fake_clock k;
        ws_clock_ops clk;
        ws_memset((void *)&k, 0, sizeof(k));
        clk.ctx = &k; clk.now_ms = fk_now; clk.sleep_ms = fk_sleep;
        k.flag = 1;
        chk("off_wait_bounded_by_clock", ws_wait_flag_clear(&k.flag, 4000u, 1u, &clk) == -1 &&
                                         k.now == 4000u && k.sleeps == 400u);
        ws_memset((void *)&k, 0, sizeof(k));
        k.flag = 1; k.clear_after = 3;
        chk("off_wait_returns_when_worker_stops", ws_wait_flag_clear(&k.flag, 4000u, 1u, &clk) == 0 &&
                                                  k.sleeps == 3u);
    }
    /* The worker sleeps on every poll result that did not wait. */
    chk("poll_step_accept", ws_poll_step(1, 0x0001u) == WS_POLL_ACCEPT);
    chk("poll_step_timeout_idle", ws_poll_step(0, 0) == WS_POLL_IDLE && ws_poll_step(-4, 0) == WS_POLL_IDLE);
    chk("poll_step_err_hup_nval_backoff", ws_poll_step(1, 0x0008u) == WS_POLL_BACKOFF &&
                                          ws_poll_step(1, 0x0010u) == WS_POLL_BACKOFF &&
                                          ws_poll_step(1, 0x0020u) == WS_POLL_BACKOFF &&
                                          ws_poll_step(-9, 0) == WS_POLL_BACKOFF);
    /* A refused ON never runs `down` when Sony's own Wi-Fi holds the chip. */
    chk("on_refused_sony_busy_no_down", !ws_on_refused_needs_down(WS_AP_SONY_BUSY));
    chk("on_refused_own_failure_downs", ws_on_refused_needs_down(1u) && ws_on_refused_needs_down(4u) &&
                                        ws_on_refused_needs_down(WS_WAIT_TIMED_OUT));
    /* ON while the worker of the previous ON is still alive must not start:
     * ws_init() would zero the ws_server that thread is using. */
    chk("on_gate_start_when_idle", ws_on_gate(0, 0) == WS_ON_START);
    chk("on_gate_already_on", ws_on_gate(1, 1) == WS_ON_ALREADY && ws_on_gate(1, 0) == WS_ON_ALREADY);
    chk("on_gate_refuses_live_worker", ws_on_gate(0, 1) == WS_ON_WORKER_ALIVE);
    /* The worker names itself "wifisync"; a tid reused by an im.elf thread is not it. */
    chk("comm_is_worker", ws_comm_is("wifisync\n", 9u, "wifisync") && !ws_comm_is("im.elf\n", 7u, "wifisync") &&
                          !ws_comm_is("wifisync2\n", 10u, "wifisync"));
}

/* Mod Loader v2 zeroes the mod's state at every ON, also under a worker that
 * outlived OFF: on a zeroed server the core fails or stops, never jumps to
 * address 0 (a crash here kills the suite). */
static void run_zeroed_state_checks(void) {
    ws_conn k;
    reset_all();
    fake_put(1, WS_EXT_ARW, 900000);
    ws_scan(&g_srv); g_fs.now += 400u; ws_scan(&g_srv);
    g_zero_at_read = g_reads + 2u;                      /* in the middle of the stream */
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("zeroed_mid_stream_ends_the_call", ws_http_serve(&g_srv, &k) == -1 && g_srv.live == 0u);
    g_zero_at_read = 0;
    conn_init(&g_conn, &g_srv, "GET /events?since=0 HTTP/1.1\r\n\r\n");
    g_conn.wait_limit = 1000;
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("zeroed_events_end_at_once", g_conn.wait_slices <= 1u);
    chk("zeroed_scan_does_nothing", ws_scan(&g_srv) == 0 && ws_crc_step(&g_srv) == 0);
}

/* A client that sends its request one byte a second must not hold the
 * single worker for 2,047 receive timeouts: the head has WS_REQ_DEADLINE_MS
 * in all, and OFF ends the wait at once. */
static uint32_t g_trickle_recvs;
static int trickle_recv(void *ctx, void *buf, uint32_t len) {
    (void)ctx; (void)len;
    g_trickle_recvs++;
    g_fs.now += 1000u;
    *(char *)buf = 'G';
    return 1;
}
static int stop_now(void *ctx) { (void)ctx; return 1; }
static void run_request_deadline_checks(void) {
    ws_conn k;
    reset_all();
    ws_memset(&k, 0, sizeof(k));
    k.ctx = &g_conn;
    k.recv = trickle_recv;
    k.send = fc_send;
    g_trickle_recvs = 0;
    chk("request_head_deadline", ws_http_serve(&g_srv, &k) == -1 &&
                                 g_trickle_recvs == WS_REQ_DEADLINE_MS / 1000u);
    g_trickle_recvs = 0;
    g_srv.plat.should_stop = stop_now;      /* OFF */
    chk("request_head_stops_at_off", ws_http_serve(&g_srv, &k) == -1 && g_trickle_recvs == 0u);
    g_srv.plat.should_stop = 0;
}

/* /status with every field at its widest: every counter at 4294967295, the
 * longest fw string and action, a full ring. It must be served, with
 * WS_STATUS_MARGIN bytes to spare for new fields. */
static void run_status_widest_checks(void) {
    ws_conn k;
    uint32_t i, body;
    reset_all();
    g_srv.q.ack = 0xFFFFFFFFu - WS_QUEUE_CAP;
    g_srv.q.head = 0xFFFFFFFFu;
    g_srv.cfg.camera_id = 0xFFFFFFFFu;
    g_srv.power = 0xFFFFFFFFu;
    g_srv.cfg.channel = g_srv.cfg.width = g_srv.discovering = 0xFFu;
    g_srv.capture_count = g_srv.next_index = g_srv.errors = g_srv.files_served = 0xFFFFFFFFu;
    g_srv.start_ms = g_fs.now + 1u;                     /* uptime 4294967295 */
    g_srv.ap_up = g_srv.ap_rc = g_srv.standby_deep = g_srv.ap_health = 0xFFFFFFFFu;
    g_srv.last_ap_ms = g_srv.worker_beat_ms = 0xFFFFFFFFu;
    g_srv.last_ap_action = "standby";
    for (i = 0; i + 1u < sizeof(g_srv.fw); i++) g_srv.fw[i] = 'F';
    g_srv.fw[i] = 0;
    /* folder mode: the watched folder at its longest, the sweep bounds */
    for (i = 0; i + 1u < sizeof(g_srv.cfg.dcim_dir); i++) g_srv.cfg.dcim_dir[i] = 'D';
    g_srv.cfg.dcim_dir[i] = 0;
    g_srv.cfg.first_index = g_srv.scan_end = g_srv.present_hi = 0xFFFFFFFFu;
    /* progress fields: every ring record ready at 4 GiB - 1 (queue_ready 1024,
     * bytes_pending 13 digits). head stays below 4294967295: the ring
     * loops run up to head, and seq would wrap past it. */
    g_srv.q.head = 0xFFFFFFFEu;
    g_srv.q.ack = g_srv.q.head - WS_QUEUE_CAP;
    for (i = 1; i <= WS_QUEUE_CAP; i++) {
        ws_entry *e = &g_srv.q.slot[(g_srv.q.ack + i - 1u) % WS_QUEUE_CAP];
        e->seq = g_srv.q.ack + i;
        e->ready = 1;
        e->size = 0xFFFFFFFFu;
    }
    g_srv.previews_served = 0xFFFFFFFFu;            /* /preview */
    /* per-file acks: 24 records acked above the watermark (acked_ahead 2
     * digits; queue_ready stays at 4 digits with the 1000 still pending) */
    for (i = 1; i <= 24u; i++) g_srv.q.slot[(g_srv.q.ack + i - 1u) % WS_QUEUE_CAP].done = 1;
    /* transfer timing counters */
    g_srv.xfer_bytes = (uint64_t)0xFFFFFFFFu << 10;  /* xfer_kib 4294967295 */
    g_srv.xfer_read_ms = g_srv.xfer_crc_ms = g_srv.xfer_send_ms = g_srv.xfer_reads = 0xFFFFFFFFu;
    g_srv.xfer_read_max_ms = g_srv.xfer_skip_ms = g_srv.xfer_precrc_ms = g_srv.tcp_sndbuf = 0xFFFFFFFFu;
    /* worker scheduling and client_gone */
    g_srv.worker_policy = g_srv.worker_policy_was = g_srv.worker_prio_was = g_srv.client_gone = 0xFFFFFFFFu;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    body = (ws_http_serve(&g_srv, &k) == 0) ? resp_content_length(g_conn.resp) : 0xFFFFFFFFu;
    chk("status_widest_served", body != 0xFFFFFFFFu && contains(g_conn.resp, "\"worker_beat_ms\":4294967295"));
    chk("status_widest_has_margin", body != 0xFFFFFFFFu && body + WS_STATUS_MARGIN <= WS_STATUS_MAX);
}

/* GET /log and GET / were removed: the app uses neither. */
static void run_log_checks(void) {
    ws_conn k;
    reset_all();
    conn_init(&g_conn, &g_srv, "GET /log HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("log_route_gone", ws_http_serve(&g_srv, &k) == 0 && !contains(g_conn.resp, "HTTP/1.1 200"));
    conn_init(&g_conn, &g_srv, "GET / HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("root_route_gone", ws_http_serve(&g_srv, &k) == 0 && !contains(g_conn.resp, "HTTP/1.1 200"));
}


/* A client that leaves mid-transfer: every long file loop (stream, Range
 * skip, CRC pass) stops within one read, sends nothing more and keeps the
 * queue as it was. 200,000 bytes with a 4 KiB buffer = 49 reads. */
static void serve_with_gone(const char *req, uint32_t gone_after) {
    ws_conn k;
    conn_init(&g_conn, &g_srv, req);
    g_conn.gone_at_read = g_fs.reads + gone_after;
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

static void run_client_gone_checks(void) {
    uint32_t r0, gone0, sent0;
    reset_all();
    fake_put(1, WS_EXT_ARW, 200000);
    ws_scan(&g_srv);
    r0 = g_fs.reads;
    serve_with_gone("GET /file/1 HTTP/1.1\r\n\r\n", 10);
    chk("gone_mid_stream_stops", g_fs.reads - r0 == 10u && g_srv.client_gone == 1u &&
                                 g_srv.files_served == 0u && g_srv.q.slot[0].crc_state != WS_CRC_KNOWN);
    /* Range with the CRC unknown: the stop lands in whichever long loop runs
     * (the whole-file CRC pass first on builds that still have it). */
    r0 = g_fs.reads;
    gone0 = g_srv.client_gone;
    serve_with_gone("GET /file/1 HTTP/1.1\r\nRange: bytes=150000-\r\n\r\n", 5);
    chk("gone_range_crc_unknown_stops", g_fs.reads - r0 == 5u && g_srv.client_gone == gone0 + 1u &&
                                        !contains(g_conn.resp, "503"));
    /* CRC known: the skip itself stops. */
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("gone_setup_crc_known", g_srv.q.slot[0].crc_state == WS_CRC_KNOWN);
    r0 = g_fs.reads;
    gone0 = g_srv.client_gone;
    sent0 = g_srv.bytes_sent;
    serve_with_gone("GET /file/1 HTTP/1.1\r\nRange: bytes=150000-\r\n\r\n", 5);
    chk("gone_mid_skip_stops", g_fs.reads - r0 == 5u && g_srv.client_gone == gone0 + 1u &&
                               g_srv.bytes_sent == sent0);
    /* OFF while streaming: should_stop ends the loop the same way. */
    r0 = g_fs.reads;
    g_stop_at_read = r0 + 7u;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("stop_mid_stream_stops", g_fs.reads - r0 == 7u);
    g_stop_at_read = 0;
    /* A client that stays gets the whole file. */
    r0 = g_fs.reads;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("stay_whole_file", g_fs.reads - r0 >= 49u && resp_content_length(g_conn.resp) == 200000u);
    /* /status reports the worker's scheduling class and the stops. */
    g_srv.worker_policy_was = 1u;
    g_srv.worker_prio_was = 50u;
    g_srv.worker_policy = 0u;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    { ws_conn k = conn_ops(&g_conn); (void)ws_http_serve(&g_srv, &k); }
    chk("status_worker_sched", contains(g_conn.resp, "\"worker_policy\":0,") &&
                               contains(g_conn.resp, "\"worker_policy_was\":1,") &&
                               contains(g_conn.resp, "\"worker_prio_was\":50,") &&
                               contains(g_conn.resp, "\"client_gone\":4"));
}


/* Was "msg value" among the last CAP_LINES log lines? */
static int logged(const char *msg, uint32_t value) {
    uint32_t k;
    for (k = 0; k < CAP_LINES && k < g_cap_n; k++)
        if (ws_streq(g_cap[k].msg, msg) && g_cap[k].value == value) return 1;
    return 0;
}

static void run_req_log_checks(void) {
    ws_conn k;
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_status", logged("req status 0", 0) && logged("req_end 0", 0));
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=1234-\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_file_range", logged("req file 1", 1234u) && logged("req_end 0", 0));
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "POST /ack/4294967295 HTTP/1.1\r\nContent-Length: 0\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_widest_fits", logged("req ack 4294967295", 0));
    g_cap_n = 0;
    conn_init(&g_conn, &g_srv, "nonsense\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("req_log_end_always", logged("req_end 0", 0));
}

/* Folder listing: fake DCIM with named folders holding DSC0<lo..hi>.JPG. */
typedef struct fake_dcim {
    const char *folder;              /* "A:/DCIM/102MSDCF" holds photos lo..hi */
    uint32_t lo, hi, gap_lo, gap_hi; /* stems gap_lo..gap_hi are absent */
    int configured_missing;          /* the configured folder cannot be listed */
} fake_dcim;
static fake_dcim g_dcim;

static int fd_list(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg) {
    uint32_t i;
    char name[WS_NAME_MAX];
    (void)ctx;
    if (!g_dcim.folder) return -1;                       /* no DCIM at all */
    if (!ws_streq(dir, g_dcim.folder)) return g_dcim.configured_missing ? -1 : 0;   /* empty */
    for (i = g_dcim.lo; i <= g_dcim.hi; i++) {
        if (g_dcim.gap_hi && i >= g_dcim.gap_lo && i <= g_dcim.gap_hi) continue;
        if (ws_build_name(i, WS_EXT_JPG, name) == 0) each(arg, name);
    }
    each(arg, "NOTADCF.TXT");
    return 0;
}

static int fd_newest(void *ctx, char *out, uint32_t cap) {
    uint32_t i = 0;
    (void)ctx;
    if (!g_dcim.folder) return -1;
    while (g_dcim.folder[i] && i + 1u < cap) { out[i] = g_dcim.folder[i]; i++; }
    out[i] = 0;
    return 0;
}

static void run_folder_plan_checks(void) {
    ws_dir_ops ops;
    uint32_t files, k, stats0;
    ops.ctx = 0; ops.list = fd_list; ops.newest_folder = fd_newest;

    /* cfg folder=100MSDCF, the camera writes 102MSDCF/DSC00001..00613. */
    reset_all();
    g_srv.cfg.scan_budget = 32;              /* the camera's folder-mode values */
    g_srv.cfg.probe_forward = 8;
    g_srv.cfg.discover_miss_limit = 512;
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/102MSDCF"; g_dcim.lo = 1; g_dcim.hi = 613;
    g_range_lo = 1; g_range_hi = 613;
    chk("plan_wrong_folder_falls_back", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_FALLBACK &&
                                        ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/102MSDCF") && files == 613u &&
                                        g_srv.cfg.first_index == 1u && g_srv.present_hi == 613u);
    stats0 = g_fs.stats;
    sweep();
    chk("plan_fallback_sweep_queues_folder", g_srv.q.head == 613u && g_srv.discovering == 0u &&
                                             g_srv.next_index == 614u);
    /* 2 stats per listed photo, plus the 8-stem watch window each tick:
     * 24 photos a tick, 26 ticks, 1,226 + 416 stats. */
    chk("plan_sweep_fsys_bounded", g_fs.stats - stats0 <= 2u * 613u + 2u * 8u * 26u);

    /* The configured folder is missing: same fallback. */
    reset_all();
    g_dcim.configured_missing = 1;
    chk("plan_missing_folder_falls_back", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_FALLBACK &&
                                          ws_streq(g_srv.cfg.dcim_dir, "A:/DCIM/102MSDCF"));
    /* No DCIM at all: nothing listed, the caller caps the blind sweep. */
    reset_all();
    g_dcim.folder = 0;
    chk("plan_no_dcim_no_listing", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_NO_LISTING && files == 0u);
    g_dcim.configured_missing = 0;

    /* Photos numbered 5000-5100 in the configured folder: the sweep starts
     * there, and a capture during the sweep is queued before it ends. */
    reset_all();
    g_srv.cfg.scan_budget = 32;
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/100MSDCF"; g_dcim.lo = 5000; g_dcim.hi = 5100;
    g_range_lo = 5000; g_range_hi = 5100;
    chk("plan_high_numbers_range", ws_folder_plan(&g_srv, &ops, &files) == WS_PLAN_FOLDER &&
                                   g_srv.cfg.first_index == 5000u && g_srv.watch_index == 5101u);
    stats0 = g_fs.stats;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("plan_first_tick_queues_at_5000", g_srv.q.head > 0u && g_srv.q.slot[0].index == 5000u &&
                                          g_srv.discovering == 1u && g_fs.stats - stats0 <= 2u * 32u);
    g_range_hi = 5101;                      /* a capture while the sweep runs */
    ws_scan(&g_srv);
    {
        uint32_t seq, found = 0;
        for (seq = 1; seq <= g_srv.q.head; seq++)
            if (g_srv.q.slot[seq - 1u].index == 5101u) found = 1;
        chk("plan_capture_queued_during_sweep", found && g_srv.discovering == 1u);
    }
    for (k = 0; k < 10u && g_srv.discovering; k++) ws_scan(&g_srv);
    chk("plan_high_numbers_all_queued", g_srv.q.head == 102u && g_srv.next_index == 5102u);

    /* A gap of 889 deleted shots costs no Fsys call. */
    reset_all();
    ws_memset(&g_dcim, 0, sizeof(g_dcim));
    g_dcim.folder = "A:/DCIM/100MSDCF"; g_dcim.lo = 1; g_dcim.hi = 910; g_dcim.gap_lo = 11; g_dcim.gap_hi = 899;
    g_range_lo = 1; g_range_hi = 10;
    (void)ws_folder_plan(&g_srv, &ops, &files);
    for (k = 900; k <= 910u; k++) fake_put(k, WS_EXT_JPG, 3000);
    stats0 = g_fs.stats;
    sweep();
    chk("plan_gap_skipped_without_fsys", files == 21u && g_srv.q.head == 21u &&
                                         g_fs.stats - stats0 <= 2u * 21u + 2u * 8u * 4u);
    g_range_lo = g_range_hi = 0;
}


/* More than the queue holds, then a new capture: the backfill walk lags
 * behind the acks (it does when more than about 2,048 photos are pending),
 * and an in-order ack of the new capture raises acked_index above the
 * refused stems. They must still be queued. */
static void run_ring_skip_checks(void) {
    uint32_t seq, k;
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    sweep();
    fake_put(1101, WS_EXT_JPG, 3000);              /* new shot while the queue is full */
    ws_queue_ack(&g_srv, 1);
    ws_scan(&g_srv);
    chk("ring_skip_new_shot_in_freed_slot", g_srv.q.head == WS_QUEUE_CAP + 1u && g_srv.q.slot[0].index == 1101u &&
                                            g_srv.refused_index == WS_QUEUE_CAP + 1u);
    for (seq = 2; seq <= WS_QUEUE_CAP + 1u; seq++) ws_queue_ack(&g_srv, seq);   /* no scan meanwhile */
    chk("ring_skip_floor_above_refused", g_srv.acked_index == 1101u && g_srv.refused_index == WS_QUEUE_CAP + 1u);
    for (k = 0; k < 4u; k++) ws_scan(&g_srv);
    chk("ring_skip_refused_still_queued", queued_stems_between(1025, 1100) == 76u && g_srv.refused_index == 0u);
    chk("ring_skip_delivered_not_requeued", queued_stems_between(1, 1024) == 0u && queued_stems_between(1101, 1101) == 0u);
    g_range_lo = g_range_hi = 0;
}


/* ---- Range: resume in one pass, RFC 7233 edges ------------------------ */

static void range_get(const char *req) {
    ws_conn k;
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

static void ack_with_crc(uint32_t seq, uint32_t size, uint32_t crc) {
    static const char hx[] = "0123456789abcdef";
    char req[160], body[48];
    ws_buf_lite b, j;
    ws_conn k;
    int i;
    blite_init(&j, body, sizeof(body));
    blite_puts(&j, "{\"size\":");
    blite_putu(&j, size);
    blite_puts(&j, ",\"crc32\":\"");
    for (i = 28; i >= 0; i -= 4) { char h[2]; h[0] = hx[(crc >> i) & 0xFu]; h[1] = 0; blite_puts(&j, h); }
    blite_puts(&j, "\"}");
    blite_init(&b, req, sizeof(req));
    blite_puts(&b, "POST /ack/");
    blite_putu(&b, seq);
    blite_puts(&b, " HTTP/1.1\r\nContent-Length: ");
    blite_putu(&b, j.len);
    blite_puts(&b, "\r\n\r\n");
    blite_puts(&b, body);
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

/* CRC-32 of the fake file DSC0<index> of `size` bytes, in 4 KiB pieces. */
static uint32_t pattern_crc(uint32_t index, uint32_t size) {
    uint8_t buf[4096];
    uint32_t pos = 0, crc = 0xFFFFFFFFu;
    while (pos < size) {
        uint32_t n = (size - pos > sizeof(buf)) ? (uint32_t)sizeof(buf) : size - pos, i;
        for (i = 0; i < n; i++) buf[i] = pattern_byte(index, pos + i);
        crc = ws_crc32_update(&g_srv, crc, buf, n);
        pos += n;
    }
    return crc ^ 0xFFFFFFFFu;
}

static void run_range_checks(void) {
    uint32_t reads0, want;
    const char *body;

    /* A resume (bytes=N-) of a 40,000-byte file whose CRC is not known yet:
     * one pass, 5 reads to skip 20,000 bytes and 5 to send them with a 4 KiB
     * buffer (before: 10 more for a whole-file CRC pass first), X-CRC32
     * pending, the CRC known at the end. Small files keep the Unicorn run
     * inside its instruction budget. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    want = pattern_crc(1, 40000);
    reads0 = g_fs.reads;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=20000-\r\n\r\n");
    body = resp_body(g_conn.resp);
    chk("resume_one_pass", contains(g_conn.resp, "206 Partial Content") && g_fs.reads - reads0 == 10u &&
                           resp_content_length(g_conn.resp) == 20000u &&
                           body && (uint8_t)body[0] == pattern_byte(1, 20000u) &&
                           (uint8_t)body[19999] == pattern_byte(1, 39999u));
    chk("resume_crc_pending_header", contains(g_conn.resp, "X-CRC32: pending"));
    chk("resume_crc_known_after", g_srv.q.slot[0].crc_state == WS_CRC_KNOWN && g_srv.q.slot[0].crc32 == want);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=20000-\r\n\r\n");
    chk("resume_again_hex_header", contains(g_conn.resp, "X-CRC32: ") && !contains(g_conn.resp, "pending"));
    ack_with_crc(1, 40000, want ^ 1u);
    chk("resume_ack_wrong_crc_409", contains(g_conn.resp, "409") && g_srv.q.ack == 0u);
    ack_with_crc(1, 40000, want);
    chk("resume_ack_right_crc", contains(g_conn.resp, "\"acked\":true") && g_srv.q.ack == 1u);

    /* bytes=0- reads the file once too (before: twice). */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    reads0 = g_fs.reads;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=0-\r\n\r\n");
    chk("range_from_zero_one_pass", contains(g_conn.resp, "Content-Range: bytes 0-39999/40000") &&
                                    g_fs.reads - reads0 == 10u && g_srv.q.slot[0].crc_state == WS_CRC_KNOWN);

    /* A bounded range does not reach the end: the CRC stays pending (no
     * whole-file read for 10 bytes); an ack with a CRC computes it then. */
    reset_all();
    fake_put(2, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    want = pattern_crc(2, 40000);
    reads0 = g_fs.reads;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=10-19\r\n\r\n");
    body = resp_body(g_conn.resp);
    chk("bounded_no_whole_read", contains(g_conn.resp, "Content-Range: bytes 10-19/40000") &&
                                 resp_content_length(g_conn.resp) == 10u && g_fs.reads - reads0 == 2u &&
                                 body && (uint8_t)body[0] == pattern_byte(2, 10u) &&
                                 contains(g_conn.resp, "X-CRC32: pending") &&
                                 g_srv.q.slot[0].crc_state == WS_CRC_PENDING);
    ack_with_crc(1, 40000, want ^ 0x80000000u);
    chk("bounded_ack_computes_crc", contains(g_conn.resp, "409") && g_srv.q.slot[0].crc_state == WS_CRC_KNOWN &&
                                    g_srv.q.slot[0].crc32 == want);
    ack_with_crc(1, 40000, want);
    chk("bounded_ack_right_crc", contains(g_conn.resp, "\"acked\":true"));

    /* RFC 7233 edges: never a wrapped length. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=100-50\r\n\r\n");
    chk("range_end_below_start_ignored", contains(g_conn.resp, "HTTP/1.1 200 OK") &&
                                         resp_content_length(g_conn.resp) == 40000u &&
                                         !contains(g_conn.resp, "Content-Range"));
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=10-4294967295\r\n\r\n");
    chk("range_end_max_is_rest", contains(g_conn.resp, "Content-Range: bytes 10-39999/40000") &&
                                 resp_content_length(g_conn.resp) == 39990u);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=0-4294967294\r\n\r\n");
    chk("range_end_past_size_is_rest", contains(g_conn.resp, "Content-Range: bytes 0-39999/40000") &&
                                       resp_content_length(g_conn.resp) == 40000u);
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=39999-39999\r\n\r\n");
    body = resp_body(g_conn.resp);
    chk("range_last_byte", contains(g_conn.resp, "Content-Range: bytes 39999-39999/40000") &&
                           resp_content_length(g_conn.resp) == 1u && body &&
                           (uint8_t)body[0] == pattern_byte(1, 39999u));
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=4294967295-\r\n\r\n");
    chk("range_start_max_416", contains(g_conn.resp, "416") && contains(g_conn.resp, "bytes */40000"));
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=40000-40005\r\n\r\n");
    chk("range_start_at_size_416", contains(g_conn.resp, "416"));
}


/* Worker pacing: every long read, CRC, skip or sweep loop pauses at least
 * every WS_YIELD_MS (50 ms) of work. Each fake read costs 30 ms here: 10
 * reads of 4 KiB for a 40,000-byte file, so a pause after every 2nd read. */
static void run_pace_checks(void) {
    uint32_t y0;
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    fake_put(2, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    g_fs.pace_read_ms = 30;
    y0 = g_fs.yields;
    range_get("GET /file/1 HTTP/1.1\r\n\r\n");
    chk("pace_stream", contains(g_conn.resp, "200 OK") && g_fs.yields - y0 == 5u);
    g_srv.q.slot[0].crc_state = WS_CRC_PENDING;
    y0 = g_fs.yields;
    range_get("GET /file/1 HTTP/1.1\r\nRange: bytes=20000-\r\n\r\n");
    chk("pace_skip_and_stream", contains(g_conn.resp, "206") && g_fs.yields - y0 == 5u);
    range_get("GET /file/2 HTTP/1.1\r\nRange: bytes=0-9\r\n\r\n");
    y0 = g_fs.yields;
    ack_with_crc(2, 40000, 0x12345678u);
    chk("pace_ack_crc", contains(g_conn.resp, "409") && g_fs.yields - y0 == 5u);
    g_fs.pace_read_ms = 0;
    /* A sweep: 2 stats per stem at 1 ms each, 128 stems per call: about
     * 256 ms, so about 5 pauses. */
    reset_all();
    g_range_lo = 1; g_range_hi = 400;
    g_fs.pace_stat_ms = 1;
    y0 = g_fs.yields;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("pace_sweep", g_srv.q.head > 0u && g_fs.yields - y0 >= 4u && g_fs.yields - y0 <= 6u);
    g_fs.pace_stat_ms = 0;
    g_range_lo = g_range_hi = 0;
    /* No clock movement, nothing long: no pause. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 40000);
    ws_scan(&g_srv);
    y0 = g_fs.yields;
    range_get("GET /file/1 HTTP/1.1\r\n\r\n");
    chk("pace_short_no_pause", g_fs.yields == y0);
}


/* ---- per-file acknowledgements ---------------------------------------- */

static void http(const char *req) {
    ws_conn k;
    conn_init(&g_conn, &g_srv, req);
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
}

/* The cumulative ack (upstream main before per-file acks), kept as the
 * reference an in-order client must still see. */
typedef struct old_ack_model { uint32_t ack, acked_index; } old_ack_model;

static void old_ack(old_ack_model *m, uint32_t seq) {
    const ws_queue *q = &g_srv.q;
    uint32_t slot;
    if (seq > q->head || seq <= m->ack) return;
    m->ack = seq;
    slot = (seq - 1u) % WS_QUEUE_CAP;
    if (q->slot[slot].seq == seq && q->slot[slot].index > m->acked_index) m->acked_index = q->slot[slot].index;
    while (m->ack < q->head) {
        slot = m->ack % WS_QUEUE_CAP;
        if (q->slot[slot].seq == m->ack + 1u && q->slot[slot].ready) break;
        m->ack++;
    }
}

/* First seq the manifest lists after the watermark (0 = none). */
static uint32_t first_listed(void) {
    uint32_t seq;
    for (seq = g_srv.q.ack + 1u; seq <= g_srv.q.head; seq++) {
        const ws_entry *e = &g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP];
        if (e->seq == seq && e->ready && !e->done) return seq;
    }
    return 0;
}

static void run_per_file_ack_checks(void) {
    uint8_t rec[WS_DELIVERED_REC];
    uint32_t n, k, acks0;

    /* Ten photos; the phone fetches the newest first. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    sweep();
    post_ack(8, 2000);
    chk("pf_newer_first_keeps_watermark", contains(g_conn.resp, "\"ack\":0,") && g_srv.q.ack == 0u &&
                                          ws_queue_acked_ahead(&g_srv) == 1u && ws_delivered_test(&g_srv, 8) &&
                                          !ws_delivered_test(&g_srv, 7));
    http("GET /manifest?since=0 HTTP/1.1\r\n\r\n");
    chk("pf_acked_ahead_not_listed", contains(g_conn.resp, "DSC00007.JPG") && contains(g_conn.resp, "DSC00009.JPG") &&
                                     !contains(g_conn.resp, "DSC00008.JPG"));
    http("GET /file/8 HTTP/1.1\r\n\r\n");
    chk("pf_acked_ahead_file_404", contains(g_conn.resp, "404"));
    http("GET /file/3 HTTP/1.1\r\n\r\n");
    chk("pf_older_still_served", contains(g_conn.resp, "HTTP/1.1 200 OK") && resp_content_length(g_conn.resp) == 2000u);
    acks0 = g_srv.acks;
    post_ack(8, 2000);
    chk("pf_repeat_is_duplicate", contains(g_conn.resp, "\"duplicate\":true") && g_srv.acks == acks0 &&
                                  g_srv.q.ack == 0u);
    http("GET /status HTTP/1.1\r\n\r\n");
    chk("pf_status_ack_mode", contains(g_conn.resp, "\"ack_mode\":\"per_file\""));
    chk("pf_status_acked_ahead", contains(g_conn.resp, "\"acked_ahead\":1,") &&
                                 contains(g_conn.resp, "\"queue_len\":10,") &&
                                 contains(g_conn.resp, "\"ring_free\":1014"));
    chk("pf_status_progress_skips_acked_ahead", contains(g_conn.resp, "\"queue_ready\":9,") &&
                                                contains(g_conn.resp, "\"bytes_pending\":18000,"));

    /* A hole at the bottom holds the watermark; filling it passes the whole
     * run of acked records at once. */
    for (k = 7; k >= 2u; k--) ws_queue_ack(&g_srv, k);
    chk("pf_hole_holds_watermark", g_srv.q.ack == 0u && ws_queue_acked_ahead(&g_srv) == 7u &&
                                   g_srv.acked_index == 0u && g_srv.acked_hi == 8u && ws_saved_floor(&g_srv) == 8u &&
                                   ws_saved_ack(&g_srv) == 8u);
    post_ack(1, 2000);
    chk("pf_fill_jumps_watermark", contains(g_conn.resp, "\"ack\":8,") && g_srv.q.ack == 8u &&
                                   ws_queue_acked_ahead(&g_srv) == 0u && g_srv.acked_index == 8u);
    ws_queue_ack(&g_srv, 10);
    chk("pf_second_hole", g_srv.q.ack == 8u && ws_queue_acked_ahead(&g_srv) == 1u);
    ws_queue_ack(&g_srv, 9);
    chk("pf_second_fill", g_srv.q.ack == 10u && ws_queue_pending(&g_srv) == 0u && g_srv.acked_index == 10u);
    acks0 = g_srv.acks;
    ws_queue_ack(&g_srv, 0);
    ws_queue_ack(&g_srv, 11);
    ws_queue_ack(&g_srv, 9);
    chk("pf_ack_out_of_range_ignored", g_srv.acks == acks0 && g_srv.q.ack == 10u);

    /* Superseded record below an out-of-order ack: the .JPG of stem 40
     * (seq 1) is superseded by its .ARW (seq 3); seq 3 acked, then seq 2. */
    reset_all();
    ws_queue_push(&g_srv, 40, WS_EXT_JPG, "DSC00040.JPG", 8000, 1);
    ws_queue_push(&g_srv, 41, WS_EXT_JPG, "DSC00041.JPG", 8000, 1);
    ws_queue_push(&g_srv, 40, WS_EXT_ARW, "DSC00040.ARW", 300000, 1);
    ws_queue_ack(&g_srv, 1);                       /* superseded: not ackable */
    chk("pf_superseded_not_ackable", g_srv.acks == 0u && !ws_delivered_test(&g_srv, 40));
    ws_queue_ack(&g_srv, 3);
    chk("pf_superseded_then_hole", g_srv.q.ack == 1u && ws_queue_acked_ahead(&g_srv) == 1u);
    ws_queue_ack(&g_srv, 2);
    chk("pf_superseded_passed", g_srv.q.ack == 3u && g_srv.acked_index == 41u);

    /* An old client acking in manifest order sees exactly the cumulative
     * watermark, acked_index and answers of before, with late .ARW files
     * superseding queued .JPG files along the way. */
    reset_all();
    g_range_lo = 1; g_range_hi = 30;
    sweep();
    {
        old_ack_model m;
        uint32_t same = 1, steps = 0, seq, late = 0;
        char want[24];
        ws_buf_lite b;
        m.ack = 0; m.acked_index = 0;
        while ((seq = first_listed()) != 0u && steps < 64u) {
            if (steps == 3u || steps == 11u) {
                /* a late .ARW of the stem two ahead supersedes its queued .JPG */
                uint32_t stem = g_srv.q.slot[(seq + 1u) % WS_QUEUE_CAP].index;
                ws_queue_push(&g_srv, stem, WS_EXT_ARW, "DSC0LATE.ARW", 300000, 1);
                late++;
                seq = first_listed();
            }
            post_ack(seq, g_srv.q.slot[(seq - 1u) % WS_QUEUE_CAP].size);
            old_ack(&m, seq);
            blite_init(&b, want, sizeof(want));
            blite_puts(&b, "\"ack\":");
            blite_putu(&b, m.ack);
            blite_puts(&b, ",");
            if (g_srv.q.ack != m.ack || g_srv.acked_index != m.acked_index || !contains(g_conn.resp, want) ||
                ws_queue_acked_ahead(&g_srv) != 0u)
                same = 0;
            steps++;
        }
        chk("pf_in_order_matches_cumulative", same && late == 2u && steps == 30u &&
                                              g_srv.q.ack == g_srv.q.head && ws_saved_floor(&g_srv) == g_srv.acked_index &&
                                              ws_saved_ack(&g_srv) == g_srv.q.ack);
    }

    /* Ring wrap with holes: seqs above WS_QUEUE_CAP reuse slots 0.. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    sweep();
    ack_in_order(1000);
    for (k = 0; k < 4u; k++) ws_scan(&g_srv);
    chk("pf_wrap_setup", g_srv.q.head == 1100u && g_srv.q.ack == 1000u && g_srv.q.slot[0].seq == 1025u);
    ws_queue_ack(&g_srv, 1100);
    ws_queue_ack(&g_srv, 1050);
    ws_queue_ack(&g_srv, 1025);
    http("GET /manifest?since=1020 HTTP/1.1\r\n\r\n");
    chk("pf_wrap_holes_not_listed", ws_queue_acked_ahead(&g_srv) == 3u && g_srv.q.ack == 1000u &&
                                    contains(g_conn.resp, "\"seq_id\":1024,") &&
                                    !contains(g_conn.resp, "\"seq_id\":1025,") &&
                                    contains(g_conn.resp, "\"seq_id\":1026,"));
    ack_in_order(1024);
    chk("pf_wrap_passes_acked_slot", g_srv.q.ack == 1025u);
    for (k = 1026; k <= 1099u; k++) if (k != 1050u) ws_queue_ack(&g_srv, k);
    chk("pf_wrap_drained", g_srv.q.ack == 1100u && ws_queue_pending(&g_srv) == 0u &&
                           ws_queue_acked_ahead(&g_srv) == 0u);

    /* Full ring with holes: every record but the oldest acked. Nothing is
     * overwritten and new photos wait; acking the oldest frees the ring. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1100;
    sweep();
    for (k = 2; k <= WS_QUEUE_CAP; k++) ws_queue_ack(&g_srv, k);
    fake_put(1101, WS_EXT_JPG, 3000);              /* new shot */
    ws_scan(&g_srv);
    http("GET /status HTTP/1.1\r\n\r\n");
    chk("pf_full_holes_waits", g_srv.q.head == WS_QUEUE_CAP && g_srv.q.ack == 0u &&
                               contains(g_conn.resp, "\"ring_free\":0") &&
                               contains(g_conn.resp, "\"acked_ahead\":1023,"));
    http("GET /file/1 HTTP/1.1\r\n\r\n");
    chk("pf_full_holes_oldest_intact", g_srv.q.slot[0].seq == 1u && contains(g_conn.resp, "HTTP/1.1 200 OK"));
    ws_queue_ack(&g_srv, 1);
    chk("pf_full_holes_fill_frees_ring", g_srv.q.ack == WS_QUEUE_CAP && ws_queue_pending(&g_srv) == 0u &&
                                         g_srv.acked_index == WS_QUEUE_CAP);
    ws_scan(&g_srv);
    chk("pf_full_holes_new_shot_first", g_srv.q.slot[0].seq == WS_QUEUE_CAP + 1u &&
                                        g_srv.q.slot[0].index == 1101u);
    for (k = 0; k < 4u; k++) ws_scan(&g_srv);
    chk("pf_full_holes_backfill_resumes", queued_stems_between(1025, 1100) == 76u && g_srv.refused_index == 0u);

    /* OFF/ON with holes (folder=): the photos acked out of order are not
     * sent again, the ones below them that were never acked are. */
    reset_all();
    g_range_lo = 1; g_range_hi = 10;
    sweep();
    ws_queue_ack(&g_srv, 2);
    ws_queue_ack(&g_srv, 5);
    ws_queue_ack(&g_srv, 9);
    chk("pf_off_state", g_srv.q.ack == 0u && g_srv.acked_index == 0u && ws_saved_floor(&g_srv) == 9u &&
                        ws_saved_ack(&g_srv) == 9u);
    n = ws_delivered_save(&g_srv, rec, sizeof(rec));
    reset_all();
    chk("pf_on_record_applies", ws_restore(&g_srv, 9, 9, rec, n, 1, 0) == 1 && g_srv.acked_index == 0u);
    sweep();
    chk("pf_on_seq_after_acked", g_srv.q.slot[9].seq == 10u && g_srv.q.slot[9].index == 1u);
    chk("pf_on_requeues_never_acked", g_srv.q.head == 16u && queued_stems_between(1, 1) == 1u &&
                                      queued_stems_between(3, 4) == 2u && queued_stems_between(6, 8) == 3u &&
                                      queued_stems_between(10, 10) == 1u);
    chk("pf_on_acked_not_resent", queued_stems_between(2, 2) == 0u && queued_stems_between(5, 5) == 0u &&
                                  queued_stems_between(9, 9) == 0u);
    /* Same, the record lost: the saved floor (highest acked, 9) applies, so
     * nothing acknowledged is sent twice (stems below it may be skipped). */
    reset_all();
    chk("pf_on_no_record_floor", ws_restore(&g_srv, 9, 9, 0, 0, 1, 0) == 0 && g_srv.acked_index == 9u);
    sweep();
    chk("pf_on_no_record_never_twice", g_srv.q.head == 10u && queued_stems_between(10, 10) == 1u);
    g_range_lo = g_range_hi = 0;
}

/* Transfer timing in /status: every fs.read of a /file stream costs 3 ms on
 * the fake clock; the 4 KiB io buffer makes 49 reads for 200,000 bytes. */
static void run_timing_checks(void) {
    ws_conn k;
    reset_all();
    fake_put(1, WS_EXT_ARW, 200000);
    ws_scan(&g_srv);
    g_fs.read_cost_ms = 3;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("timing_full_file", g_srv.xfer_bytes == 200000u && g_srv.xfer_reads == 49u &&
                            g_srv.xfer_read_ms == 147u && g_srv.xfer_read_max_ms == 3u &&
                            g_srv.xfer_skip_ms == 0u && g_srv.xfer_precrc_ms == 0u);
    /* A Range with the CRC unknown: no whole-file CRC pass any more; the
     * skipped prefix (25 reads, 75 ms) feeds the CRC, then 100,000 bytes. */
    g_srv.q.slot[0].crc_state = WS_CRC_PENDING;
    conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\nRange: bytes=100000-\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("timing_range_costs", g_srv.xfer_precrc_ms == 0u && g_srv.xfer_skip_ms == 75u &&
                              g_srv.xfer_bytes == 300000u && g_srv.xfer_reads == 49u + 25u);
    g_srv.tcp_sndbuf = 1048576u;
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    (void)ws_http_serve(&g_srv, &k);
    chk("timing_status_fields", contains(g_conn.resp, "\"xfer_kib\":292,") &&
                                contains(g_conn.resp, "\"xfer_read_ms\":222,") &&
                                contains(g_conn.resp, "\"xfer_reads\":74,") &&
                                contains(g_conn.resp, "\"xfer_skip_ms\":75,") &&
                                contains(g_conn.resp, "\"xfer_precrc_ms\":0,") &&
                                contains(g_conn.resp, "\"tcp_sndbuf\":1048576}"));
    /* Widest values still fit the status buffer. */
    g_srv.xfer_bytes = 0xFFFFFFFFFFFFFFFFull;
    g_srv.xfer_read_ms = g_srv.xfer_crc_ms = g_srv.xfer_send_ms = 0xFFFFFFFFu;
    g_srv.xfer_reads = g_srv.xfer_read_max_ms = g_srv.xfer_skip_ms = 0xFFFFFFFFu;
    g_srv.xfer_precrc_ms = g_srv.tcp_sndbuf = g_srv.errors = g_srv.files_served = 0xFFFFFFFFu;
    g_srv.capture_count = g_srv.next_index = g_srv.scan_end = g_srv.present_hi = 0xFFFFFFFFu;
    g_srv.cfg.first_index = 0xFFFFFFFFu;
    { uint32_t i; for (i = 0; i + 1u < sizeof(g_srv.cfg.dcim_dir); i++) g_srv.cfg.dcim_dir[i] = 'D'; }
    { uint32_t i; for (i = 0; i + 1u < sizeof(g_srv.fw); i++) g_srv.fw[i] = 'F'; }
    conn_init(&g_conn, &g_srv, "GET /status HTTP/1.1\r\n\r\n");
    k = conn_ops(&g_conn);
    chk("timing_status_widest_fits", ws_http_serve(&g_srv, &k) == 0 &&
                                     contains(g_conn.resp, "\"tcp_sndbuf\":4294967295}"));
    g_fs.read_cost_ms = 0;
}

int ws_run_checks(void);

int ws_run_checks(void) {
    g_check_count = 0;
    g_check_fail = 0;

    /* ---- CRC-32 vectors ---- */
    reset_all();
    chk("crc32_empty", ws_crc32(&g_srv, "", 0) == 0u);
    chk("crc32_check_vector", ws_crc32(&g_srv, "123456789", 9) == 0xCBF43926u);
    {
        uint8_t buf[64];
        uint32_t i;
        for (i = 0; i < sizeof(buf); i++) buf[i] = (uint8_t)(i * 7u + 3u);
        chk("crc32_matches_bitwise", ws_crc32(&g_srv, buf, sizeof(buf)) == ref_crc32(buf, sizeof(buf)));
    }

    /* ---- names/paths ---- */
    {
        char name[WS_NAME_MAX];
        char path[WS_PATH_MAX];
        chk("name_arw", ws_build_name(1234, WS_EXT_ARW, name) == 0 &&
                       ws_streq(name, "DSC01234.ARW"));
        chk("name_jpg", ws_build_name(7, WS_EXT_JPG, name) == 0 &&
                        ws_streq(name, "DSC00007.JPG"));
        chk("name_rejects_5digit", ws_build_name(10000, WS_EXT_JPG, name) != 0);
        chk("path_build", ws_build_path(&g_srv.cfg, 42, WS_EXT_ARW, path) == 0 &&
                          ws_streq(path, "A:/DCIM/100MSDCF/DSC00042.ARW"));
    }

    /* ---- queue mechanics ---- */
    reset_all();
    chk("queue_empty", ws_queue_pending(&g_srv) == 0u && ws_queue_next_pending(&g_srv) == 0u);
    chk("queue_push_seq1", ws_queue_push(&g_srv, 1, WS_EXT_JPG, "DSC00001.JPG", 5000, 1) == 1u);
    chk("queue_duplicate_rejected",
        ws_queue_push(&g_srv, 1, WS_EXT_JPG, "DSC00001.JPG", 5000, 1) == 0u);
    chk("queue_below_floor_rejected",
        ws_queue_push(&g_srv, 2, WS_EXT_JPG, "DSC00002.JPG", 10, 1) == 0u);
    chk("queue_pending_one", ws_queue_pending(&g_srv) == 1u);
    chk("queue_find", ws_queue_find(&g_srv, 1) == 0);
    ws_queue_ack(&g_srv, 1);
    chk("queue_ack_moves", g_srv.q.ack == 1u && ws_queue_pending(&g_srv) == 0u);
    chk("queue_find_acked_gone", ws_queue_find(&g_srv, 1) < 0);
    /* Seqs 1-3 listed, only 1 acked: OFF saves 3, so the next ON numbers
     * from 4 and seq 2 or 3 never names another photo. */
    (void)ws_queue_push(&g_srv, 2, WS_EXT_JPG, "DSC00002.JPG", 5000, 1);
    (void)ws_queue_push(&g_srv, 3, WS_EXT_JPG, "DSC00003.JPG", 5000, 1);
    chk("seq_floor_is_head", g_srv.q.ack == 1u && ws_seq_floor(&g_srv) == 3u);

    /* ---- Smart Single-Best ---- */
    reset_all();
    fake_put(10, WS_EXT_JPG, 8000);
    fake_put(10, WS_EXT_ARW, 300000);
    chk("scan_both_enqueues", ws_scan(&g_srv) >= 0);
    {
        uint32_t seq;
        int arw = 0, jpg = 0;
        for (seq = 1; seq <= g_srv.q.head; seq++) {
            if (g_srv.q.slot[seq - 1u].ext == WS_EXT_ARW) arw++;
            if (g_srv.q.slot[seq - 1u].ext == WS_EXT_JPG) jpg++;
        }
        chk("smart_both_arw_only", arw == 1 && jpg == 0);
        chk("smart_both_name", arw && ws_streq(g_srv.q.slot[0].name, "DSC00010.ARW"));
    }

    reset_all();
    fake_put(20, WS_EXT_JPG, 8000);
    ws_scan(&g_srv);
    chk("smart_jpg_only", g_srv.q.head == 1u && g_srv.q.slot[0].ext == WS_EXT_JPG);

    reset_all();
    fake_put(30, WS_EXT_ARW, 300000);
    ws_scan(&g_srv);
    chk("smart_arw_only", g_srv.q.head == 1u && g_srv.q.slot[0].ext == WS_EXT_ARW);

    /* Late .ARW supersedes a queued .JPG and the watermark skips it. */
    reset_all();
    fake_put(40, WS_EXT_JPG, 8000);
    ws_scan(&g_srv);
    fake_put(40, WS_EXT_ARW, 300000);
    g_srv.next_index = 40;          /* re-probe the same stem */
    g_srv.scan_end = 41;
    ws_scan(&g_srv);
    chk("smart_late_arw_head2", g_srv.q.head == 2u);
    chk("smart_late_arw_supersedes",
        g_srv.q.slot[0].ext == WS_EXT_JPG && g_srv.q.slot[0].ready == 0u &&
        g_srv.q.slot[1].ext == WS_EXT_ARW && g_srv.q.slot[1].ready == 1u);
    ws_queue_ack(&g_srv, 2);
    chk("smart_superseded_skipped", g_srv.q.ack == 2u && g_srv.acked_index == 40u);

    /* Burst quiet window: no probe while a capture is under 300 ms old. */
    reset_all();
    fake_put(50, WS_EXT_ARW, 300000);
    ws_note_capture(&g_srv);        /* now == 100000 */
    g_fs.now += 100u;
    ws_scan(&g_srv);
    chk("burst_quiet_blocks_probe", g_srv.q.head == 0u);
    g_fs.now += 400u;
    g_srv.next_index = 50;
    g_srv.scan_end = 51;
    ws_scan(&g_srv);
    chk("burst_quiet_expires", g_srv.q.head == 1u);

    /* A growing file updates the queued record and re-arms its CRC. */
    reset_all();
    fake_put(60, WS_EXT_ARW, 300000);
    ws_scan(&g_srv);
    chk("growth_first_size", g_srv.q.head == 1u && g_srv.q.slot[0].size == 300000u);
    g_srv.q.slot[0].crc_state = WS_CRC_KNOWN;
    g_srv.q.slot[0].crc32 = 0x12345678u;
    fake_lookup(60, WS_EXT_ARW)->size = 400000;
    g_srv.next_index = 60;
    g_srv.scan_end = 61;
    ws_scan(&g_srv);
    chk("growth_updates_size", g_srv.q.head == 1u && g_srv.q.slot[0].size == 400000u);
    chk("growth_resets_crc", g_srv.q.slot[0].crc_state == WS_CRC_PENDING);

    /* A photo served while the camera was still writing it is not acked with
     * the size it was served at: the ack reads the size on the card again. */
    reset_all();
    fake_put(70, WS_EXT_ARW, 300000);
    ws_scan(&g_srv);
    {
        ws_conn k;
        conn_init(&g_conn, &g_srv, "GET /file/1 HTTP/1.1\r\n\r\n");
        k = conn_ops(&g_conn);
        (void)ws_http_serve(&g_srv, &k);
        fake_lookup(70, WS_EXT_ARW)->size = 400000;      /* still being written */
        conn_init(&g_conn, &g_srv,
                  "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":300000}");
        k = conn_ops(&g_conn);
        chk("ack_refused_file_grew", ws_http_serve(&g_srv, &k) == 0 && contains(g_conn.resp, " 409 ") &&
                                     contains(g_conn.resp, "file_changed") && g_srv.q.ack == 0u);
        chk("ack_refused_takes_new_size", g_srv.q.slot[0].size == 400000u &&
                                          g_srv.q.slot[0].crc_state == WS_CRC_PENDING);
        conn_init(&g_conn, &g_srv,
                  "POST /ack/1 HTTP/1.1\r\nContent-Length: 15\r\n\r\n{\"size\":400000}");
        k = conn_ops(&g_conn);
        chk("ack_settled_size_ok", ws_http_serve(&g_srv, &k) == 0 &&
                                   contains(g_conn.resp, "\"acked\":true") && g_srv.q.ack == 1u);
    }

    /* ---- HTTP ---- */
    reset_all();
    fake_put(1, WS_EXT_JPG, 5000);
    fake_put(1, WS_EXT_ARW, 200000);
    ws_scan(&g_srv); g_fs.now += 400u; ws_scan(&g_srv);
    chk("http_setup_one_pending", ws_queue_pending(&g_srv) == 1u);
    run_protocol_checks();

    /* ---- power machine ---- */
    reset_all();
    chk("power_initial_off", ws_power_state(&g_srv) == WS_POWER_OFF);
    ws_power_on(&g_srv);
    chk("power_on_active", ws_power_state(&g_srv) == WS_POWER_ACTIVE &&
                          g_fs.last_power == WS_POWER_ACTIVE);
    g_fs.now += 46000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_idle_standby", ws_power_state(&g_srv) == WS_POWER_STANDBY);
    ws_note_capture(&g_srv);
    g_fs.now += 1000u;
    ws_power_tick(&g_srv, g_fs.now);
    chk("power_capture_active", ws_power_state(&g_srv) == WS_POWER_ACTIVE);
    ws_power_off(&g_srv);
    chk("power_off", ws_power_state(&g_srv) == WS_POWER_OFF);

    /* ---- cursor/discovery ---- */
    reset_all();
    fake_put(5000, WS_EXT_ARW, 300000);
    g_srv.cfg.first_index = 4990;
    g_srv.cfg.discover_span = 32;
    g_srv.next_index = 0;
    ws_scan(&g_srv);
    chk("discovery_window_finds_5000",
        g_srv.q.head == 1u && g_srv.q.slot[0].index == 5000u);
    chk("discovery_cursor_is_stem_after_last", g_srv.next_index == 5001u);

    /* Miss-limit exit (the camera path): the mark is the stem after the last
     * photo, not past the trailing run of misses. */
    reset_all();
    fake_put(1, WS_EXT_JPG, 5000);
    fake_put(2, WS_EXT_JPG, 5000);
    fake_put(3, WS_EXT_JPG, 5000);
    g_srv.next_index = 0;
    { uint32_t k; for (k = 0; k < 8u && (k == 0u || g_srv.discovering); k++) ws_scan(&g_srv); }
    chk("discovery_miss_limit_done", g_srv.discovering == 0u && g_srv.q.head == 3u);
    chk("discovery_miss_limit_cursor", g_srv.next_index == 4u);
    fake_put(4, WS_EXT_JPG, 5000);
    ws_scan(&g_srv);
    chk("discovery_next_stem_found", g_srv.q.head == 4u && g_srv.q.slot[3].index == 4u);

    /* Full queue: probes refused for lack of room count as misses, so the
     * sweep ends at the 1024-photo cap; the mark must stay at the first
     * un-queued stem so the rest is drained after an ack. */
    reset_all();
    g_range_lo = 1; g_range_hi = 1500;
    g_srv.next_index = 0;
    { uint32_t k; for (k = 0; k < 64u; k++) ws_scan(&g_srv); }
    chk("full_queue_stops_at_cap", g_srv.q.head == WS_QUEUE_CAP);
    /* The cursor marks the end of the card; refused stems wait on the backfill cursor. */
    chk("full_queue_cursor", g_srv.next_index == 1501u && g_srv.refused_index == WS_QUEUE_CAP + 1u);
    ack_in_order(g_srv.q.head);
    { uint32_t k; for (k = 0; k < 64u; k++) ws_scan(&g_srv); }
    chk("full_queue_drains_rest", g_srv.q.head == 1500u);
    g_range_lo = g_range_hi = 0;

    reset_all();
    chk("scan_budget_bounds_work", g_srv.cfg.scan_budget == 128u);

    run_backfill_checks();
    run_ring_skip_checks();
    run_range_checks();
    run_pace_checks();
    run_preview_parser_checks();
    run_preview_http_checks();
    run_preview_io_checks();
    run_per_file_ack_checks();
    run_timing_checks();
    run_folder_plan_checks();
    run_cfg_checks();
    run_status_progress_checks();
    run_wait_checks();
    run_log_checks();
    run_client_gone_checks();
    run_req_log_checks();
    run_status_widest_checks();
    run_request_deadline_checks();
    run_zeroed_state_checks();

    return (int)g_check_fail;
}
