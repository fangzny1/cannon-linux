/* Freestanding arm64 watchdog pinger: open /dev/watchdog0 and WDIOC_KEEPALIVE loop */
typedef unsigned long u64;
static long sc(long n, long a, long b, long c, long d) {
    register long x0 asm("x0") = a;
    register long x1 asm("x1") = b;
    register long x2 asm("x2") = c;
    register long x3 asm("x3") = d;
    register long x8 asm("x8") = n;
    asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
    return x0;
}
static const char dev0[] = "/dev/watchdog0";
static const char dev1[] = "/dev/watchdog";
void _start(void) {
    long fd = sc(56, -100, (long)dev0, 1, 0);   /* openat, O_WRONLY */
    if (fd < 0) fd = sc(56, -100, (long)dev1, 1, 0);
    if (fd < 0) sc(94, 0, 0, 0, 0);              /* exit */
    unsigned long ts[2] = {3, 0};
    for (;;) {
        sc(29, fd, 0x80045705UL, 0, 0);          /* ioctl WDIOC_KEEPALIVE */
        sc(101, (long)ts, 0, 0, 0);              /* nanosleep 3s */
    }
}
