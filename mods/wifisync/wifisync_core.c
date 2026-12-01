/* WiFiSync camera-side core implementation. Freestanding: no libc, no heap. */
#include "wifisync_core.h"

/* ---- callbacks, each read once --------------------------------------------
 * Mod Loader v2 zeroes the mod's state (this ws_server included) at every ON,
 * also under a worker that outlived the last OFF. Every callback is read once
 * into a local: the call then goes to the function that was there, or, once
 * zeroed, fails (fs: -1) or does nothing, instead of reading the pointer a
 * second time and jumping to address 0. */
#define WS_ONCE(x) (*(__typeof__(x) volatile *)&(x))

static uint32_t cb_now(const ws_server *s) {
    uint32_t (*f)(void *) = WS_ONCE(s->plat.now_ms);
    return f ? f(s->plat.ctx) : 0u;
}

static void cb_log(const ws_server *s, const char *msg, uint32_t v) {
    void (*f)(void *, const char *, uint32_t) = WS_ONCE(s->plat.log);
    if (f) f(s->plat.ctx, msg, v);
}

/* A zeroed state (live no longer WS_LIVE) always asks to stop: the worker
 * that runs on it ends its loops instead of waiting on a clock that reads 0. */
static int cb_stop(const ws_server *s) {
    int (*f)(void *) = WS_ONCE(s->plat.should_stop);
    if (WS_ONCE(s->live) != WS_LIVE) return 1;
    return f ? f(s->plat.ctx) : 0;
}

static int cb_power(const ws_server *s, uint32_t state) {
    int (*f)(void *, uint32_t) = WS_ONCE(s->plat.set_power);
    return f ? f(s->plat.ctx, state) : 0;
}

static void cb_yield(const ws_server *s) {
    void (*f)(void *) = WS_ONCE(s->plat.yield);
    if (f) f(s->plat.ctx);
}

static int fs_stat_(const ws_server *s, const char *path, uint32_t *size, uint32_t *mtime) {
    int (*f)(void *, const char *, uint32_t *, uint32_t *) = WS_ONCE(s->fs.stat);
    return f ? f(s->fs.ctx, path, size, mtime) : -1;
}

static int fs_open_(const ws_server *s, const char *path, void **h) {
    int (*f)(void *, const char *, void **) = WS_ONCE(s->fs.open);
    return f ? f(s->fs.ctx, path, h) : -1;
}

static int fs_read_(const ws_server *s, void *h, void *buf, uint32_t len) {
    int (*f)(void *, void *, void *, uint32_t) = WS_ONCE(s->fs.read);
    return (f && buf) ? f(s->fs.ctx, h, buf, len) : -1;
}

static int fs_close_(const ws_server *s, void *h) {
    int (*f)(void *, void *) = WS_ONCE(s->fs.close);
    return f ? f(s->fs.ctx, h) : -1;
}

/* ------------------------------------------------------------------ util */

uint32_t ws_strlen(const char *s) {
    uint32_t n = 0;
    if (!s) return 0;
    while (s[n]) n++;
    return n;
}

int ws_streq(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return *a == *b;
}

int ws_strneq(const char *a, const char *b, uint32_t n) {
    uint32_t i;
    for (i = 0; i < n; i++) {
        if (a[i] != b[i]) return 0;
        if (!a[i]) return 1;
    }
    return 1;
}

void ws_memcpy(void *dst, const void *src, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    while (n--) *d++ = *s++;
}

void ws_memset(void *dst, uint8_t v, uint32_t n) {
    uint8_t *d = (uint8_t *)dst;
    while (n--) *d++ = v;
}

int ws_memcmp(const void *a, const void *b, uint32_t n) {
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    while (n--) {
        if (*pa != *pb) return (int)*pa - (int)*pb;
        pa++; pb++;
    }
    return 0;
}

int ws_parse_u32(const char *s, uint32_t *out) {
    uint32_t v = 0;
    int digits = 0;
    if (!s || !out) return -1;
    while (*s == ' ') s++;
    while (*s >= '0' && *s <= '9') {
        uint32_t d = (uint32_t)(*s - '0');
        if (v > 429496729u) return -1;
        v = v * 10u + d;
        digits++;
        s++;
    }
    if (!digits) return -1;
    *out = v;
    return 0;
}

static const char *ws_ext_suffix(uint8_t ext) {
    switch (ext) {
    case WS_EXT_JPG: return "JPG";
    case WS_EXT_ARW: return "ARW";
    default:         return "";
    }
}

const char *ws_ext_name(uint8_t ext) { return ws_ext_suffix(ext); }

static void put_4digits(char *out, uint32_t v) {
    out[0] = (char)('0' + ((v / 1000u) % 10u));
    out[1] = (char)('0' + ((v / 100u) % 10u));
    out[2] = (char)('0' + ((v / 10u) % 10u));
    out[3] = (char)('0' + (v % 10u));
}

/* The 4-char filename prefix actually used: the configured one when it has 4
 * characters, else "DSC0" (folder= leaves cfg.prefix empty). */
static const char *effective_prefix(const char *prefix) {
    return (prefix && prefix[0] && prefix[1] && prefix[2] && prefix[3]) ? prefix : "DSC0";
}

static int build_name_with_prefix(const char *prefix, uint32_t index, uint8_t ext, char *out) {
    const char *suf = ws_ext_suffix(ext);
    const char *pfx = effective_prefix(prefix);
    if (!suf[0] || index > 9999u) return -1;
    out[0] = pfx[0]; out[1] = pfx[1]; out[2] = pfx[2]; out[3] = pfx[3];
    put_4digits(out + 4, index);
    out[8] = '.';
    out[9] = suf[0];
    out[10] = suf[1];
    out[11] = suf[2];
    out[12] = 0;
    return 0;
}

int ws_build_name(uint32_t index, uint8_t ext, char *out) {
    return build_name_with_prefix(0, index, ext, out);
}

int ws_build_path(const ws_config *cfg, uint32_t index, uint8_t ext, char *out) {
    uint32_t n = ws_strlen(cfg->dcim_dir);
    uint32_t i;
    char name[WS_NAME_MAX];
    if (build_name_with_prefix(cfg->prefix, index, ext, name) != 0) return -1;
    if (n + 1u + sizeof(name) > WS_PATH_MAX) return -1;
    for (i = 0; i < n; i++) out[i] = cfg->dcim_dir[i];
    out[n] = '/';
    ws_memcpy(out + n + 1u, name, sizeof(name));
    return 0;
}

/* -------------------------------------------------------------- CRC-32 */
/* Slice-by-4 over a runtime-built table: keeps 1 KiB out of .rodata, where the
 * SMOD relocation scanner would have to reason about it. */

/* Defined below; declared here because handle_ack() and the routes use it. */
static const char *find_key(const char *from, const char *end, const char *key, uint32_t key_len);
static void pace_start(ws_server *s);
static void pace(ws_server *s, uint32_t n);

void ws_crc_init(ws_server *s) {
    uint32_t i, j, c;
    if (s->crc_ready) return;
    for (i = 0; i < 256u; i++) {
        c = i;
        for (j = 0; j < 8u; j++) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        s->crc_table[0][i] = c;
    }
    for (i = 0; i < 256u; i++) {
        uint32_t v = s->crc_table[0][i];
        s->crc_table[1][i] = (v >> 8) ^ s->crc_table[0][v & 0xFFu];
        v = s->crc_table[1][i];
        s->crc_table[2][i] = (v >> 8) ^ s->crc_table[0][v & 0xFFu];
        v = s->crc_table[2][i];
        s->crc_table[3][i] = (v >> 8) ^ s->crc_table[0][v & 0xFFu];
    }
    s->crc_ready = 1;
}

uint32_t ws_crc32_update(const ws_server *s, uint32_t crc, const void *buf, uint32_t len) {
    const uint8_t *p = (const uint8_t *)buf;
    const uint32_t *t0 = s->crc_table[0], *t1 = s->crc_table[1];
    const uint32_t *t2 = s->crc_table[2], *t3 = s->crc_table[3];
    while (len >= 4u) {
        uint32_t x = crc ^ ((uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                            ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24));
        crc = t3[x & 0xFFu] ^ t2[(x >> 8) & 0xFFu] ^
              t1[(x >> 16) & 0xFFu] ^ t0[(x >> 24) & 0xFFu];
        p += 4;
        len -= 4u;
    }
    while (len--) crc = t0[(crc ^ *p++) & 0xFFu] ^ (crc >> 8);
    return crc;
}

uint32_t ws_crc32(const ws_server *s, const void *buf, uint32_t len) {
    return ws_crc32_update(s, 0xFFFFFFFFu, buf, len) ^ 0xFFFFFFFFu;
}

/* ---------------------------------------------------------------- queue */

static int ws_slot_valid(const ws_server *s, uint32_t seq) {
    return seq != 0u && seq <= s->q.head;
}

static uint32_t ws_slot_of(const ws_server *s, uint32_t seq) {
    (void)s;
    return (seq - 1u) % WS_QUEUE_CAP;
}

void ws_queue_reset(ws_server *s) {
    ws_memset(&s->q, 0, sizeof(s->q));
}

uint32_t ws_queue_pending(const ws_server *s) {
    return s->q.head - s->q.ack;
}

uint32_t ws_queue_next_pending(const ws_server *s) {
    return (s->q.ack < s->q.head) ? s->q.ack + 1u : 0u;
}

int32_t ws_queue_find(const ws_server *s, uint32_t seq) {
    if (!ws_slot_valid(s, seq) || seq <= s->q.ack) return -1;
    {
        uint32_t slot = ws_slot_of(s, seq);
        if (s->q.slot[slot].seq != seq) return -1;
        if (!s->q.slot[slot].ready || s->q.slot[slot].done) return -1;
        return (int32_t)slot;
    }
}

static uint32_t ws_min_size_for(const ws_server *s, uint8_t ext) {
    return (ext == WS_EXT_ARW) ? s->cfg.min_arw : s->cfg.min_jpg;
}

/* Is a file with the same index and extension in the ring above the
 * watermark (pending, or acked ahead of it)? */
static ws_entry *ws_find_unacked(ws_server *s, uint32_t index, uint8_t ext) {
    uint32_t seq;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->index == index && e->ext == ext) return e;
    }
    return 0;
}

uint32_t ws_queue_push(ws_server *s, uint32_t index, uint8_t ext,
                       const char *name, uint32_t size, uint32_t mtime) {
    uint32_t slot;
    ws_entry *e;
    uint32_t seq;
    ws_entry *old;
    if (ext != WS_EXT_JPG && ext != WS_EXT_ARW) return 0;
    if (!name || !name[0]) return 0;
    if (size < ws_min_size_for(s, ext)) return 0;
    /* Re-observation of a queued file: a growth means the writer had not
     * finished when it was first seen. Update the size and drop the cached
     * CRC so the next /file computes it over the final bytes. */
    old = ws_find_unacked(s, index, ext);
    if (old) {
        if (!old->done && size > old->size) {
            old->size = size;
            old->mtime = mtime;
            old->crc_state = WS_CRC_PENDING;
            old->crc32 = 0;
            s->events++;
        }
        return 0;
    }
    if (ws_queue_pending(s) >= WS_QUEUE_CAP) return 0;
    /* Smart Single-Best is final: a late .ARW supersedes a queued .JPG of the
     * same stem so the phone never receives the duplicate. */
    if (ext == WS_EXT_ARW) {
        uint32_t q;
        for (q = s->q.ack + 1u; q <= s->q.head; q++) {
            ws_entry *old = &s->q.slot[ws_slot_of(s, q)];
            if (old->seq == q && old->index == index && old->ext == WS_EXT_JPG) {
                old->ready = 0;
                s->events++;
            }
        }
    }
    seq = s->q.head + 1u;
    slot = ws_slot_of(s, seq);
    e = &s->q.slot[slot];
    ws_memset(e, 0, sizeof(*e));
    e->seq = seq;
    e->index = index;
    e->size = size;
    e->mtime = mtime;
    e->ext = ext;
    e->ready = 1;
    e->crc_state = WS_CRC_PENDING;
    {
        uint32_t i = 0;
        while (name[i] && i + 1u < WS_NAME_MAX) { e->name[i] = name[i]; i++; }
        e->name[i] = 0;
    }
    s->q.head = seq;
    s->events++;
    return seq;
}

/* ------------------------------------------------------- delivered stems */
/* One bit per DCF stem the phone acknowledged in this camera session. Unlike
 * acked_index (a high-water mark), it says nothing about stems below an
 * acknowledged one, so photos the phone never fetched stay eligible after an
 * OFF/ON (B17). */

static void delivered_set(ws_server *s, uint32_t index) {
    if (index < WS_DELIVERED_BYTES * 8u)
        s->delivered[index >> 3] = (uint8_t)(s->delivered[index >> 3] | (1u << (index & 7u)));
}

int ws_delivered_test(const ws_server *s, uint32_t index) {
    if (index >= WS_DELIVERED_BYTES * 8u) return 0;
    return (int)((s->delivered[index >> 3] >> (index & 7u)) & 1u);
}

void ws_delivered_clear(ws_server *s) {
    ws_memset(s->delivered, 0, WS_DELIVERED_BYTES);
}

static uint32_t fnv_bounded(uint32_t h, const char *p, uint32_t cap) {
    uint32_t i;
    for (i = 0; i < cap && p[i]; i++) h = (h ^ (uint8_t)p[i]) * 16777619u;
    return h;
}

uint32_t ws_delivered_key(const ws_server *s) {
    uint32_t h = fnv_bounded(2166136261u, s->cfg.dcim_dir, sizeof(s->cfg.dcim_dir));
    h = (h ^ (uint8_t)'/') * 16777619u;
    /* The prefix the files really carry: with and without folder= the same
     * card gives the same key, so a mode switch keeps the record. */
    return fnv_bounded(h, effective_prefix(s->cfg.prefix), 4u);
}

static void put_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint32_t get_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void ws_delivered_header(const ws_server *s, uint8_t out[8]) {
    put_le32(out, WS_DELIVERED_MAGIC);
    put_le32(out + 4, ws_delivered_key(s));
}

/* CRC-32 of header + bitmap, so a torn or corrupted file is refused. */
static uint32_t delivered_crc(const ws_server *s, const uint8_t hdr[8], const uint8_t *bitmap) {
    uint32_t crc = ws_crc32_update(s, 0xFFFFFFFFu, hdr, 8u);
    return ws_crc32_update(s, crc, bitmap, WS_DELIVERED_BYTES) ^ 0xFFFFFFFFu;
}

void ws_delivered_trailer(const ws_server *s, uint8_t out[4]) {
    uint8_t hdr[8];
    ws_delivered_header(s, hdr);
    put_le32(out, delivered_crc(s, hdr, s->delivered));
}

uint32_t ws_delivered_save(const ws_server *s, uint8_t *out, uint32_t cap) {
    if (!out || cap < WS_DELIVERED_REC) return 0;
    ws_delivered_header(s, out);
    ws_memcpy(out + 8, s->delivered, WS_DELIVERED_BYTES);
    ws_delivered_trailer(s, out + 8 + WS_DELIVERED_BYTES);
    return WS_DELIVERED_REC;
}

int ws_delivered_load(ws_server *s, const uint8_t *rec, uint32_t len) {
    if (!rec || len != WS_DELIVERED_REC || get_le32(rec) != WS_DELIVERED_MAGIC) return 0;
    if (get_le32(rec + 8 + WS_DELIVERED_BYTES) != delivered_crc(s, rec, rec + 8)) return 0;
    if (get_le32(rec + 4) == ws_delivered_key(s))
        ws_memcpy(s->delivered, rec + 8, WS_DELIVERED_BYTES);
    else
        ws_delivered_clear(s);               /* another folder: nothing delivered here */
    return 1;
}

int ws_restore(ws_server *s, uint32_t saved_ack, uint32_t saved_acked_index,
               const uint8_t *rec, uint32_t rec_len, int folder_mode, uint32_t disc_max_idx) {
    int applied;
    s->acked_index = saved_acked_index;
    if (saved_ack > 0u) {
        s->q.ack = saved_ack;               /* seq numbering continues after it */
        s->q.head = saved_ack;
    }
    applied = ws_delivered_load(s, rec, rec_len);
    /* folder=: the record names every stem the phone acknowledged, so the
     * coarse acked_index floor is dropped and photos below an acknowledged
     * one that were never fetched are queued again (B17). */
    if (applied && folder_mode) s->acked_index = 0;
    /* Without folder=: only photos newer than the card's highest at ON. */
    if (disc_max_idx > s->acked_index && disc_max_idx < 9999u) {
        s->acked_index = disc_max_idx;
        s->next_index = disc_max_idx + 1u;
        s->discovering = 0;
    }
    return applied;
}

/* ---------------------------------------------------- folder listing */

static int listed_absent(const ws_server *s, uint32_t index) {
    if (!s->present_hi || index > s->present_hi || index >= WS_DELIVERED_BYTES * 8u) return 0;
    return !((s->present[index >> 3] >> (index & 7u)) & 1u);
}

/* "PPPPdddd.JPG" / ".ARW": 4-char prefix, stem 1..9999, extension in any case. */
static int dcf_name(const char *name, uint32_t *index, char prefix[5]) {
    uint32_t i, v = 0;
    char e0, e1, e2;
    if (!name) return 0;
    for (i = 0; i < 12u; i++)
        if (!name[i]) return 0;
    if (name[12] || name[8] != '.') return 0;
    for (i = 4; i < 8u; i++) {
        if (name[i] < '0' || name[i] > '9') return 0;
        v = v * 10u + (uint32_t)(name[i] - '0');
    }
    e0 = (char)(name[9] & ~0x20); e1 = (char)(name[10] & ~0x20); e2 = (char)(name[11] & ~0x20);
    if (!((e0 == 'J' && e1 == 'P' && e2 == 'G') || (e0 == 'A' && e1 == 'R' && e2 == 'W'))) return 0;
    if (!v) return 0;
    *index = v;
    for (i = 0; i < 4u; i++) prefix[i] = name[i];
    prefix[4] = 0;
    return 1;
}

typedef struct plan_acc {
    ws_server *s;
    uint32_t n, lo, hi;
    char prefix[5];
} plan_acc;

static void plan_each(void *arg, const char *name) {
    plan_acc *a = (plan_acc *)arg;
    uint32_t idx;
    char pfx[5];
    if (!dcf_name(name, &idx, pfx)) return;
    a->s->present[idx >> 3] = (uint8_t)(a->s->present[idx >> 3] | (1u << (idx & 7u)));
    a->n++;
    if (!a->lo || idx < a->lo) a->lo = idx;
    if (idx >= a->hi) {
        a->hi = idx;
        ws_memcpy(a->prefix, pfx, sizeof(pfx));
    }
}

static int plan_list(ws_server *s, const ws_dir_ops *ops, plan_acc *a) {
    ws_memset(a, 0, sizeof(*a));
    a->s = s;
    ws_memset(s->present, 0, WS_DELIVERED_BYTES);
    return ops->list(ops->ctx, s->cfg.dcim_dir, plan_each, a);
}

int ws_folder_plan(ws_server *s, const ws_dir_ops *ops, uint32_t *files) {
    plan_acc a;
    int rc, plan = WS_PLAN_FOLDER;
    char dir[WS_PATH_MAX];
    *files = 0;
    rc = plan_list(s, ops, &a);
    if (!a.n) {
        /* Empty or missing: the camera writes elsewhere (e.g. 102MSDCF after 100). */
        if (!ops->newest_folder || ops->newest_folder(ops->ctx, dir, sizeof(dir)) != 0)
            return (rc < 0) ? WS_PLAN_NO_LISTING : WS_PLAN_NO_PHOTO;
        if (ws_streq(dir, s->cfg.dcim_dir)) return WS_PLAN_NO_PHOTO;
        ws_memcpy(s->cfg.dcim_dir, dir, sizeof(s->cfg.dcim_dir));
        s->cfg.dcim_dir[sizeof(s->cfg.dcim_dir) - 1u] = 0;
        rc = plan_list(s, ops, &a);
        if (!a.n) return WS_PLAN_NO_PHOTO;
        plan = WS_PLAN_FALLBACK;
    }
    (void)rc;
    if (a.prefix[0]) ws_memcpy(s->cfg.prefix, a.prefix, sizeof(s->cfg.prefix));
    s->cfg.first_index = a.lo;
    s->cfg.discover_span = a.hi - a.lo + 1u;
    s->present_hi = a.hi;
    s->watch_index = (a.hi < 9999u) ? a.hi + 1u : 0u;
    *files = a.n;
    return plan;
}

/* Watermark: pass every record at the bottom that needs nothing more, i.e.
 * acknowledged on its own (done) or superseded (not ready). Bounded by the
 * ring: head - ack <= WS_QUEUE_CAP. The legacy acked_index floor rises only
 * with the watermark, so it never passes a photo still pending below it. */
static void queue_advance(ws_server *s) {
    while (s->q.ack < s->q.head) {
        const ws_entry *n = &s->q.slot[ws_slot_of(s, s->q.ack + 1u)];
        if (n->seq == s->q.ack + 1u && n->ready && !n->done) break;
        if (n->seq == s->q.ack + 1u && n->done && n->index > s->acked_index)
            s->acked_index = n->index;
        s->q.ack++;
    }
}

void ws_queue_ack(ws_server *s, uint32_t seq) {
    ws_entry *e;
    if (seq == 0u || seq > s->q.head || seq <= s->q.ack) return;
    e = &s->q.slot[ws_slot_of(s, seq)];
    if (e->seq != seq || e->done || !e->ready) return;   /* superseded: the watermark passes it */
    e->done = 1;
    delivered_set(s, e->index);
    if (e->index > s->acked_hi) s->acked_hi = e->index;
    if (seq > s->acked_seq_hi) s->acked_seq_hi = seq;
    s->acks++;
    queue_advance(s);
    s->events++;
}

uint32_t ws_queue_acked_ahead(const ws_server *s) {
    uint32_t seq, n = 0;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        const ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->done) n++;
    }
    return n;
}

uint32_t ws_saved_floor(const ws_server *s) {
    return (s->acked_hi > s->acked_index) ? s->acked_hi : s->acked_index;
}

uint32_t ws_saved_ack(const ws_server *s) {
    return (s->acked_seq_hi > s->q.ack) ? s->acked_seq_hi : s->q.ack;
}

uint32_t ws_seq_floor(const ws_server *s) {
    return (s->q.head > s->q.ack) ? s->q.head : s->q.ack;
}

/* ------------------------------------------------------- capture + scan */

void ws_note_capture(ws_server *s) {
    /* Runs inside the ConPutWriteStill interposition: no I/O, no allocation,
     * one word store for the flag and one for the clock. */
    s->capture_count++;
    s->last_capture_ms = cb_now(s);
    s->events++;
}

static int probe_file(ws_server *s, uint32_t index, uint8_t ext,
                      uint32_t *size, uint32_t *mtime) {
    char path[WS_PATH_MAX];
    uint32_t sz = 0, mt = 0;
    void *h = 0;
    if (ws_build_path(&s->cfg, index, ext, path) != 0) return -1;
    if (fs_stat_(s, path, &sz, &mt) != 0) return 0;
    if (sz < ws_min_size_for(s, ext)) return 0;
    if (fs_open_(s, path, &h) != 0) return 0;
    (void)fs_close_(s, h);
    *size = sz;
    *mtime = mt;
    return 1;
}

/* Outcome of probing one stem. Only PICK_MISSING is a miss for the cursor: a
 * photo that exists but needs nothing still marks where the card's run is. */
#define PICK_MISSING 0   /* no complete .ARW/.JPG at this stem */
#define PICK_QUEUED  1   /* enqueued now */
#define PICK_KNOWN   2   /* exists, nothing to send: delivered, below acked_index, or queued */
#define PICK_NO_ROOM 3   /* exists, must be sent, but the queue is full */

/* Smart Single-Best: for one stem, .ARW wins whenever both exist; a lone .JPG
 * is sent as .JPG; a lone .ARW is sent as .ARW. Returns PICK_* or -1.
 * use_floor 0 skips the acked_index floor (the delivered bitmap still
 * applies): for the backfill walk, see ws_scan. */
static int smart_pick_in(ws_server *s, uint32_t index, int use_floor) {
    uint32_t arw_size = 0, arw_mtime = 0, jpg_size = 0, jpg_mtime = 0;
    int has_arw, has_jpg;
    char name[WS_NAME_MAX];
    uint32_t size, mtime;
    uint8_t ext;
    pace(s, 0);                     /* a sweep is many Fsys calls: pause like a file loop */
    has_arw = probe_file(s, index, WS_EXT_ARW, &arw_size, &arw_mtime);
    has_jpg = probe_file(s, index, WS_EXT_JPG, &jpg_size, &jpg_mtime);
    if (has_arw < 0 || has_jpg < 0) return -1;
    if (!has_arw && !has_jpg) return PICK_MISSING;
    if (has_arw) {
        ext = WS_EXT_ARW; size = arw_size; mtime = arw_mtime;
    } else {
        ext = WS_EXT_JPG; size = jpg_size; mtime = jpg_mtime;
    }
    if ((use_floor && s->acked_index && index <= s->acked_index) || ws_delivered_test(s, index))
        return PICK_KNOWN;
    if (build_name_with_prefix(s->cfg.prefix, index, ext, name) != 0) return -1;
    if (ws_queue_push(s, index, ext, name, size, mtime) != 0u) {
        cb_log(s, "queued", index);
        return PICK_QUEUED;
    }
    /* Refused: already queued (the push recorded any growth) or no room. */
    return ws_find_unacked(s, index, ext) ? PICK_KNOWN : PICK_NO_ROOM;
}

static int smart_pick(ws_server *s, uint32_t index) {
    return smart_pick_in(s, index, 1);
}

int ws_scan(ws_server *s) {
    uint32_t now = cb_now(s);
    uint32_t budget, added = 0;
    uint32_t i, p, stop;
    int r;

    if (s->next_index == 0u) {
        s->next_index = s->cfg.first_index ? s->cfg.first_index : 1u;
        s->scan_end = s->next_index + (s->cfg.discover_span ? s->cfg.discover_span : 64u);
        if (s->scan_end > 10000u) s->scan_end = 10000u;
        s->discovering = 1;
        s->window_added = 0;
        s->miss_run = 0;
        s->refused_index = 0;
        s->last_scan_ms = 0;
    }
    /* Burst quiet window: while the camera is writing, the SD card keeps its
     * full bandwidth and a half-written file is never enqueued. Nothing is
     * probed, so the sweep resumes on the same stem instead of counting the
     * stems it could not look at as misses. */
    if (s->last_capture_ms && (uint32_t)(now - s->last_capture_ms) < WS_BURST_QUIET_MS) {
        s->last_scan_ms = now;
        return 0;
    }
    budget = s->cfg.scan_budget ? s->cfg.scan_budget : 128u;
    pace_start(s);

    if (s->discovering) {
        /* Bounded first sweep over [first_index, first_index + discover_span).
         * A contiguous run is found in one or two calls; the miss limit stops
         * a nearly empty card early instead of walking all 9999 stems. A photo
         * already delivered, or refused for lack of queue room, belongs to the
         * run like one that is queued now. */
        if (s->watch_index) {
            /* New captures land above the listed range: probe it every tick,
             * so a new shot never waits for the backfill sweep. */
            uint32_t fwd = s->cfg.probe_forward ? s->cfg.probe_forward : 64u;
            uint32_t wstop = s->watch_index + fwd;
            if (wstop > 10000u) wstop = 10000u;
            for (p = s->watch_index; p < wstop && budget; p++) {
                budget--;
                r = smart_pick(s, p);
                if (r == PICK_NO_ROOM) break;
                if (r == PICK_QUEUED || r == PICK_KNOWN) {
                    if (r == PICK_QUEUED) added++;
                    s->watch_index = p + 1u;
                    wstop = s->watch_index + fwd;
                    if (wstop > 10000u) wstop = 10000u;
                }
            }
        }
        while (s->next_index < s->scan_end && budget) {
            i = s->next_index;
            if (listed_absent(s, i)) {          /* the listing says no photo: no Fsys call */
                s->next_index++;
                continue;
            }
            budget--;
            if (cb_stop(s)) break;
            r = smart_pick(s, i);
            if (r == PICK_QUEUED || r == PICK_KNOWN || r == PICK_NO_ROOM) {
                if (r == PICK_QUEUED) added++;
                if (r == PICK_NO_ROOM && !s->refused_index) s->refused_index = i;
                s->window_added = 1;
                s->miss_run = 0;
            } else {
                s->miss_run++;
            }
            s->next_index++;
            if (s->window_added && s->cfg.discover_miss_limit &&
                s->miss_run >= s->cfg.discover_miss_limit) break;
        }
        if (s->next_index >= s->scan_end ||
            (s->window_added && s->cfg.discover_miss_limit &&
             s->miss_run >= s->cfg.discover_miss_limit)) {
            /* Sweep finished, or the contiguous run ended: switch to the
             * steady forward window. */
            s->discovering = 0;
            if (!s->window_added) {
                /* Nothing in the sweep: watch from the start so the first new
                 * photo is still found. */
                s->next_index = s->cfg.first_index ? s->cfg.first_index : 1u;
            } else {
                /* The high-water mark is the stem after the last photo found,
                 * not the end of the sweep: the trailing misses must not hide
                 * the next capture ahead of the steady forward window. */
                s->next_index -= s->miss_run;
            }
            if (s->watch_index > s->next_index) s->next_index = s->watch_index;
            s->watch_index = 0;
            cb_log(s, "discovery_done", s->next_index);
        }
    } else {
        /* Steady state: probe one bounded window ahead of the last known stem.
         * Misses do not move the high-water mark, so the window does not run
         * away while the camera is idle; a delivered photo moves it like a
         * queued one, so the window never stalls on photos already sent. */
        uint32_t fwd = s->cfg.probe_forward ? s->cfg.probe_forward : 64u;
        p = s->next_index;
        stop = p + fwd;
        if (stop > 10000u) stop = 10000u;
        while (p < stop && budget) {
            budget--;
            if (cb_stop(s)) break;
            r = smart_pick(s, p);
            if (r == PICK_NO_ROOM) break;       /* the mark must not pass it */
            if (r == PICK_QUEUED || r == PICK_KNOWN) {
                if (r == PICK_QUEUED) added++;
                s->next_index = p + 1u;
                stop = s->next_index + fwd;
                if (stop > 10000u) stop = 10000u;
            }
            p++;
        }
        /* Resync behind the high-water mark around a fresh capture, so a
         * numbering reset or a re-inserted card is still caught. */
        if (added == 0u && s->cfg.probe_back && s->next_index > 1u &&
            s->last_capture_ms && (uint32_t)(now - s->last_capture_ms) < 10000u) {
            uint32_t back = s->next_index - 1u;
            uint32_t floor = (back > s->cfg.probe_back) ? back - s->cfg.probe_back : 1u;
            for (i = floor; i <= back; i++) {
                if (smart_pick(s, i) == PICK_QUEUED) added++;
            }
        }
        /* Backfill: photos the full queue refused during the first sweep lie
         * behind the forward window. Walk them from refused_index as room
         * appears, after the window has offered any new capture the free
         * slot; a missing stem (a deleted shot) only advances the walk, so no
         * gap can stall it. */
        while (s->refused_index && budget) {
            if (s->refused_index >= s->next_index) {
                s->refused_index = 0;
                break;
            }
            budget--;
            /* A refused stem passed the acked_index floor when the sweep
             * refused it. Acks since then raise that floor (an in-order
             * client that acks a newer capture passes it), and the floor
             * would skip the stem for the session; the delivered bitmap
             * still says which photos the phone has. */
            r = smart_pick_in(s, s->refused_index, 0);
            if (r == PICK_NO_ROOM) break;
            if (r == PICK_QUEUED) added++;
            s->refused_index++;
        }
    }
    s->last_scan_ms = now;
    return (int)added;
}

/* --------------------------------------------------------------- CRC step */

/* Long file loops pause regularly (see WS_YIELD_MS): start a run, then
 * count each chunk. A run is the work since the last pause. */
static void pace_start(ws_server *s) {
    s->pace_ms = cb_now(s);
    s->pace_bytes = 0;
}

static void pace(ws_server *s, uint32_t n) {
    uint32_t now = cb_now(s);
    s->pace_bytes += n;
    if ((uint32_t)(now - s->pace_ms) < WS_YIELD_MS && s->pace_bytes < WS_YIELD_BYTES) return;
    cb_yield(s);
    s->yields++;
    pace_start(s);
}

/* A long file loop stops at once when the client is gone or the adapter
 * wants to stop (OFF): checked between reads, so it costs at most one read. */
#define WS_STOPPED (-9)
static int must_stop(ws_server *s, ws_conn *c) {
    if (cb_stop(s)) return 1;
    if (c && c->gone && c->gone(c->ctx)) return 1;
    return 0;
}

/* c: the connection the CRC is computed for (its client may leave), or NULL. */
static int compute_entry_crc(ws_server *s, ws_entry *e, ws_conn *c) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    char path[WS_PATH_MAX];
    void *h = 0;
    uint32_t crc = 0xFFFFFFFFu;
    uint32_t left = e->size;
    int n;
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0) return -1;
    if (fs_open_(s, path, &h) != 0) return -2;
    pace_start(s);
    while (left) {
        uint32_t want = (left > s->io_cap) ? s->io_cap : left;
        if (must_stop(s, c)) { fs_close_(s, h); s->client_gone++; return WS_STOPPED; }
        n = fs_read_(s, h, io, want);
        if (n <= 0) { fs_close_(s, h); return -3; }
        crc = ws_crc32_update(s, crc, io, (uint32_t)n);
        left -= (uint32_t)n;
        pace(s, (uint32_t)n);
    }
    fs_close_(s, h);
    e->crc32 = crc ^ 0xFFFFFFFFu;
    e->crc_state = WS_CRC_KNOWN;
    return 0;
}

int ws_crc_step(ws_server *s) {
    uint32_t seq;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq != seq || e->done || e->crc_state != WS_CRC_PENDING) continue;
        if (compute_entry_crc(s, e, 0) != 0) {
            e->crc_state = WS_CRC_NONE;
            s->errors++;
            cb_log(s, "crc_read_failed", seq);
        } else {
            cb_log(s, "crc_ready", seq);
        }
        return 1;
    }
    return 0;
}

/* --------------------------------------------------------- power machine */

uint32_t ws_power_state(const ws_server *s) { return s->power; }

static void power_apply(ws_server *s, uint32_t state) {
    if (s->power == state) return;
    if (cb_power(s, state) != 0) {
        s->errors++;
        cb_log(s, "power_apply_failed", state);
        return;
    }
    s->power = state;
    s->last_activity_ms = cb_now(s);
    cb_log(s, "power_state", state);
}

void ws_power_on(ws_server *s) {
    power_apply(s, WS_POWER_ACTIVE);
    s->last_activity_ms = cb_now(s);
}

void ws_power_off(ws_server *s) {
    power_apply(s, WS_POWER_OFF);
}

/* Number of entries the phone still has to fetch (superseded records and
 * records already acked above the watermark excluded). */
static uint32_t count_ready(const ws_server *s) {
    uint32_t seq, n = 0;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        const ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->ready && !e->done) n++;
    }
    return n;
}

void ws_power_tick(ws_server *s, uint32_t now_ms) {
    uint32_t idle_ms = (uint32_t)(s->cfg.idle_sec ? s->cfg.idle_sec : 45u) * 1000u;
    if (s->power == WS_POWER_OFF) return;
    /* A capture or any queued file keeps the AP ACTIVE at full TX rate. */
    if ((s->last_capture_ms && (uint32_t)(now_ms - s->last_capture_ms) < 5000u) ||
        count_ready(s) > 0u) {
        power_apply(s, WS_POWER_ACTIVE);
        s->last_activity_ms = now_ms;
        return;
    }
    if (s->power == WS_POWER_ACTIVE &&
        (uint32_t)(now_ms - s->last_activity_ms) >= idle_ms) {
        power_apply(s, WS_POWER_STANDBY);
    }
}

/* ------------------------------------------------------------ HTTP layer */

typedef struct ws_buf {
    char    *p;
    uint32_t len;
    uint32_t cap;
    int      over;
} ws_buf;

static void buf_init(ws_buf *b, char *p, uint32_t cap) {
    b->p = p; b->len = 0; b->cap = cap; b->over = 0;
}

static void buf_putc(ws_buf *b, char c) {
    if (b->len + 1u >= b->cap) { b->over = 1; return; }
    b->p[b->len++] = c;
    b->p[b->len] = 0;
}

static void buf_puts(ws_buf *b, const char *s) {
    while (s && *s) buf_putc(b, *s++);
}

static void buf_putu(ws_buf *b, uint32_t v) {
    char tmp[10];
    int i = 0;
    if (!v) { buf_putc(b, '0'); return; }
    while (v && i < 10) { tmp[i++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (i) buf_putc(b, tmp[--i]);
}

static uint64_t pow10_u64(uint32_t k) {
    uint64_t p = 1u;
    while (k--) p *= 10u;
    return p;
}

/* Decimal of a 64-bit value by repeated subtraction: the core links no
 * division helper (__aeabi_uldivmod), and pending bytes can pass 4 GiB. */
static void buf_putu64(ws_buf *b, uint64_t v) {
    uint32_t k = 0, d;
    uint64_t p;
    while (k < 19u && pow10_u64(k + 1u) <= v) k++;
    for (;;) {
        p = pow10_u64(k);
        d = 0;
        while (v >= p) { v -= p; d++; }
        buf_putc(b, (char)('0' + d));
        if (k == 0u) break;
        k--;
    }
}

static void buf_puthex8(ws_buf *b, uint32_t v) {
    static const char hx[] = "0123456789abcdef";
    int i;
    for (i = 28; i >= 0; i -= 4) buf_putc(b, hx[(v >> i) & 0xFu]);
}

static int send_str(ws_conn *c, const char *s) {
    return c->send(c->ctx, s, ws_strlen(s));
}

static void log_http(ws_server *s, const char *msg, uint32_t v) {
    cb_log(s, msg, v);
}

/* Case-insensitive header lookup in the request head. Returns value start. */
static const char *header_value(const char *head, const char *name, uint32_t name_len) {
    const char *p = head;
    while (p && *p) {
        /* start of a line */
        uint32_t i;
        int match = 1;
        for (i = 0; i < name_len; i++) {
            char a = p[i], b = name[i];
            if (a >= 'A' && a <= 'Z') a = (char)(a - 'A' + 'a');
            if (b >= 'A' && b <= 'Z') b = (char)(b - 'A' + 'a');
            if (a != b) { match = 0; break; }
        }
        if (match && p[name_len] == ':') {
            const char *v = p + name_len + 1;
            while (*v == ' ' || *v == '\t') v++;
            return v;
        }
        while (*p && *p != '\n') p++;
        if (*p == '\n') p++;
    }
    return 0;
}

/* Total size of the entries the phone still has to fetch. */
static uint64_t ready_bytes(const ws_server *s) {
    uint32_t seq;
    uint64_t n = 0;
    for (seq = s->q.ack + 1u; seq <= s->q.head; seq++) {
        const ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq == seq && e->ready && !e->done) n += e->size;   /* not acked ahead */
    }
    return n;
}

static int send_status(ws_server *s, ws_conn *c) {
    char b[WS_STATUS_MAX];   /* the widest body is checked (status_widest_has_margin) */
    ws_buf o;
    ws_buf *w = &o;
    buf_init(w, b, sizeof(b));
    buf_puts(w, "{\"camera_id\":\"");
    buf_puthex8(w, s->cfg.camera_id);
    buf_puts(w, "\",\"fw\":\"");
    buf_puts(w, s->fw);
    buf_puts(w, "\",\"queue_len\":");
    buf_putu(w, ws_queue_pending(s));
    buf_puts(w, ",\"queue_head\":");
    buf_putu(w, s->q.head);
    buf_puts(w, ",\"ack\":");
    buf_putu(w, s->q.ack);
    buf_puts(w, ",\"power_state\":");
    buf_putu(w, s->power);
    buf_puts(w, ",\"ap_chanspec\":");
    buf_putu(w, s->cfg.channel);
    buf_puts(w, ",\"ap_width\":");
    buf_putu(w, s->cfg.width);
    buf_puts(w, ",\"captures\":");
    buf_putu(w, s->capture_count);
    buf_puts(w, ",\"next_index\":");
    buf_putu(w, s->next_index);
    buf_puts(w, ",\"discovering\":");
    buf_putu(w, s->discovering);
    buf_puts(w, ",\"dcim_dir\":\"");          /* additive: the folder actually watched */
    buf_puts(w, s->cfg.dcim_dir);
    buf_puts(w, "\",\"sweep_lo\":");
    buf_putu(w, s->cfg.first_index);
    buf_puts(w, ",\"sweep_hi\":");
    buf_putu(w, s->scan_end);
    buf_puts(w, ",\"listed_hi\":");
    buf_putu(w, s->present_hi);
    buf_puts(w, ",\"files_served\":");
    buf_putu(w, s->files_served);
    buf_puts(w, ",\"errors\":");
    buf_putu(w, s->errors);
    buf_puts(w, ",\"uptime_ms\":");
    buf_putu(w, (uint32_t)(cb_now(s) - s->start_ms));
    /* Additive fields for a progress bar: queue_len counts superseded .JPG
     * records too (a RAW+JPG shot can read 2); queue_ready does not. */
    buf_puts(w, ",\"queue_ready\":");
    buf_putu(w, count_ready(s));
    buf_puts(w, ",\"bytes_pending\":");
    buf_putu64(w, ready_bytes(s));
    buf_puts(w, ",\"previews_served\":");      /* additive: 200 answers on /preview */
    buf_putu(w, s->previews_served);
    buf_puts(w, ",\"ap_up\":");             /* additive: AP state as the adapter sees it */
    buf_putu(w, s->ap_up);
    buf_puts(w, ",\"ap_rc\":");             /* last ap.sh exit code, 124 = timed out */
    buf_putu(w, s->ap_rc);
    buf_puts(w, ",\"standby_deep\":");
    buf_putu(w, s->standby_deep);
    buf_puts(w, ",\"weak_passphrase\":");
    buf_putu(w, s->weak_passphrase);
    buf_puts(w, ",\"ap_health\":");
    buf_putu(w, s->ap_health);
    buf_puts(w, ",\"last_ap_action\":\"");
    buf_puts(w, s->last_ap_action ? s->last_ap_action : "");
    buf_puts(w, "\",\"last_ap_ms\":");
    buf_putu(w, s->last_ap_ms);
    buf_puts(w, ",\"worker_beat_ms\":");
    buf_putu(w, s->worker_beat_ms);
    buf_puts(w, ",\"worker_policy\":");        /* additive: 0 = SCHED_OTHER */
    buf_putu(w, s->worker_policy);
    buf_puts(w, ",\"worker_policy_was\":");
    buf_putu(w, s->worker_policy_was);
    buf_puts(w, ",\"worker_prio_was\":");
    buf_putu(w, s->worker_prio_was);
    buf_puts(w, ",\"client_gone\":");
    buf_putu(w, s->client_gone);
    /* Additive: acks are per file, so a client may download out of order.
     * acked_ahead records sit above the watermark and still hold ring slots;
     * ring_free is what the scan can queue before the oldest pending record
     * is acked. */
    buf_puts(w, ",\"ack_mode\":\"per_file\",\"acked_ahead\":");
    buf_putu(w, ws_queue_acked_ahead(s));
    buf_puts(w, ",\"ring_free\":");
    buf_putu(w, WS_QUEUE_CAP - ws_queue_pending(s));
    /* Additive, transfer timing since ON (see ws_server): rates are
     * xfer_kib / xfer_read_ms and so on; reads give the cost per Fsys call. */
    buf_puts(w, ",\"xfer_kib\":");
    buf_putu(w, (uint32_t)(s->xfer_bytes >> 10));
    buf_puts(w, ",\"xfer_read_ms\":");
    buf_putu(w, s->xfer_read_ms);
    buf_puts(w, ",\"xfer_crc_ms\":");
    buf_putu(w, s->xfer_crc_ms);
    buf_puts(w, ",\"xfer_send_ms\":");
    buf_putu(w, s->xfer_send_ms);
    buf_puts(w, ",\"xfer_reads\":");
    buf_putu(w, s->xfer_reads);
    buf_puts(w, ",\"xfer_read_max_ms\":");
    buf_putu(w, s->xfer_read_max_ms);
    buf_puts(w, ",\"xfer_skip_ms\":");
    buf_putu(w, s->xfer_skip_ms);
    buf_puts(w, ",\"xfer_precrc_ms\":");
    buf_putu(w, s->xfer_precrc_ms);
    buf_puts(w, ",\"tcp_sndbuf\":");
    buf_putu(w, s->tcp_sndbuf);
    buf_puts(w, "}");
    if (w->over) return -1;
    if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
        return -1;
    {
        char lenbuf[12];
        ws_buf lb;
        buf_init(&lb, lenbuf, sizeof(lenbuf));
        buf_putu(&lb, w->len);
        if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
    }
    if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
    return c->send(c->ctx, b, w->len);
}

static int send_manifest(ws_server *s, ws_conn *c, uint32_t since) {
    uint32_t seq, len = 0;
    char b[4096];
    ws_buf o;
    ws_buf *w = &o;
    buf_init(w, b, sizeof(b));
    buf_puts(w, "{\"since\":");
    buf_putu(w, since);
    buf_puts(w, ",\"head\":");
    buf_putu(w, s->q.head);
    buf_puts(w, ",\"files\":[");
    for (seq = (since > s->q.ack ? since : s->q.ack) + 1u; seq <= s->q.head; seq++) {
        ws_entry *e = &s->q.slot[ws_slot_of(s, seq)];
        if (e->seq != seq) continue;
        if (!e->ready || e->done) continue;      /* superseded, or acked ahead of the watermark */
        if (len++) buf_putc(w, ',');
        buf_puts(w, "{\"seq_id\":");
        buf_putu(w, e->seq);
        buf_puts(w, ",\"name\":\"");
        buf_puts(w, e->name);
        buf_puts(w, "\",\"ext\":\"");
        buf_puts(w, ws_ext_suffix(e->ext));
        buf_puts(w, "\",\"size\":");
        buf_putu(w, e->size);
        buf_puts(w, ",\"mtime\":");
        buf_putu(w, e->mtime);
        buf_puts(w, ",\"crc32\":");
        if (e->crc_state == WS_CRC_KNOWN) {
            buf_puts(w, "\"");
            buf_puthex8(w, e->crc32);
            buf_puts(w, "\"");
        } else {
            buf_puts(w, "null");
        }
        buf_putc(w, '}');
        if (w->len > sizeof(b) - 256u) break;   /* bounded page */
    }
    buf_puts(w, "]}");
    if (w->over) return -1;
    if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
        return -1;
    {
        char lenbuf[12];
        ws_buf lb;
        buf_init(&lb, lenbuf, sizeof(lenbuf));
        buf_putu(&lb, w->len);
        if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
    }
    if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
    return c->send(c->ctx, b, w->len);
}

static int send_error(ws_conn *c, uint32_t code, const char *reason, const char *body) {
    char head[192];
    ws_buf b;
    buf_init(&b, head, sizeof(head));
    buf_puts(&b, "HTTP/1.1 ");
    buf_putu(&b, code);
    buf_putc(&b, ' ');
    buf_puts(&b, reason);
    buf_puts(&b, "\r\nContent-Type: application/json\r\nContent-Length: ");
    buf_putu(&b, ws_strlen(body));
    buf_puts(&b, "\r\nConnection: close\r\n\r\n");
    if (b.over) return -1;
    if (c->send(c->ctx, head, b.len) != 0) return -1;
    return c->send(c->ctx, body, ws_strlen(body));
}

static uint32_t now_ms(const ws_server *s) {
    return cb_now(s);
}

/* Read and drop `count` bytes (Fsys has no qualified seek). When `crc` is
 * not NULL the dropped bytes go into the running CRC, so a resumed transfer
 * reads its prefix once, for both the skip and the CRC. */
static int skip_bytes(ws_server *s, ws_conn *c, void *h, uint32_t count, uint32_t *crc) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    while (count) {
        uint32_t want = (count > s->io_cap) ? s->io_cap : count;
        int n;
        if (must_stop(s, c)) { s->client_gone++; return WS_STOPPED; }
        n = fs_read_(s, h, io, want);
        if (n <= 0) return -1;
        if (crc) *crc = ws_crc32_update(s, *crc, io, (uint32_t)n);
        count -= (uint32_t)n;
        pace(s, (uint32_t)n);
    }
    return 0;
}

static int serve_file(ws_server *s, ws_conn *c, uint32_t seq,
                      uint8_t have_range, uint32_t range_start, uint32_t range_end,
                      uint8_t have_end) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    int32_t idx = ws_queue_find(s, seq);
    ws_entry *e;
    char path[WS_PATH_MAX];
    void *h = 0;
    char head[512];
    ws_buf b;
    uint32_t start, end, total;
    int n;

    if (idx < 0) return send_error(c, 404, "Not Found", "{\"error\":\"unknown_seq\"}");
    e = &s->q.slot[(uint32_t)idx];
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0) {
        return send_error(c, 500, "Internal Server Error", "{\"error\":\"path\"}");
    }
    if (e->crc_state != WS_CRC_KNOWN) {
        uint32_t sz = 0, mt = 0;
        if (fs_stat_(s, path, &sz, &mt) == 0 && sz >= ws_min_size_for(s, e->ext)) {
            e->size = sz;
            e->mtime = mt;
        }
    }
    total = e->size;
    start = 0;
    end = total;
    /* RFC 7233 2.1: a last-byte-pos below the first-byte-pos makes the range
     * invalid, and an invalid Range is ignored: 200 with the whole file. */
    if (have_range && have_end && range_end < range_start) have_range = 0;
    if (have_range) {
        if (range_start >= total) {
            char hdr[256];
            ws_buf rb;
            buf_init(&rb, hdr, sizeof(hdr));
            buf_puts(&rb, "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */");
            buf_putu(&rb, total);
            buf_puts(&rb, "\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            return c->send(c->ctx, hdr, rb.len);
        }
        start = range_start;
        /* A last-byte-pos at or past the last byte means the rest of the
         * file (RFC 7233 2.1). total >= 1 here, and nothing is added to
         * range_end, so 4294967295 cannot wrap. */
        if (have_end && range_end < total - 1u) end = range_end + 1u;
    }
    pace_start(s);
    if (fs_open_(s, path, &h) != 0) {
        s->errors++;
        log_http(s, "serve_open_fail", seq);
        return send_error(c, 503, "Service Unavailable", "{\"error\":\"open_failed\"}");
    }
    {
        /* CRC not known yet: compute it in this same pass, over the skipped
         * prefix and the streamed bytes, when the stream reaches the end of
         * the file (a whole file or a resume). X-CRC32 then says pending; a
         * client reads the CRC from /manifest afterwards, and /ack checks it.
         * A bounded range that stops earlier leaves the CRC pending. */
        uint8_t stream_crc = (end == total && e->crc_state != WS_CRC_KNOWN) ? 1u : 0u;
        uint32_t crc_acc = 0xFFFFFFFFu;
        uint32_t t0 = cb_now(s);
        uint32_t read_ms = 0u, crc_ms = 0u, send_ms = 0u;

        buf_init(&b, head, sizeof(head));
        buf_puts(&b, have_range ? "HTTP/1.1 206 Partial Content\r\n" : "HTTP/1.1 200 OK\r\n");
        buf_puts(&b, "Content-Type: ");
        buf_puts(&b, (e->ext == WS_EXT_ARW) ? "image/x-sony-arw" : "image/jpeg");
        buf_puts(&b, "\r\nContent-Length: ");
        buf_putu(&b, end - start);
        buf_puts(&b, "\r\nAccept-Ranges: bytes\r\nX-File-Size: ");
        buf_putu(&b, total);
        buf_puts(&b, "\r\nX-CRC32: ");
        if (e->crc_state == WS_CRC_KNOWN) buf_puthex8(&b, e->crc32);
        else buf_puts(&b, "pending");
        buf_puts(&b, "\r\nX-File-Name: ");
        buf_puts(&b, e->name);
        buf_puts(&b, "\r\nX-WS-Protocol: 1\r\n");
        if (have_range) {
            buf_puts(&b, "Content-Range: bytes ");
            buf_putu(&b, start);
            buf_putc(&b, '-');
            buf_putu(&b, end - 1u);
            buf_putc(&b, '/');
            buf_putu(&b, total);
            buf_puts(&b, "\r\n");
        }
        buf_puts(&b, "Connection: close\r\n\r\n");
        if (b.over || c->send(c->ctx, head, b.len) != 0) {
            fs_close_(s, h);
            return -1;
        }
        if (start) {
            uint32_t k0 = now_ms(s);
            int rc = skip_bytes(s, c, h, start, stream_crc ? &crc_acc : 0);
            s->xfer_skip_ms += now_ms(s) - k0;
            if (rc != 0) {
                fs_close_(s, h);
                if (rc == WS_STOPPED) log_http(s, "client_gone", seq);
                else s->errors++;
                return -1;
            }
        }
        {
            uint32_t left = end - start;
            while (left) {
                uint32_t want = (left > s->io_cap) ? s->io_cap : left;
                uint32_t p0 = cb_now(s);
                if (must_stop(s, c)) {
                    fs_close_(s, h);
                    s->client_gone++;
                    log_http(s, "client_gone", seq);
                    return -1;
                }
                n = fs_read_(s, h, io, want);
                {
                    uint32_t p1 = cb_now(s);
                    read_ms += (uint32_t)(p1 - p0);
                    s->xfer_read_ms += (uint32_t)(p1 - p0);
                    if ((uint32_t)(p1 - p0) > s->xfer_read_max_ms) s->xfer_read_max_ms = (uint32_t)(p1 - p0);
                    p0 = p1;
                }
                s->xfer_reads++;
                if (n <= 0) { fs_close_(s, h); s->errors++; return -1; }
                if (stream_crc) crc_acc = ws_crc32_update(s, crc_acc, io, (uint32_t)n);
                {
                    uint32_t p1 = cb_now(s);
                    crc_ms += (uint32_t)(p1 - p0);
                    s->xfer_crc_ms += (uint32_t)(p1 - p0);
                    p0 = p1;
                }
                if (c->send(c->ctx, io, (uint32_t)n) != 0) {
                    s->xfer_send_ms += now_ms(s) - p0;
                    fs_close_(s, h);
                    return -1;
                }
                {
                    uint32_t p1 = cb_now(s);
                    send_ms += (uint32_t)(p1 - p0);
                    s->xfer_send_ms += (uint32_t)(p1 - p0);
                }
                s->bytes_sent += (uint32_t)n;
                s->xfer_bytes += (uint32_t)n;
                left -= (uint32_t)n;
                pace(s, (uint32_t)n);
            }
        }
        fs_close_(s, h);
        if (stream_crc) {
            e->crc32 = crc_acc ^ 0xFFFFFFFFu;
            e->crc_state = WS_CRC_KNOWN;
            s->events++;
        }
        s->files_served++;
        s->last_activity_ms = cb_now(s);
        log_http(s, "file_served", seq);
        log_http(s, "serve_read_ms", read_ms);
        log_http(s, "serve_crc_ms", crc_ms);
        log_http(s, "serve_send_ms", send_ms);
        log_http(s, "serve_ms", (uint32_t)(s->last_activity_ms - t0));
    }
    return 0;
}

/* ------------------------------------------------------------- preview */
/* Read-only walk of the TIFF structure Sony's .ARW uses. Everything is read
 * from a buffer of the file's first bytes; offsets come from the file and are
 * checked against both the buffer and the file size before use. */

static uint32_t tiff_u16(const uint8_t *p, int be) {
    return be ? (((uint32_t)p[0] << 8) | p[1]) : ((uint32_t)p[0] | ((uint32_t)p[1] << 8));
}

static uint32_t tiff_u32(const uint8_t *p, int be) {
    if (!be) return get_le32(p);
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

/* Value of a one-element SHORT or LONG entry; 0 when the entry has another shape. */
static int tiff_scalar(const uint8_t *entry, int be, uint32_t *out) {
    uint32_t type = tiff_u16(entry + 2, be);
    if (tiff_u32(entry + 4, be) != 1u) return 0;
    if (type == 3u) { *out = tiff_u16(entry + 8, be); return 1; }
    if (type == 4u) { *out = tiff_u32(entry + 8, be); return 1; }
    return 0;
}

static void push_ifd(uint32_t *todo, uint32_t *ntodo, uint32_t off) {
    if (off && *ntodo < WS_PREVIEW_IFDS) todo[(*ntodo)++] = off;
}

/* Keep the first structural error; it is reported only if no pair is valid. */
static void first_error(int *err, int rc) {
    if (*err == WS_PV_NONE) *err = rc;
}

static int preview_pair_check(uint32_t off, uint32_t len, uint32_t file_size) {
    if (len < WS_PREVIEW_MIN) return WS_PV_NONE;
    if (len > WS_PREVIEW_MAX) return WS_PV_TOO_LARGE;
    if (off < 8u || off > file_size || len > file_size - off) return WS_PV_OUT_OF_RANGE;
    return WS_PV_OK;
}

int ws_preview_find(const uint8_t *head, uint32_t head_len, uint32_t file_size,
                    ws_preview_loc *out) {
    uint32_t todo[WS_PREVIEW_IFDS], seen[WS_PREVIEW_IFDS];
    uint32_t ntodo = 0, nseen = 0, k;
    uint32_t best_off = 0, best_len = 0, best_ifd = 0;
    int be, err = WS_PV_NONE;

    if (!head || !out) return WS_PV_NOT_TIFF;
    if (head_len > file_size) head_len = file_size;
    if (head_len > WS_PREVIEW_HEAD) head_len = WS_PREVIEW_HEAD;   /* keeps every offset below 64 KiB */
    if (head_len < 8u) return WS_PV_NOT_TIFF;
    if (head[0] == 'I' && head[1] == 'I') be = 0;
    else if (head[0] == 'M' && head[1] == 'M') be = 1;
    else return WS_PV_NOT_TIFF;
    if (tiff_u16(head + 2, be) != 42u) return WS_PV_NOT_TIFF;
    push_ifd(todo, &ntodo, tiff_u32(head + 4, be));
    if (!ntodo) return WS_PV_BAD_IFD;

    while (ntodo && nseen < WS_PREVIEW_IFDS) {
        uint32_t off = todo[--ntodo], n, end, i, jpeg_off = 0, jpeg_len = 0;
        int have_off = 0, have_len = 0, revisit = 0, rc;
        for (k = 0; k < nseen; k++)
            if (seen[k] == off) revisit = 1;
        if (revisit) {
            first_error(&err, WS_PV_LOOP);
            continue;
        }
        seen[nseen++] = off;
        if (off < 8u || off > file_size - 2u) {
            first_error(&err, WS_PV_BAD_IFD);
            continue;
        }
        if (off > head_len - 2u) continue;          /* past the buffer: not read */
        n = tiff_u16(head + off, be);
        if (n > WS_PREVIEW_ENTRIES) {
            first_error(&err, WS_PV_TOO_MANY);
            continue;
        }
        end = off + 2u + n * 12u;                   /* off < 64 KiB, n <= 256: no wrap */
        if (end + 4u > file_size) {
            first_error(&err, WS_PV_BAD_IFD);
            continue;
        }
        if (end + 4u > head_len) continue;          /* entries past the buffer */
        for (i = 0; i < n; i++) {
            const uint8_t *e = head + off + 2u + i * 12u;
            uint32_t tag = tiff_u16(e, be), v;
            if (tag == 0x0201u && tiff_scalar(e, be, &v)) {
                jpeg_off = v;
                have_off = 1;
            } else if (tag == 0x0202u && tiff_scalar(e, be, &v)) {
                jpeg_len = v;
                have_len = 1;
            } else if (tag == 0x014Au) {            /* SubIFDs: LONG or IFD offsets */
                uint32_t type = tiff_u16(e + 2, be), count = tiff_u32(e + 4, be);
                uint32_t arr = tiff_u32(e + 8, be);
                if (type != 4u && type != 13u) continue;
                if (count == 1u) {
                    push_ifd(todo, &ntodo, arr);
                    continue;
                }
                for (k = 0; k < count && k < WS_PREVIEW_IFDS; k++) {
                    if (arr > head_len || head_len - arr < 4u * (k + 1u)) break;
                    push_ifd(todo, &ntodo, tiff_u32(head + arr + 4u * k, be));
                }
            }
        }
        push_ifd(todo, &ntodo, tiff_u32(head + end, be));     /* next IFD in the chain */
        if (!have_off || !have_len) continue;
        rc = preview_pair_check(jpeg_off, jpeg_len, file_size);
        if (rc != WS_PV_OK) {
            first_error(&err, rc);              /* WS_PV_NONE leaves err as it is */
            continue;
        }
        if (nseen == 1u) {                          /* IFD0: Sony's preview slot wins */
            out->offset = jpeg_off;
            out->length = jpeg_len;
            out->ifd = off;
            return WS_PV_OK;
        }
        if (jpeg_len > best_len) {
            best_off = jpeg_off;
            best_len = jpeg_len;
            best_ifd = off;
        }
    }
    if (!best_len) return err;
    out->offset = best_off;
    out->length = best_len;
    out->ifd = best_ifd;
    return WS_PV_OK;
}

/* Error name for a WS_PV_* code. A walk over one string literal, not a
 * switch: a switch compiles to a TBB jump table, and the SMOD packer
 * relocates any word of a .text data region that falls in a library range
 * (one such table did, which would have corrupted it at load time). */
static const char *preview_error_name(int rc) {
    const char *p = "no_preview\0not_tiff\0bad_ifd\0ifd_too_many_entries\0"
                    "ifd_loop\0preview_out_of_range\0preview_too_large";
    uint32_t n = (rc < WS_PV_TOO_LARGE || rc > WS_PV_NONE) ? 6u : (uint32_t)(-rc - 1);
    while (n--) p += ws_strlen(p) + 1u;
    return p;
}

static int send_preview_error(ws_conn *c, int rc) {
    char body[48];
    ws_buf b;
    buf_init(&b, body, sizeof(body));
    buf_puts(&b, "{\"error\":\"");
    buf_puts(&b, preview_error_name(rc));
    buf_puts(&b, "\"}");
    if (rc == WS_PV_NONE) return send_error(c, 404, "Not Found", body);
    return send_error(c, 422, "Unprocessable Entity", body);
}

/* GET /preview/<seq>: one open, one forward pass (Fsys has no qualified seek):
 * read up to WS_PREVIEW_HEAD bytes, locate the JPEG, skip to it, check its SOI
 * marker, then stream exactly its length. Nothing is sent before the checks
 * pass, so every refusal is a clean JSON error. */
static int serve_preview(ws_server *s, ws_conn *c, uint32_t seq) {
    uint8_t *io = WS_ONCE(s->io);       /* read once: see cb_now() */
    int32_t idx = ws_queue_find(s, seq);
    ws_entry *e;
    char path[WS_PATH_MAX];
    char head[384];
    ws_buf b;
    void *h = 0;
    ws_preview_loc loc;
    uint32_t size, st_size = 0, st_mtime = 0, want, got = 0, buffered, left, i;
    int n, rc;

    if (idx < 0) return send_error(c, 404, "Not Found", "{\"error\":\"unknown_seq\"}");
    e = &s->q.slot[(uint32_t)idx];
    if (e->ext != WS_EXT_ARW) return send_error(c, 404, "Not Found", "{\"error\":\"not_arw\"}");
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0)
        return send_error(c, 500, "Internal Server Error", "{\"error\":\"path\"}");
    size = e->size;
    if (fs_stat_(s, path, &st_size, &st_mtime) == 0) size = st_size;   /* bounds every offset */
    pace_start(s);
    if (fs_open_(s, path, &h) != 0) {
        s->errors++;
        log_http(s, "preview_open_fail", seq);
        return send_error(c, 503, "Service Unavailable", "{\"error\":\"open_failed\"}");
    }
    want = size;
    if (want > s->io_cap) want = s->io_cap;
    if (want > WS_PREVIEW_HEAD) want = WS_PREVIEW_HEAD;
    while (got < want) {
        n = fs_read_(s, h, io + got, want - got);
        if (n < 0) goto read_failed;
        if (n == 0) {                       /* shorter than Stat said: trust the bytes */
            size = got;
            break;
        }
        got += (uint32_t)n;
    }
    rc = ws_preview_find(io, got, size, &loc);
    if (rc != WS_PV_OK) {
        fs_close_(s, h);
        log_http(s, "preview_refused", (uint32_t)(-rc));
        return send_preview_error(c, rc);
    }
    /* Bring the first bytes of the JPEG to the start of the buffer. */
    if (loc.offset >= got) {
        if (loc.offset > got && skip_bytes(s, c, h, loc.offset - got, 0) != 0) goto read_failed;
        buffered = 0;
    } else {
        buffered = got - loc.offset;
        if (buffered > loc.length) buffered = loc.length;
        for (i = 0; i < buffered; i++) io[i] = io[loc.offset + i];   /* moves down: no overlap hazard */
    }
    while (buffered < 2u) {                 /* loc.length >= WS_PREVIEW_MIN */
        uint32_t room = s->io_cap - buffered;
        if (room > loc.length - buffered) room = loc.length - buffered;
        n = fs_read_(s, h, io + buffered, room);
        if (n <= 0) goto read_failed;
        buffered += (uint32_t)n;
    }
    if (io[0] != 0xFFu || io[1] != 0xD8u) {
        fs_close_(s, h);
        log_http(s, "preview_refused", 8u);
        return send_error(c, 422, "Unprocessable Entity", "{\"error\":\"preview_not_jpeg\"}");
    }
    buf_init(&b, head, sizeof(head));
    buf_puts(&b, "HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: ");
    buf_putu(&b, loc.length);
    buf_puts(&b, "\r\nX-File-Name: ");
    buf_puts(&b, e->name);
    buf_puts(&b, "\r\nX-Preview-Offset: ");
    buf_putu(&b, loc.offset);
    buf_puts(&b, "\r\nX-WS-Protocol: 1\r\nConnection: close\r\n\r\n");
    if (b.over || c->send(c->ctx, head, b.len) != 0 || c->send(c->ctx, io, buffered) != 0) {
        fs_close_(s, h);
        return -1;
    }
    left = loc.length - buffered;
    while (left) {
        if (must_stop(s, c)) { fs_close_(s, h); s->client_gone++; return -1; }
        want = (left > s->io_cap) ? s->io_cap : left;
        n = fs_read_(s, h, io, want);
        if (n <= 0) {                       /* headers are out: only the close can signal it */
            fs_close_(s, h);
            s->errors++;
            return -1;
        }
        if (c->send(c->ctx, io, (uint32_t)n) != 0) {
            fs_close_(s, h);
            return -1;
        }
        left -= (uint32_t)n;
    }
    fs_close_(s, h);
    s->bytes_sent += loc.length;
    s->previews_served++;
    s->last_activity_ms = cb_now(s);
    log_http(s, "preview_served", seq);
    return 0;

read_failed:
    fs_close_(s, h);
    s->errors++;
    log_http(s, "preview_read_fail", seq);
    return send_error(c, 503, "Service Unavailable", "{\"error\":\"read_failed\"}");
}

/* 1 when the file on the card no longer has the size the queue holds: it
 * grew after it was queued or served (the camera was still writing it). The
 * record takes the new size and drops its CRC, so the next /file sends the
 * whole photo. A failed stat changes nothing. */
static int entry_resync(ws_server *s, ws_entry *e) {
    char path[WS_PATH_MAX];
    uint32_t sz = 0, mt = 0;
    if (ws_build_path(&s->cfg, e->index, e->ext, path) != 0) return 0;
    if (fs_stat_(s, path, &sz, &mt) != 0 || sz == e->size) return 0;   /* read once (state zeroed at ON) */
    e->size = sz;
    e->mtime = mt;
    e->crc_state = WS_CRC_PENDING;
    e->crc32 = 0;
    s->events++;
    return 1;
}

static int handle_ack(ws_server *s, ws_conn *c, uint32_t seq, const char *body, uint32_t body_len) {
    int32_t idx;
    ws_entry *e;
    uint32_t want_crc = 0, want_size = 0;
    int has_crc = 0, has_size = 0;
    char out[96];
    ws_buf b;
    if (body && body_len) {
        const char *p = body;
        /* Minimal key scan: {"crc32":"1a2b3c4d","size":12345} */
        while ((p = find_key(p, body + body_len, "crc32", 5)) != 0) {
            uint32_t v = 0;
            int i;
            for (i = 0; i < 8 && p[i]; i++) {
                char ch = p[i];
                v <<= 4;
                if (ch >= '0' && ch <= '9') v |= (uint32_t)(ch - '0');
                else if (ch >= 'a' && ch <= 'f') v |= (uint32_t)(ch - 'a' + 10);
                else if (ch >= 'A' && ch <= 'F') v |= (uint32_t)(ch - 'A' + 10);
                else break;
            }
            if (i) { want_crc = v; has_crc = 1; }
            break;
        }
        p = body;
        while ((p = find_key(p, body + body_len, "size", 4)) != 0) {
            if (ws_parse_u32(p, &want_size) == 0) { has_size = 1; }
            break;
        }
    }
    idx = ws_queue_find(s, seq);
    if (idx < 0) {
        /* An acknowledgement is idempotent: repeating it after the watermark
         * moved, or for a record already acked ahead of the watermark, reports
         * the same success without touching the queue. */
        const ws_entry *ahead = &s->q.slot[ws_slot_of(s, seq)];
        if (seq != 0u && seq <= s->q.head &&
            (seq <= s->q.ack || (ahead->seq == seq && ahead->done))) {
            /* Per-file acks never pass a pending record, so a passed one was
             * acked or superseded. Kept for a record passed without its own
             * ack by an older build: if the ring still holds it and the body
             * matches, the phone does have this photo: record it, so an
             * OFF/ON does not send it again. The answer is unchanged. */
            const ws_entry *old = &s->q.slot[ws_slot_of(s, seq)];
            if (old->seq == seq && old->ready && (!has_size || want_size == old->size) &&
                (!has_crc || old->crc_state != WS_CRC_KNOWN || want_crc == old->crc32))
                delivered_set(s, old->index);
            buf_init(&b, out, sizeof(out));
            buf_puts(&b, "{\"acked\":true,\"ack\":");
            buf_putu(&b, s->q.ack);
            buf_puts(&b, ",\"head\":");
            buf_putu(&b, s->q.head);
            buf_puts(&b, ",\"duplicate\":true}");
            if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
                return -1;
            {
                char lenbuf[12];
                ws_buf lb;
                buf_init(&lb, lenbuf, sizeof(lenbuf));
                buf_putu(&lb, b.len);
                if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
            }
            if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
            return c->send(c->ctx, out, b.len);
        }
        return send_error(c, 404, "Not Found", "{\"error\":\"unknown_seq\"}");
    }
    e = &s->q.slot[(uint32_t)idx];
    /* The size and CRC the client checked are those of the copy it was
     * served. If the file has changed since, that copy is truncated: refuse,
     * whatever the body says. */
    if (entry_resync(s, e)) {
        log_http(s, "ack_file_changed", seq);
        return send_error(c, 409, "Conflict", "{\"error\":\"file_changed\"}");
    }
    if (has_size && want_size != e->size)
        return send_error(c, 409, "Conflict", "{\"error\":\"size_mismatch\"}");
    /* The CRC is known after any /file stream that reached the end of the
     * file. A client that only fetched bounded ranges acks before it is:
     * compute it now (one read of the file) so a mismatch is still caught. */
    if (has_crc && e->crc_state != WS_CRC_KNOWN) {
        uint32_t c0 = now_ms(s);
        int rc = compute_entry_crc(s, e, c);
        s->xfer_precrc_ms += now_ms(s) - c0;
        if (rc == WS_STOPPED) { log_http(s, "client_gone", seq); return -1; }
        if (rc != 0) {
            e->crc_state = WS_CRC_PENDING;
            s->errors++;
            log_http(s, "ack_crc_fail", seq);
            return send_error(c, 503, "Service Unavailable", "{\"error\":\"read_failed\"}");
        }
    }
    if (has_crc && e->crc_state == WS_CRC_KNOWN && want_crc != e->crc32)
        return send_error(c, 409, "Conflict", "{\"error\":\"crc_mismatch\"}");
    ws_queue_ack(s, seq);
    buf_init(&b, out, sizeof(out));
    buf_puts(&b, "{\"acked\":true,\"ack\":");
    buf_putu(&b, s->q.ack);
    buf_puts(&b, ",\"head\":");
    buf_putu(&b, s->q.head);
    buf_puts(&b, "}");
    if (b.over) return -1;
    if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
        return -1;
    {
        char lenbuf[12];
        ws_buf lb;
        buf_init(&lb, lenbuf, sizeof(lenbuf));
        buf_putu(&lb, b.len);
        if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
    }
    if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
    log_http(s, "acked", seq);
    return c->send(c->ctx, out, b.len);
}

static const char *find_key(const char *from, const char *end, const char *key, uint32_t key_len) {
    const char *p = from;
    while (p && p < end) {
        if (ws_strneq(p, key, key_len) && p + key_len < end) {
            const char *q = p + key_len;
            while (q < end && (*q == ' ' || *q == ':' || *q == '=' || *q == '"' || *q == '\t')) q++;
            return q;
        }
        p++;
    }
    return 0;
}

static void parse_range(const char *v, uint8_t *have, uint32_t *start,
                        uint8_t *have_end, uint32_t *end) {
    *have = 0; *have_end = 0; *start = 0; *end = 0;
    if (!v) return;
    while (*v == ' ') v++;
    if (!ws_strneq(v, "bytes=", 6)) return;
    v += 6;
    if (ws_parse_u32(v, start) != 0) return;
    while (*v && *v != '-') v++;
    if (*v != '-') return;
    *have = 1;
    v++;
    if (*v >= '0' && *v <= '9') {
        if (ws_parse_u32(v, end) == 0) *have_end = 1;
    }
}

static int wait_event(ws_server *s, ws_conn *c, uint32_t since) {
    uint32_t waited = 0;
    uint32_t start_head = s->q.head;
    uint32_t start_events = s->events;
    int woke = 0;
    while (waited < WS_EVENT_TIMEOUT_MS) {
        int r = c->wait ? c->wait(c->ctx, WS_EVENT_SLICE_MS) : 0;
        if (r < 0) return -1;
        if (cb_stop(s))
            return send_error(c, 503, "Service Unavailable", "{\"error\":\"stopping\"}");
        if (c->idle) c->idle(c->ctx);
        waited += WS_EVENT_SLICE_MS;
        if (s->q.head != start_head || s->events != start_events) { woke = 1; break; }
    }
    {
        char out[96];
        ws_buf b;
        buf_init(&b, out, sizeof(out));
        buf_puts(&b, "{\"head\":");
        buf_putu(&b, s->q.head);
        buf_puts(&b, ",\"since\":");
        buf_putu(&b, since);
        buf_puts(&b, ",\"pending\":");
        buf_putu(&b, ws_queue_pending(s));
        buf_puts(&b, ",\"woke\":");
        buf_puts(&b, woke ? "true" : "false");
        buf_puts(&b, "}");
        if (b.over) return -1;
        if (send_str(c, "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nContent-Length: ") != 0)
            return -1;
        {
            char lenbuf[12];
            ws_buf lb;
            buf_init(&lb, lenbuf, sizeof(lenbuf));
            buf_putu(&lb, b.len);
            if (lb.over || c->send(c->ctx, lenbuf, lb.len) != 0) return -1;
        }
        if (send_str(c, "\r\nConnection: close\r\n\r\n") != 0) return -1;
        return c->send(c->ctx, out, b.len);
    }
}

/* One log line per request before it is served, "req <route> <seq>" with
 * the Range start as the value, and one after, "req_end <rc>" with the time
 * taken in ms: a crash then names the request in flight. */
static void log_req(ws_server *s, const char *target, uint32_t range_start) {
    char m[WS_LOG_MSG];
    ws_buf b;
    uint32_t seq = 0;
    const char *route = "other";
    if (ws_strneq(target, "/file/", 6)) { route = "file"; (void)ws_parse_u32(target + 6, &seq); }
    else if (ws_strneq(target, "/ack/", 5)) { route = "ack"; (void)ws_parse_u32(target + 5, &seq); }
    else if (ws_strneq(target, "/preview/", 9)) { route = "preview"; (void)ws_parse_u32(target + 9, &seq); }
    else if (ws_strneq(target, "/status", 7)) route = "status";
    else if (ws_strneq(target, "/events", 7)) route = "events";
    else if (ws_strneq(target, "/manifest", 9)) route = "manifest";
    else if (ws_strneq(target, "/network", 8)) route = "network";
    buf_init(&b, m, sizeof(m));
    buf_puts(&b, "req ");
    buf_puts(&b, route);
    buf_putc(&b, ' ');
    buf_putu(&b, seq);
    log_http(s, m, range_start);
}

static void log_req_end(ws_server *s, int rc, uint32_t ms) {
    char m[WS_LOG_MSG];
    ws_buf b;
    buf_init(&b, m, sizeof(m));
    buf_puts(&b, "req_end ");
    if (rc < 0) { buf_putc(&b, '-'); buf_putu(&b, (uint32_t)(-rc)); }
    else buf_putu(&b, (uint32_t)rc);
    log_http(s, m, ms);
}

static int http_serve_one(ws_server *s, ws_conn *c);

static uint32_t req_now(const ws_server *s) {
    return cb_now(s);                   /* read once: the state can be zeroed under us */
}

/* OFF asks the worker to stop. */
static int req_stop(ws_server *s) {
    return cb_stop(s);                  /* also true once the state was zeroed */
}

int ws_http_serve(ws_server *s, ws_conn *c) {
    uint32_t t0 = cb_now(s);
    int rc = http_serve_one(s, c);
    log_req_end(s, rc, cb_now(s) - t0);
    return rc;
}

static int http_serve_one(ws_server *s, ws_conn *c) {
    char req[WS_REQ_MAX];
    uint32_t len = 0, head_len = 0;
    int n, found = 0;
    const char *line, *sp1, *sp2;
    char method[8];
    char target[96];
    char prebody[256];
    uint32_t prebody_len = 0;
    uint32_t i;
    const char *range;
    uint8_t have_range = 0, have_end = 0;
    uint32_t range_start = 0, range_end = 0;
    uint32_t seq = 0;
    const char *content_length;
#define WS_FAIL(code) do { s->errors++; cb_log(s, "http_fail", (code)); return -1; } while (0)
    /* One client must not hold the single worker: the head (and an /ack
     * body) come within WS_REQ_DEADLINE_MS in all, and OFF ends the wait. */
    uint32_t t0 = req_now(s);

    while (len + 1u < sizeof(req)) {
        if (req_stop(s)) WS_FAIL(4);
        if ((uint32_t)(req_now(s) - t0) >= WS_REQ_DEADLINE_MS) WS_FAIL(5);
        n = c->recv(c->ctx, req + len, (uint32_t)(sizeof(req) - 1u - len));
        if (n <= 0) WS_FAIL(1);
        len += (uint32_t)n;
        req[len] = 0;
        for (i = 0; i + 3u < len; i++) {
            if (req[i] == '\r' && req[i + 1] == '\n' && req[i + 2] == '\r' && req[i + 3] == '\n') {
                head_len = i + 4u;
                found = 1;
                break;
            }
        }
        if (found) break;
    }
    if (!found || head_len < 8u)
        return send_error(c, 400, "Bad Request", "{\"error\":\"short_request\"}");
    /* Bytes received after the head belong to the current request body. */
    if (len > head_len) {
        prebody_len = len - head_len;
        if (prebody_len > sizeof(prebody)) prebody_len = sizeof(prebody);
        ws_memcpy(prebody, req + head_len, prebody_len);
    }

    line = req;
    sp1 = line;
    while (*sp1 && *sp1 != ' ') sp1++;
    sp2 = (*sp1) ? sp1 + 1 : sp1;
    while (*sp2 && *sp2 != ' ') sp2++;
    if (!*sp1 || !*sp2) return send_error(c, 400, "Bad Request", "{\"error\":\"bad_line\"}");
    if ((uint32_t)(sp1 - line) >= sizeof(method)) WS_FAIL(2);
    for (i = 0; line + i < sp1; i++) method[i] = line[i];
    method[i] = 0;
    if ((uint32_t)(sp2 - (sp1 + 1)) >= sizeof(target)) WS_FAIL(3);
    for (i = 0; sp1 + 1 + i < sp2; i++) target[i] = sp1[1 + i];
    target[i] = 0;

    range = header_value(req, "Range", 5);
    parse_range(range, &have_range, &range_start, &have_end, &range_end);
    log_req(s, target, have_range ? range_start : 0u);

    if (ws_streq(method, "GET") && ws_streq(target, "/status")) {
        return send_status(s, c);
    }
    if (ws_streq(method, "GET") && ws_strneq(target, "/events", 7)) {
        uint32_t since = 0;
        const char *q = target;
        while (*q && *q != '?') q++;
        if (*q == '?') {
            const char *pv = find_key(q, q + ws_strlen(q), "since", 5);
            if (pv) ws_parse_u32(pv, &since);
        }
        return wait_event(s, c, since);
    }
    if (ws_streq(method, "GET") && ws_strneq(target, "/manifest", 9)) {
        uint32_t since = 0;
        const char *q = target;
        while (*q && *q != '?') q++;
        if (*q == '?') {
            const char *pv = find_key(q, q + ws_strlen(q), "since", 5);
            if (pv) ws_parse_u32(pv, &since);
        }
        return send_manifest(s, c, since);
    }
    if (ws_strneq(target, "/file/", 6)) {
        if (!ws_streq(method, "GET"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (ws_parse_u32(target + 6, &seq) != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"seq\"}");
        return serve_file(s, c, seq, have_range, range_start, range_end, have_end);
    }
    if (ws_strneq(target, "/preview/", 9)) {
        if (!ws_streq(method, "GET"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (ws_parse_u32(target + 9, &seq) != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"seq\"}");
        return serve_preview(s, c, seq);
    }
    if (ws_strneq(target, "/ack/", 5)) {
        char body[256];
        uint32_t blen = 0;
        if (!ws_streq(method, "POST"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        if (ws_parse_u32(target + 5, &seq) != 0)
            return send_error(c, 400, "Bad Request", "{\"error\":\"seq\"}");
        content_length = header_value(req, "Content-Length", 14);
        if (content_length) {
            uint32_t want = 0;
            if (ws_parse_u32(content_length, &want) == 0) {
                uint32_t take;
                if (want > sizeof(body) - 1u) want = (uint32_t)(sizeof(body) - 1u);
                take = (prebody_len < want) ? prebody_len : want;
                if (take) { ws_memcpy(body, prebody, take); blen = take; }
                while (blen < want) {
                    if (req_stop(s) || (uint32_t)(req_now(s) - t0) >= WS_REQ_DEADLINE_MS) break;
                    n = c->recv(c->ctx, body + blen, want - blen);
                    if (n <= 0) break;
                    blen += (uint32_t)n;
                }
                body[blen] = 0;
            }
        }
        return handle_ack(s, c, seq, body, blen);
    }
    if (ws_streq(target, "/network")) {
        /* The phone hands over a Wi-Fi network to join (same packet as over
         * BLE, at most 111 bytes). Only the reply is sent here; the adapter
         * switches networks afterwards. */
        uint8_t body[128];
        uint32_t blen = 0, want = 0;
        int (*f)(void *, const uint8_t *, uint32_t) = WS_ONCE(s->plat.set_network);
        int r;
        if (!f) return send_error(c, 404, "Not Found", "{\"error\":\"no_route\"}");
        if (!ws_streq(method, "POST"))
            return send_error(c, 405, "Method Not Allowed", "{\"error\":\"method\"}");
        content_length = header_value(req, "Content-Length", 14);
        if (!content_length || ws_parse_u32(content_length, &want) != 0 || want == 0u ||
            want > sizeof(body)) {
            /* Drop a short oversize body first: closing with unread bytes
             * makes the TCP stack send RST and the client loses the 400. */
            if (want > sizeof(body) && want <= 1024u) {
                blen = prebody_len < want ? prebody_len : want;
                while (blen < want) {
                    uint32_t k = want - blen;
                    if (req_stop(s) || (uint32_t)(req_now(s) - t0) >= WS_REQ_DEADLINE_MS) break;
                    n = c->recv(c->ctx, body, k < sizeof(body) ? k : sizeof(body));
                    if (n <= 0) break;
                    blen += (uint32_t)n;
                }
            }
            return send_error(c, 400, "Bad Request", "{\"error\":\"length\"}");
        }
        blen = prebody_len < want ? prebody_len : want;
        if (blen) ws_memcpy(body, prebody, blen);
        while (blen < want) {
            if (req_stop(s) || (uint32_t)(req_now(s) - t0) >= WS_REQ_DEADLINE_MS) break;
            n = c->recv(c->ctx, body + blen, want - blen);
            if (n <= 0) break;
            blen += (uint32_t)n;
        }
        if (blen != want) return send_error(c, 400, "Bad Request", "{\"error\":\"short_body\"}");
        r = f(s->plat.ctx, body, blen);
        cb_log(s, "network_post", (uint32_t)r);
        if (r != 0) {
            char m[48];
            ws_buf b;
            buf_init(&b, m, sizeof(m));
            buf_puts(&b, "{\"error\":\"packet\",\"reason\":");
            buf_putu(&b, (uint32_t)r);
            buf_puts(&b, "}");
            return send_error(c, 400, "Bad Request", m);
        }
        return send_error(c, 200, "OK", "{\"ok\":true}");
    }
    return send_error(c, 404, "Not Found", "{\"error\":\"no_route\"}");
#undef WS_FAIL
}

/* ---------------------------------------------------------------- config */

static void cfg_copy(char *dst, uint32_t cap, const char *v, uint32_t n) {
    uint32_t i = 0;
    while (i < n && v[i] && i + 1u < cap) { dst[i] = v[i]; i++; }
    dst[i] = 0;
}

int ws_parse_cfg(ws_config *c, const char *text) {
    const char *p = text;
    int folder = 0;
    uint32_t lines = 0;
    /* The cursor strictly advances each pass (below); the line cap is a
     * second bound, because this runs on the camera's real-time menu thread. */
    while (*p && lines++ < WS_CFG_MAX_LINES) {
        const char *line = p, *end;
        uint32_t n = 0;
        char key[24];
        const char *eq;
        while (*p && *p != '\n') p++;
        end = p;
        /* Step past the newline now: every `continue` below must still
         * advance, or a comment, blank or '='-less line spins forever (it
         * did, on the menu thread, at ON: a hard freeze on the camera). */
        if (*p == '\n') p++;
        while (n < (uint32_t)(end - line) && (line[n] == ' ' || line[n] == '\t')) n++;
        if (n >= (uint32_t)(end - line) || line[n] == '#') continue;
        eq = line + n;
        while (eq < end && *eq != '=') eq++;
        if (eq >= end) continue;
        {
            uint32_t kn = (uint32_t)(eq - (line + n));
            if (kn >= sizeof(key)) kn = sizeof(key) - 1u;
            for (uint32_t i = 0; i < kn; i++) key[i] = line[n + i];
            key[kn] = 0;
        }
        {
            const char *v = eq + 1;
            uint32_t vn = (uint32_t)(end - v);
            while (vn && (v[vn - 1] == '\r' || v[vn - 1] == ' ')) vn--;
            if (ws_streq(key, "ssid")) cfg_copy(c->ssid, sizeof(c->ssid), v, vn);
            else if (ws_streq(key, "psk")) cfg_copy(c->psk, sizeof(c->psk), v, vn);
            else if (ws_streq(key, "folder")) {
                char tmp[40];
                uint32_t i = 0;
                const char *pre = "A:/DCIM/";
                while (*pre && i + 1u < sizeof(tmp)) tmp[i++] = *pre++;
                cfg_copy(tmp + i, sizeof(tmp) - i, v, vn);
                cfg_copy(c->dcim_dir, sizeof(c->dcim_dir), tmp, ws_strlen(tmp));
                folder = 1;
            }
            else if (ws_streq(key, "channel")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && (x == 36 || x == 40 || x == 44 || x == 48))
                    c->channel = (uint8_t)x;
            }
            else if (ws_streq(key, "width")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && (x == 20 || x == 40 || x == 80))
                    c->width = (uint8_t)x;
            }
            else if (ws_streq(key, "idle_sec")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && x <= 3600) c->idle_sec = (uint16_t)x;
            }
            else if (ws_streq(key, "first_index")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0 && x >= 1 && x <= 9999) c->first_index = x;
            }
            else if (ws_streq(key, "min_jpg")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0) c->min_jpg = x;
            }
            else if (ws_streq(key, "min_arw")) {
                uint32_t x;
                if (ws_parse_u32(v, &x) == 0) c->min_arw = x;
            }
            else if (ws_streq(key, "standby")) {
                c->standby_mode = (vn >= 4 && v[0] == 'd' && v[1] == 'e') ? 1 : 0;
            }
            else if (ws_streq(key, "camera_id")) {
                uint32_t x = 0, i;
                int ok = vn > 0;
                for (i = 0; i < vn; i++) {
                    char ch = v[i];
                    int h;
                    if (ch >= '0' && ch <= '9') h = ch - '0';
                    else if (ch >= 'a' && ch <= 'f') h = ch - 'a' + 10;
                    else if (ch >= 'A' && ch <= 'F') h = ch - 'A' + 10;
                    else { ok = 0; break; }
                    x = (x << 4) | (uint32_t)h;
                }
                if (ok) c->camera_id = x;
            }
        }
    }
    {
        uint32_t l = ws_strlen(c->psk);
        if (l < 8 || l > 63) cfg_copy(c->psk, sizeof(c->psk), "a6400-wifisync", 15);
        l = ws_strlen(c->ssid);
        if (l == 0 || l > 32) cfg_copy(c->ssid, sizeof(c->ssid), "A6400-5G-SYNC", 13);
    }
    return folder;
}


/* ---------------------------------------------------------- child wait */

static uint32_t exit_code_of(int status) {
    return ((status & 0x7F) == 0) ? (uint32_t)((status >> 8) & 0xFF) : 128u + (uint32_t)(status & 0x7F);
}

uint32_t ws_wait_bounded(const ws_child_ops *ops, int pid, uint32_t cap_ms, uint32_t step_ms,
                         int *wait_err) {
    uint32_t waited = 0, i, rc;
    uint32_t t0 = ops->now_ms ? ops->now_ms(ops->ctx) : 0u;
    int status = 0, r, gone = 0;
    if (wait_err) *wait_err = 0;
    if (!step_ms) step_ms = 20u;
    for (;;) {
        if (!gone) {
            r = ops->poll_exit(ops->ctx, pid, &status);
            if (r > 0) return exit_code_of(status);
            if (r < 0) {                        /* reaped elsewhere (ECHILD) or a wait error */
                gone = 1;
                if (wait_err) *wait_err = r;
            }
        }
        if (gone && ops->read_rc && ops->read_rc(ops->ctx, &rc)) return rc & 0xFFu;
        if ((ops->now_ms ? (uint32_t)(ops->now_ms(ops->ctx) - t0) : waited) >= cap_ms) break;
        ops->sleep_ms(ops->ctx, step_ms);
        waited += step_ms;
    }
    if (gone) return WS_WAIT_LOST;              /* gone, and no result file before the cap */
    /* Outlived the cap: kill the whole group (the shell and what it started)
     * and reap it if it goes; a child stuck in the kernel is left behind
     * rather than waited for. */
    ops->kill_group(ops->ctx, pid);
    for (i = 0; i < 10u; i++) {
        if (ops->poll_exit(ops->ctx, pid, &status) != 0) break;
        ops->sleep_ms(ops->ctx, step_ms);
    }
    return WS_WAIT_TIMED_OUT;
}

int ws_wait_flag_clear(const volatile uint32_t *flag, uint32_t timeout_ms, uint32_t step_ms,
                       const ws_clock_ops *ops) {
    uint32_t t0 = ops->now_ms(ops->ctx);
    if (!step_ms) step_ms = 10u;
    while (*flag) {
        if ((uint32_t)(ops->now_ms(ops->ctx) - t0) >= timeout_ms) return -1;
        ops->sleep_ms(ops->ctx, step_ms);
    }
    return 0;
}

int ws_poll_step(int poll_rc, uint32_t revents) {
    if (poll_rc == 0 || poll_rc == -4 /*EINTR*/) return WS_POLL_IDLE;
    if (poll_rc > 0 && (revents & 1u /*POLLIN*/)) return WS_POLL_ACCEPT;
    return WS_POLL_BACKOFF;
}

int ws_on_refused_needs_down(uint32_t ap_rc) {
    return ap_rc != WS_AP_SONY_BUSY;
}

int ws_on_gate(uint32_t ready, uint32_t worker_running) {
    if (ready) return WS_ON_ALREADY;
    if (worker_running) return WS_ON_WORKER_ALIVE;
    return WS_ON_START;
}

int ws_comm_is(const char *comm, uint32_t len, const char *name) {
    uint32_t n = ws_strlen(name), i;
    if (!n) return 0;
    if (len == n + 1u && comm[n] == '\n') len = n;
    if (len != n) return 0;
    for (i = 0; i < n; i++) if (comm[i] != name[i]) return 0;
    return 1;
}

/* ---------------------------------------------------------------- log ring */

void ws_log_push(ws_server *s, uint32_t ms, const char *msg, uint32_t value) {
    /* Two threads push (the menu thread at ON/OFF, the worker): each claims
     * its own line with one atomic add, so they never write the same line.
     * A reader may see a line being written: /log can show it half done,
     * the ring stays consistent. */
    uint32_t slot = __atomic_fetch_add(&s->log_head, 1u, __ATOMIC_RELAXED) % WS_LOG_LINES, i = 0;
    s->log_ring[slot].ms = ms;
    s->log_ring[slot].value = value;
    while (msg && msg[i] && i + 1u < WS_LOG_MSG) { s->log_ring[slot].msg[i] = msg[i]; i++; }
    s->log_ring[slot].msg[i] = 0;
}

/* ------------------------------------------------------------- init */

void ws_init(ws_server *s, const ws_config *cfg, const ws_fs_ops *fs,
             const ws_platform *plat, uint8_t *io, uint32_t io_cap) {
    ws_memset(s, 0, sizeof(*s));
    ws_memcpy(&s->cfg, cfg, sizeof(*cfg));
    ws_memcpy(&s->fs, fs, sizeof(*fs));
    ws_memcpy(&s->plat, plat, sizeof(*plat));
    s->io = io;
    s->io_cap = io_cap;
    s->live = WS_LIVE;
    s->power = WS_POWER_OFF;
    s->start_ms = plat->now_ms ? plat->now_ms(plat->ctx) : 0u;
    s->last_activity_ms = s->start_ms;
    s->fw[0] = 0;
    s->weak_passphrase = (uint32_t)ws_psk_is_public(s->cfg.psk);
    ws_crc_init(s);
}

int ws_psk_is_public(const char *psk) {
    return ws_streq(psk, "a6400-wifisync") || ws_streq(psk, "change-this-passphrase");
}
