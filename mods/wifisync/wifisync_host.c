/* Host (x86-64) reference server for WiFiSync: real sockets, real files.
 *
 * It runs the same wifisync_core.c the camera mod embeds, so the reference
 * client test exercises the production queue/filter/HTTP/Range/CRC code.
 * Offline only: binds 127.0.0.1, reads one directory, writes nothing.
 */
#define _POSIX_C_SOURCE 200809L
#ifdef __APPLE__
#define _DARWIN_C_SOURCE 1 /* macOS hides INADDR_LOOPBACK under strict POSIX mode */
#endif
#include "wifisync_core.h"
#include "wifisync_ble.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

static ws_server   g_srv;
static ws_config   g_cfg;
static char        g_root[512];
static char        g_state_dir[512];
static uint8_t     g_io[256u * 1024u];
static int         g_no_crc_step;       /* --no-crc-step: like the mod, no background CRC */
static volatile sig_atomic_t g_stop;

typedef struct host_file {
    int fd;
    char path[640];
} host_file;

static const char *base_of(const char *p) {
    const char *b = p;
    while (*p) { if (*p == '/') b = p + 1; p++; }
    return b;
}

static void host_join(char *out, size_t cap, const char *name) {
    snprintf(out, cap, "%s/%s", g_root, name);
}

static int host_stat(void *ctx, const char *path, uint32_t *size, uint32_t *mtime) {
    struct stat st;
    char full[640];
    (void)ctx;
    host_join(full, sizeof(full), base_of(path));
    if (stat(full, &st) != 0 || !S_ISREG(st.st_mode)) return -1;
    *size = (uint32_t)st.st_size;
    *mtime = (uint32_t)st.st_mtime;
    return 0;
}

static int host_open(void *ctx, const char *path, void **handle) {
    host_file *hf;
    char full[640];
    (void)ctx;
    host_join(full, sizeof(full), base_of(path));
    hf = (host_file *)calloc(1, sizeof(*hf));
    if (!hf) return -1;
    hf->fd = open(full, O_RDONLY);
    if (hf->fd < 0) { free(hf); return -2; }
    snprintf(hf->path, sizeof(hf->path), "%s", full);
    *handle = hf;
    return 0;
}

static int host_read(void *ctx, void *handle, void *buf, uint32_t len) {
    host_file *hf = (host_file *)handle;
    ssize_t n;
    (void)ctx;
    if (!hf) return -1;
    n = read(hf->fd, buf, len);
    if (n < 0) return -1;
    return (int)n;
}

static int host_close(void *ctx, void *handle) {
    host_file *hf = (host_file *)handle;
    (void)ctx;
    if (!hf) return -1;
    close(hf->fd);
    free(hf);
    return 0;
}

static uint32_t host_now(void *ctx) {
    struct timespec ts;
    (void)ctx;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static void host_log(void *ctx, const char *msg, uint32_t value) {
    (void)ctx;
    fprintf(stderr, "wifisync: %s %u\n", msg, value);
}

static int host_power(void *ctx, uint32_t state) {
    (void)ctx;
    fprintf(stderr, "wifisync: power -> %u\n", state);
    return 0;
}

/* POST /network: parse like the camera and print what it would join. */
static int host_set_network(void *ctx, const uint8_t *pkt, uint32_t len) {
    ws_ble_creds c;
    int r;
    (void)ctx;
    r = ws_ble_parse(pkt, len, &c);
    if (r == WS_BLE_OK)
        fprintf(stderr, "wifisync: network ssid=%s psk_len=%u join=%u\n", (const char *)c.ssid,
                (unsigned)c.psk_len, (unsigned)(c.flags & WS_BLE_FLAG_JOIN));
    return r;
}

static int host_should_stop(void *ctx) { (void)ctx; return g_stop ? 1 : 0; }

/* ---- sockets ---- */

typedef struct sock_conn {
    int fd;
} sock_conn;

static int sc_recv(void *ctx, void *buf, uint32_t len) {
    sock_conn *c = (sock_conn *)ctx;
    ssize_t n = recv(c->fd, buf, len, 0);
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return -2;
    if (n < 0) return -1;
    return (int)n;
}

static int sc_send(void *ctx, const void *buf, uint32_t len) {
    sock_conn *c = (sock_conn *)ctx;
    const uint8_t *p = (const uint8_t *)buf;
    uint32_t sent = 0;
    while (sent < len) {
        ssize_t n = send(c->fd, p + sent, len - sent, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        sent += (uint32_t)n;
    }
    return 0;
}

/* ws_conn.gone: the client hung up (a poll that does not wait). */
static int sc_gone(void *ctx) {
    sock_conn *c = (sock_conn *)ctx;
    struct pollfd p;
    short ev = 0;
#ifdef __linux__
    ev = 0x2000;                       /* POLLRDHUP */
#endif
    p.fd = c->fd;
    p.events = ev;
    p.revents = 0;
    if (poll(&p, 1, 0) <= 0) return 0;
    return (p.revents & (POLLHUP | POLLERR | POLLNVAL | ev)) ? 1 : 0;
}

static int sc_wait(void *ctx, uint32_t timeout_ms) {
    sock_conn *c = (sock_conn *)ctx;
    struct pollfd p;
    int r;
    p.fd = c->fd;
    p.events = POLLIN;
    p.revents = 0;
    r = poll(&p, 1, (int)timeout_ms);
    if (r < 0) return (errno == EINTR) ? 0 : -1;
    return r > 0 ? 1 : 0;
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }

/* Stand-in for the camera's capture hook. On the camera ws_note_capture() runs
 * from the ConPutWriteStill hook when a still write completes
 * (docs/WIFISYNC_MOD.md section 3); it arms the burst quiet window and the
 * resync behind the high-water mark. A plain directory has no such hook, so a
 * change of the directory mtime stands in for it. This is an approximation: it
 * fires when a file is created or renamed in (not when its write completes),
 * and it cannot see changes on filesystems with coarse mtime such as FAT.
 * Without it, a .ARW that lands after its sibling .JPG was already queued is
 * never found. */
static void note_dir_change(void) {
    static long last_sec = -1, last_nsec = -1;
    struct stat st;
    long sec, nsec;
    if (stat(g_root, &st) != 0) return;
    sec = (long)st.st_mtime;
#ifdef __APPLE__
    nsec = (long)st.st_mtimespec.tv_nsec;
#else
    nsec = (long)st.st_mtim.tv_nsec;
#endif
    if (last_sec >= 0 && (sec != last_sec || nsec != last_nsec)) ws_note_capture(&g_srv);
    last_sec = sec;
    last_nsec = nsec;
}

/* One maintenance tick: discover new photos, compute CRCs while idle, apply
 * the power state machine. Called between connections and between long-poll
 * slices, so /events wakes as soon as a scan enqueues a new photo. */
static void maintenance(void *ctx) {
    uint32_t now;
    (void)ctx;
    note_dir_change();
    now = host_now(0);
    if ((uint32_t)(now - g_srv.last_scan_ms) >= 300u) {
        (void)ws_scan(&g_srv);
        if (!g_no_crc_step) (void)ws_crc_step(&g_srv);
        ws_power_tick(&g_srv, now);
    }
}

static void idle_cb(void *ctx) { maintenance(ctx); }

/* OFF/ON stand-in. On the camera, OFF writes /tmp_bt/wifisync/state.txt and
 * delivered.bin (a tmpfs that lives until the camera powers off) and the next
 * ON re-creates the server, restores the watermark and the delivered stems
 * from them and runs discovery again (wifisync_mod.c save_state/load_state,
 * ws_restore/ws_on). Here a process exit is OFF and a restart with the
 * same --state-dir is ON; the file formats and the restore steps are the
 * folder-mode ones of the mod. */
static void state_path(char *out, size_t cap, const char *name) {
    snprintf(out, cap, "%s/%s", g_state_dir, name);
}

static void save_state(void) {
    char path[640];
    FILE *f;
    if (!g_state_dir[0]) return;
    state_path(path, sizeof(path), "state.txt");
    f = fopen(path, "w");
    if (!f) return;
    fprintf(f, "ack=%u\nacked_index=%u\n", ws_saved_ack(&g_srv), ws_saved_floor(&g_srv));
    fclose(f);
    {
        uint8_t rec[WS_DELIVERED_REC];
        uint32_t n = ws_delivered_save(&g_srv, rec, sizeof(rec));
        state_path(path, sizeof(path), "delivered.bin");
        f = fopen(path, "wb");
        if (!f) return;
        fwrite(rec, 1, n, f);
        fclose(f);
    }
}

static void load_state(void) {
    char path[640], buf[128];
    unsigned ack = 0, acked = 0;
    const char *p;
    FILE *f;
    size_t n;
    if (!g_state_dir[0]) return;
    state_path(path, sizeof(path), "state.txt");
    f = fopen(path, "r");
    if (f) {
        n = fread(buf, 1, sizeof(buf) - 1, f);
        fclose(f);
        buf[n] = 0;
        if (!strncmp(buf, "ack=", 4)) ack = (unsigned)strtoul(buf + 4, 0, 10);
        p = strstr(buf, "acked_index=");
        if (p) acked = (unsigned)strtoul(p + 12, 0, 10);
    }
    {
        uint8_t rec[WS_DELIVERED_REC + 1u];
        uint32_t rec_len = 0;
        int applied;
        state_path(path, sizeof(path), "delivered.bin");
        f = fopen(path, "rb");
        if (f) {
            rec_len = (uint32_t)fread(rec, 1, sizeof(rec), f);
            fclose(f);
        }
        /* The host is always a fixed folder: folder mode, no disc_max_idx. */
        applied = ws_restore(&g_srv, ack, acked, rec, rec_len, 1, 0);
        fprintf(stderr, "wifisync: restored ack=%u acked_index=%u delivered_record=%d\n",
                ack, g_srv.acked_index, applied);
    }
}

/* The folder-mode values the mod applies on the camera (wifisync_mod.c
 * cfg_defaults; discover_dcim_dir() only overrides them without folder=). */
static int g_folder_mode;

/* Folder mode lists the card at ON (ws_folder_plan). The host card is one
 * flat directory: it is the configured folder, and there is no other. */
static int host_list_dir(void *ctx, const char *dir, void (*each)(void *arg, const char *name), void *arg) {
    DIR *d = opendir(g_root);
    struct dirent *e;
    (void)ctx; (void)dir;
    if (!d) return -1;
    while ((e = readdir(d)) != 0) each(arg, e->d_name);
    closedir(d);
    return 0;
}

static void camera_cfg(void) {
    g_folder_mode = 1;
    g_cfg.probe_forward = 8;
    g_cfg.probe_back = 8;
    g_cfg.discover_span = 9999;
    g_cfg.discover_miss_limit = 512;
    g_cfg.scan_budget = 32;
}

/* Parse a wifisync.cfg the way the mod's load_config() does: at most
 * WS_CFG_MAX - 1 bytes, NUL-terminated, through the core's ws_parse_cfg(). */
static int g_cfg_folder;

static int load_cfg_file(const char *path) {
    char buf[WS_CFG_MAX];
    size_t n;
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    n = fread(buf, 1, sizeof(buf) - 1, f);
    fclose(f);
    buf[n] = 0;
    g_cfg_folder = ws_parse_cfg(&g_cfg, buf);
    fprintf(stderr, "wifisync: cfg %s folder=%d\n", path, g_cfg_folder);
    return 0;
}

static void print_cfg(void) {
    printf("folder=%d dcim_dir=%s ssid=%s psk=%s channel=%u width=%u idle_sec=%u standby=%u "
           "first_index=%u min_jpg=%u min_arw=%u camera_id=%08x\n",
           g_cfg_folder, g_cfg.dcim_dir, g_cfg.ssid, g_cfg.psk, g_cfg.channel, g_cfg.width,
           g_cfg.idle_sec, g_cfg.standby_mode, g_cfg.first_index, g_cfg.min_jpg, g_cfg.min_arw,
           g_cfg.camera_id);
}

static void defaults(void) {
    memset(&g_cfg, 0, sizeof(g_cfg));
    snprintf(g_cfg.ssid, sizeof(g_cfg.ssid), "A6400-5G-SYNC");
    snprintf(g_cfg.psk, sizeof(g_cfg.psk), "wifisync-test-psk");
    snprintf(g_cfg.dcim_dir, sizeof(g_cfg.dcim_dir), "A:/DCIM/100MSDCF");
    g_cfg.first_index = 1;
    g_cfg.probe_forward = 64;
    g_cfg.probe_back = 8;
    g_cfg.min_jpg = 1024;
    g_cfg.min_arw = 100000;
    g_cfg.idle_sec = 0;              /* disabled in the host harness */
    g_cfg.channel = 36;
    g_cfg.width = 80;
    g_cfg.camera_id = 0xA6400001u;
}

int main(int argc, char **argv) {
    ws_fs_ops fs;
    ws_platform plat;
    uint16_t port = 8765;
    int duration = 20;
    int listener, one = 1;
    struct sockaddr_in addr;
    time_t start;
    uint32_t saved_ack, saved_acks;

    defaults();
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--root") && i + 1 < argc) snprintf(g_root, sizeof(g_root), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--port") && i + 1 < argc) port = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--duration") && i + 1 < argc) duration = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--idle") && i + 1 < argc) g_cfg.idle_sec = (uint16_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--first") && i + 1 < argc) g_cfg.first_index = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--forward") && i + 1 < argc) g_cfg.probe_forward = (uint32_t)atoi(argv[++i]);
        else if (!strcmp(argv[i], "--camera-cfg")) camera_cfg();
        else if (!strcmp(argv[i], "--no-crc-step")) g_no_crc_step = 1;
        else if (!strcmp(argv[i], "--state-dir") && i + 1 < argc) snprintf(g_state_dir, sizeof(g_state_dir), "%s", argv[++i]);
        else if (!strcmp(argv[i], "--cfg") && i + 1 < argc) {
            if (load_cfg_file(argv[++i]) != 0) { fprintf(stderr, "cannot read %s\n", argv[i]); return 2; }
        }
        else if (!strcmp(argv[i], "--print-cfg")) {   /* parse, print, exit: no server */
            print_cfg();
            return 0;
        }
        else {
            fprintf(stderr, "usage: %s --root DIR [--port N] [--duration S] [--idle S] [--first N]"
                            " [--forward N] [--camera-cfg] [--no-crc-step] [--state-dir DIR]"
                            " [--cfg FILE [--print-cfg]]\n", argv[0]);
            return 2;
        }
    }
    if (!g_root[0]) { fprintf(stderr, "--root is required\n"); return 2; }

    fs.ctx = 0; fs.stat = host_stat; fs.open = host_open; fs.read = host_read; fs.close = host_close;
    memset(&plat, 0, sizeof(plat));
    plat.ctx = 0; plat.now_ms = host_now; plat.log = host_log; plat.set_power = host_power;
    plat.should_stop = host_should_stop;
    plat.set_network = host_set_network;
    ws_init(&g_srv, &g_cfg, &fs, &plat, g_io, sizeof(g_io));
    snprintf(g_srv.fw, sizeof(g_srv.fw), "host-ref");
    if (g_folder_mode) {
        ws_dir_ops dops;
        uint32_t files = 0;
        int plan;
        dops.ctx = 0;
        dops.list = host_list_dir;
        dops.newest_folder = 0;
        plan = ws_folder_plan(&g_srv, &dops, &files);
        if (plan == WS_PLAN_NO_LISTING) g_srv.cfg.discover_span = 512u;
        if (plan == WS_PLAN_NO_PHOTO) g_srv.cfg.discover_span = 64u;
        fprintf(stderr, "wifisync: folder plan=%d files=%u lo=%u hi=%u\n", plan, files,
                g_srv.cfg.first_index, g_srv.present_hi);
    }
    load_state();

    listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener < 0) { perror("socket"); return 1; }
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0) { perror("bind"); return 1; }
    if (listen(listener, 4) != 0) { perror("listen"); return 1; }

    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    printf("wifisync-host ready port=%u root=%s\n", port, g_root);
    fflush(stdout);

    start = time(0);
    ws_power_on(&g_srv);
    saved_ack = g_srv.q.ack;
    saved_acks = g_srv.acks;
    while (!g_stop) {
        struct pollfd p;
        p.fd = listener;
        p.events = POLLIN;
        p.revents = 0;
        if (poll(&p, 1, 200) > 0 && (p.revents & POLLIN)) {
            int fd = accept(listener, 0, 0);
            if (fd >= 0) {
                struct timeval tv;
                sock_conn sc;
                ws_conn k;
                tv.tv_sec = 5;
                tv.tv_usec = 0;
                setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
                setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
                {
                    int got = 0;
                    socklen_t glen = sizeof(got);
                    if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &got, &glen) == 0) g_srv.tcp_sndbuf = (uint32_t)got;
                }
                sc.fd = fd;
                k.ctx = &sc;
                k.recv = sc_recv;
                k.send = sc_send;
                k.wait = sc_wait;
                k.idle = idle_cb;
                k.gone = sc_gone;
                (void)ws_http_serve(&g_srv, &k);
                close(fd);
            }
        }
        maintenance(0);
        if (g_srv.q.ack != saved_ack || g_srv.acks != saved_acks) {   /* same trigger as the mod's worker loop */
            save_state();
            saved_ack = g_srv.q.ack;
            saved_acks = g_srv.acks;
        }
        if (duration > 0 && (time(0) - start) > duration) break;
    }
    save_state();                          /* OFF */
    close(listener);
    printf("wifisync-host done head=%u ack=%u pending=%u captures=%u files_served=%u bytes=%u errors=%u\n",
           g_srv.q.head, g_srv.q.ack, ws_queue_pending(&g_srv), g_srv.capture_count,
           g_srv.files_served, g_srv.bytes_sent, g_srv.errors);
    return 0;
}
