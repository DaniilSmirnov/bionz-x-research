/* "WiFi Status": a Mods-tab action item that shows WiFiSync's network state.
 *
 * Mod Loader v2 shows an action mod's own status text in its Mods row when the
 * mod's bss starts with "FSL1" followed by a NUL-terminated string (core.c
 * state_text). Pressing the item runs st_life(1): it reads
 * /tmp_bt/wifisync/ap.state (written by WiFiSync's ap.sh) and writes a short
 * line there, e.g. "192.168.1.40", "AP 36/80", "No network", "Off". The
 * loader then closes the menu; open Mods again to see it. Press again to
 * refresh. No hooks, no firmware addresses, nothing written anywhere but the
 * mod's own bss.
 *
 *   python -m tools.research.pack_mod_v2 --elf wifisync_status.elf --name "WiFi Status" \
 *       --action --on st_life --bss 32 --out WiFiStatus.mod
 */
#include <stdint.h>

#define FSL1 0x46534c31u
#define TEXT_MAX 16u

extern volatile uint8_t __smod_bss[] __attribute__((visibility("hidden")));

static int st_sc3(int n, int a, int b, int c) {
    register int r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
    register int r7 __asm__("r7") = n;
    __asm__ volatile("svc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r7) : "memory");
    return r0;
}

/* Value of key (e.g. "ip=") in a space-separated line; 0 if absent. */
static const char *st_find(const char *s, const char *key, uint32_t *len) {
    for (const char *p = s; *p; p++) {
        if (p != s && p[-1] != ' ' && p[-1] != '\n') continue;
        const char *k = key, *q = p;
        while (*k && *q == *k) { k++; q++; }
        if (*k) continue;
        uint32_t n = 0;
        while (q[n] && q[n] != ' ' && q[n] != '\n') n++;
        *len = n;
        return q;
    }
    return 0;
}

static int st_has(const char *s, const char *word) {
    uint32_t n;
    return st_find(s, word, &n) != 0;
}

static void st_put(volatile char *out, uint32_t *o, const char *s, uint32_t n) {
    for (uint32_t i = 0; i < n && *o + 1u < TEXT_MAX; i++) out[(*o)++] = s[i];
}

static uint32_t st_len(const char *s) { uint32_t n = 0; while (s[n]) n++; return n; }

void st_life(int on) {
    volatile uint32_t *magic = (volatile uint32_t *)__smod_bss;
    volatile char *text = (volatile char *)(__smod_bss + 4);
    char buf[160];
    uint32_t o = 0, n;
    const char *v;
    int fd, r = 0;
    (void)on;
    *magic = 0u;
    fd = st_sc3(5, (int)"/tmp_bt/wifisync/ap.state", 0 /* O_RDONLY */, 0);
    if (fd >= 0) {
        r = st_sc3(3, fd, (int)buf, (int)sizeof(buf) - 1);
        st_sc3(6, fd, 0, 0);
    }
    if (r < 0) r = 0;
    buf[r] = 0;
    if (r == 0 || st_has(buf, "state=OFF")) {
        st_put(text, &o, "Off", 3);
    } else if (st_has(buf, "state=FAIL")) {
        v = st_find(buf, "reason=", &n);
        if (v && n >= 5 && v[0] == 'a' && v[1] == 's') st_put(text, &o, "No network", 10);
        else if (v && n >= 4 && v[0] == 'n' && v[1] == 'o' && v[2] == 'i') st_put(text, &o, "No IP", 5);
        else if (v && n >= 4 && v[0] == 'b' && v[1] == 'u') st_put(text, &o, "Sony WiFi busy", 14);
        else st_put(text, &o, "Error", 5);
    } else if (st_has(buf, "mode=sta")) {
        v = st_find(buf, "ip=", &n);
        if (v && n) st_put(text, &o, v, n);
        else st_put(text, &o, "Joining", 7);
    } else if (st_has(buf, "state=STANDBY")) {
        st_put(text, &o, "AP standby", 10);
    } else {
        const char *ap = "AP ";
        st_put(text, &o, ap, st_len(ap));
        v = st_find(buf, "chanspec=", &n);
        if (v) st_put(text, &o, v, n);
    }
    text[o] = 0;
    __sync_synchronize();
    *magic = FSL1;
}
