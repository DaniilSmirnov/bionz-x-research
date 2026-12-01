/* Persistent Mod Loader v2 start for the ILCE-6400 (retail 2.00).
 *
 * Listed in /etc/ld.so.preload after the USB debugger's launcher. Every
 * process loads it; it does nothing unless the process is the debugger
 * daemon the launcher starts once per boot (/setting/a6400_usb_debugd.elf,
 * as root). Then it starts /setting/mlv2/boot.sh detached and returns, so the
 * debugger itself is never delayed.
 *
 * Off switch: /setting/disable_mlv2_boot (any file). No libc, no imports:
 * built -nostdlib, so it cannot clash with whatever process loads it. */
#ifndef TARGET_EXE
#define TARGET_EXE   "/setting/a6400_usb_debugd.elf"
#endif
#ifndef DISABLE_FLAG
#define DISABLE_FLAG "/setting/disable_mlv2_boot"
#endif
#ifndef WORKER
#define WORKER       "/setting/mlv2/boot.sh"
#endif
#ifndef SHELL
#define SHELL        "/bin/sh"
#endif

static inline long sc0(long n) {
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = 0;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory", "cc");
    return r0;
}
static inline long sc1(long n, long a) {
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = a;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7) : "memory", "cc");
    return r0;
}
static inline long sc2(long n, long a, long b) {
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = a, r1 __asm__("r1") = b;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1) : "memory", "cc");
    return r0;
}
static inline long sc3(long n, long a, long b, long c) {
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = a, r1 __asm__("r1") = b, r2 __asm__("r2") = c;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2) : "memory", "cc");
    return r0;
}
static inline long sc4(long n, long a, long b, long c, long d) {
    register long r7 __asm__("r7") = n, r0 __asm__("r0") = a, r1 __asm__("r1") = b;
    register long r2 __asm__("r2") = c, r3 __asm__("r3") = d;
    __asm__ volatile("svc 0" : "+r"(r0) : "r"(r7), "r"(r1), "r"(r2), "r"(r3) : "memory", "cc");
    return r0;
}

static int same(const char *a, const char *b, long n) {
    for (long i = 0; i < n; i++) if (a[i] != b[i]) return 0;
    return 1;
}

__attribute__((constructor)) static void mlv2_boot_launch(void) {
    char exe[64];
    long n = sc3(85 /* readlink */, (long)"/proc/self/exe", (long)exe, sizeof(exe));
    if (n != (long)(sizeof(TARGET_EXE) - 1) || !same(exe, TARGET_EXE, n)) return;
#ifndef MLV2_BOOT_ANY_UID
    if (sc0(199 /* getuid32 */) != 0) return;
#endif
    if (sc2(33 /* access */, (long)DISABLE_FLAG, 0 /* F_OK */) == 0) return;
    if (sc2(33 /* access */, (long)WORKER, 4 /* R_OK */) != 0) return;

    long child = sc0(2 /* fork */);
    if (child < 0) return;
    if (child > 0) {                       /* reap the short-lived middle child */
        while (sc4(114 /* wait4 */, child, 0, 0, 0) == -4 /* EINTR */) {}
        return;
    }
    if (sc0(2 /* fork */) != 0) sc1(1 /* exit */, 0);
    if (sc0(66 /* setsid */) < 0) sc1(1, 1);
    for (long fd = 0; fd < 256; fd++) sc1(6 /* close */, fd);
    if (sc3(5 /* open */, (long)"/dev/null", 0, 0) != 0 ||
        sc3(5 /* open */, (long)"/dev/null", 1, 0) != 1 ||
        sc2(63 /* dup2 */, 1, 2) != 2)
        sc1(1, 1);
    const char *argv[3] = { "sh", WORKER, 0 };
    const char *envp[2] = { "PATH=/usr/bin:/bin:/sbin:/usr/sbin", 0 };
    sc3(11 /* execve */, (long)SHELL, (long)argv, (long)envp);
    sc1(1, 127);
}
