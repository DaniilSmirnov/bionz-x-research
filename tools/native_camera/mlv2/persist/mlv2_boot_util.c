/* mlv2_boot_util: the few things boot.sh needs that the camera's BusyBox
 * lacks (no sha256sum, no tail; sync and sleep not relied on either).
 * Static, -nostdlib ARM EABI, raw syscalls only.
 *
 *   mlv2_boot_util check MANIFEST   lines "crc32hex size path" (path relative
 *                                   to the current directory); prints
 *                                   "OK path" / "BAD path", exit 0 if all OK
 *   mlv2_boot_util sum FILE...      prints "crc32hex size FILE"
 *   mlv2_boot_util sync             sync(2)
 *   mlv2_boot_util sleep SECONDS    nanosleep(2)
 * CRC-32 is the IEEE/zlib one. */
typedef unsigned int u32;

static long sc3(long n, long a, long b, long c) {
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory", "cc");
    return r0;
}
#define SYS_exit 1
#define SYS_read 3
#define SYS_write 4
#define SYS_open 5
#define SYS_close 6
#define SYS_sync 36
#define SYS_nanosleep 162

static void out(const char *s) { long n = 0; while (s[n]) n++; sc3(SYS_write, 1, (long)s, n); }

static u32 crc_tab[256];
static void crc_init(void) {
    for (u32 i = 0; i < 256; i++) {
        u32 c = i;
        for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320u & (0u - (c & 1u)));
        crc_tab[i] = c;
    }
}

static unsigned char buf[16384];
/* 0, with the CRC and size filled in, on success. */
static int file_crc(const char *path, u32 *crc, u32 *size) {
    long fd = sc3(SYS_open, (long)path, 0, 0), n;
    u32 c = 0xFFFFFFFFu, s = 0;
    if (fd < 0) return -1;
    while ((n = sc3(SYS_read, fd, (long)buf, sizeof(buf))) > 0) {
        for (long i = 0; i < n; i++) c = crc_tab[(c ^ buf[i]) & 0xFFu] ^ (c >> 8);
        s += (u32)n;
    }
    sc3(SYS_close, fd, 0, 0);
    if (n < 0) return -1;
    *crc = ~c; *size = s;
    return 0;
}

static void hex8(char *d, u32 v) {
    for (int i = 7; i >= 0; i--) { u32 x = v & 15u; d[i] = (char)(x < 10 ? '0' + x : 'a' + x - 10); v >>= 4; }
    d[8] = 0;
}
static void dec(char *d, u32 v) {         /* no divide: Cortex-A5 has no udiv */
    static const u32 p10[10] = { 1000000000u, 100000000u, 10000000u, 1000000u, 100000u,
                                 10000u, 1000u, 100u, 10u, 1u };
    int started = 0;
    for (int i = 0; i < 10; i++) {
        char c = '0';
        while (v >= p10[i]) { v -= p10[i]; c++; }
        if (c != '0' || started || i == 9) { *d++ = c; started = 1; }
    }
    *d = 0;
}
static int parse_hex(const char **p, u32 *v) {
    u32 r = 0; int n = 0;
    for (;; n++) {
        char c = **p; u32 x;
        if (c >= '0' && c <= '9') x = (u32)(c - '0');
        else if (c >= 'a' && c <= 'f') x = (u32)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') x = (u32)(c - 'A' + 10);
        else break;
        r = (r << 4) | x; (*p)++;
    }
    *v = r;
    return n == 8 ? 0 : -1;
}
static int parse_dec(const char **p, u32 *v) {
    u32 r = 0; int n = 0;
    while (**p >= '0' && **p <= '9') { r = r * 10u + (u32)(**p - '0'); (*p)++; n++; }
    *v = r;
    return n ? 0 : -1;
}

static char man[8192];
static int check(const char *mpath) {
    long fd = sc3(SYS_open, (long)mpath, 0, 0), n, total = 0;
    int bad = 0, lines = 0;
    if (fd < 0) { out("BAD manifest\n"); return 1; }
    while (total < (long)sizeof(man) - 1 && (n = sc3(SYS_read, fd, (long)man + total, sizeof(man) - 1 - total)) > 0)
        total += n;
    sc3(SYS_close, fd, 0, 0);
    man[total] = 0;
    const char *p = man;
    while (*p) {
        u32 want_crc, want_size, crc, size;
        char path[256]; int k = 0;
        if (*p == '\n') { p++; continue; }
        if (parse_hex(&p, &want_crc) || *p != ' ') { out("BAD manifest\n"); return 1; }
        while (*p == ' ') p++;
        if (parse_dec(&p, &want_size) || *p != ' ') { out("BAD manifest\n"); return 1; }
        while (*p == ' ') p++;
        while (*p && *p != '\n' && k < 255) path[k++] = *p++;
        path[k] = 0;
        if (*p && *p != '\n') { out("BAD manifest\n"); return 1; }
        lines++;
        if (file_crc(path, &crc, &size) || crc != want_crc || size != want_size) {
            out("BAD "); out(path); out("\n"); bad = 1;
        } else {
            out("OK "); out(path); out("\n");
        }
    }
    if (!lines) { out("BAD manifest\n"); return 1; }
    return bad;
}

static int streq(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return *a == *b; }

int main(int argc, char **argv) {
    crc_init();
    if (argc == 3 && streq(argv[1], "check")) return check(argv[2]);
    if (argc >= 3 && streq(argv[1], "sum")) {
        int rc = 0;
        for (int i = 2; i < argc; i++) {
            u32 crc, size; char h[9], d[12];
            if (file_crc(argv[i], &crc, &size)) { out("BAD "); out(argv[i]); out("\n"); rc = 1; continue; }
            hex8(h, crc); dec(d, size);
            out(h); out(" "); out(d); out(" "); out(argv[i]); out("\n");
        }
        return rc;
    }
    if (argc == 2 && streq(argv[1], "sync")) { sc3(SYS_sync, 0, 0, 0); return 0; }
    if (argc == 3 && streq(argv[1], "sleep")) {
        const char *p = argv[2]; u32 s;
        if (parse_dec(&p, &s) || *p) return 2;
        long ts[2] = { (long)s, 0 };
        while (sc3(SYS_nanosleep, (long)ts, (long)ts, 0) == -4) {}
        return 0;
    }
    out("usage: mlv2_boot_util check MANIFEST | sum FILE... | sync | sleep SECONDS\n");
    return 2;
}

__attribute__((naked, noreturn)) void _start(void) {
    __asm__ volatile(
        "ldr r0, [sp]\n"
        "add r1, sp, #4\n"
        "bl main\n"
        "mov r7, #1\n"
        "svc 0\n");
}
