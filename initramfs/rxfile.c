/* Freestanding arm64 receiver: read 8-byte LE length header + payload from stdin
 * (USB serial ttyGS0) in raw mode and write to /tmp/rootfs.tar.gz */
typedef unsigned long u64;
typedef unsigned int u32;
typedef unsigned char u8;

static long sc(long n, long a, long b, long c, long d)
{
	register long x0 asm("x0") = a;
	register long x1 asm("x1") = b;
	register long x2 asm("x2") = c;
	register long x3 asm("x3") = d;
	register long x8 asm("x8") = n;
	asm volatile("svc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3), "r"(x8) : "memory");
	return x0;
}

static void putstr(const char *s)
{
	long n = 0;
	while (s[n])
		n++;
	sc(64, 1, (long)s, n, 0);
}

static void puthex(unsigned v)
{
	static const char hx[] = "0123456789abcdef";
	char b[11];
	int i;
	b[0] = '0'; b[1] = 'x';
	for (i = 0; i < 8; i++)
		b[2 + i] = hx[(v >> (28 - 4 * i)) & 0xf];
	b[10] = 0;
	putstr(b);
}

struct termios {
	u32 c_iflag, c_oflag, c_cflag, c_lflag;
	u8 c_line;
	u8 c_cc[19];
};

static u8 buf[16384];
static const char outpath[] = "/tmp/rootfs.tar.gz";

void _start(void)
{
	struct termios t, orig;
	unsigned char hdr[8];
	u64 total = 0, want = 0;
	long fd;
	int i, got;
	u32 ifl, ofl, lfl;

	/* raw mode */
	if (sc(29, 0, 0x5401 /* TCGETS */, (long)&orig, 0) == 0) {
		t = orig;
		t.c_iflag &= ~0x0d35u; /* IGNBRK|BRKINT|PARMRK|ISTRIP|INLCR|IGNCR|ICRNL|IXON */
		t.c_oflag &= ~0x0001u; /* OPOST */
		t.c_lflag &= ~0x8a3bu; /* ISIG|ICANON|ECHO|ECHOE|ECHOK|ECHONL|IEXTEN|ECHOCTL|ECHOKE */
		t.c_cc[5] = 0; /* VTIME */
		t.c_cc[6] = 1; /* VMIN */
		sc(29, 0, 0x5402 /* TCSETS */, (long)&t, 0);
	}

	fd = sc(56, -100, (long)outpath, 0x241 /* O_WRONLY|O_CREAT|O_TRUNC */, 420 /* 0644 */);
	if (fd < 0) {
		putstr("rxfile: open fail ");
		putstr(outpath);
		putstr(" err=");
		puthex((unsigned)fd);
		putstr("\n");
		sc(94, 1, 0, 0, 0);
	}

	/* read 8-byte length */
	i = 0;
	while (i < 8) {
		long r = sc(63, 0, (long)(hdr + i), 8 - i, 0);
		if (r <= 0) {
			putstr("rxfile: hdr read fail\n");
			sc(94, 2, 0, 0, 0);
		}
		i += (int)r;
	}
	for (i = 7; i >= 0; i--)
		want = (want << 8) | hdr[i];
	putstr("rxfile: want=");
	puthex((unsigned)want);
	putstr("\n");

	while (total < want) {
		u64 left = want - total;
		long chunk = left < sizeof(buf) ? (long)left : (long)sizeof(buf);
		long r = sc(63, 0, (long)buf, chunk, 0);
		if (r <= 0) {
			if (r == -4 /* EINTR */)
				continue;
			putstr("rxfile: read fail at ");
			puthex((unsigned)total);
			putstr("\n");
			break;
		}
		got = (int)r;
		i = 0;
		while (i < got) {
			long w = sc(64, fd, (long)(buf + i), got - i, 0);
			if (w <= 0) {
				if (w == -4)
					continue;
				putstr("rxfile: write fail\n");
				sc(94, 3, 0, 0, 0);
			}
			i += (int)w;
		}
		total += (u64)got;
		if ((total & 0x3fffff) < 16384) {
			putstr("rxfile: ");
			puthex((unsigned)total);
			putstr("\n");
		}
	}
	sc(57, fd, 0, 0, 0);
	/* restore tty */
	sc(29, 0, 0x5402, (long)&orig, 0);
	putstr(total == want ? "rxfile: OK\n" : "rxfile: SHORT\n");
	sc(94, total == want ? 0 : 4, 0, 0, 0);
}
