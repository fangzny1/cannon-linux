/* Freestanding arm64 helper: bring up LM36273 LCD bias/backlight on /dev/i2c-7 (addr 0x11).
 * Writes the vendor lm36273_bl_bias_conf() registers then lm36273_bias_enable(1, 5).
 */
typedef unsigned long u64;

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
	static const char hex[] = "0123456789abcdef";
	char b[11];
	int i;
	b[0] = '0';
	b[1] = 'x';
	for (i = 0; i < 8; i++)
		b[2 + i] = hex[(v >> (28 - 4 * i)) & 0xf];
	b[10] = 0;
	putstr(b);
}

static void putdec(long v)
{
	char b[24];
	int i = 23;
	b[23] = 0;
	if (v < 0) {
		v = -v;
		b[--i] = '-';
	}
	if (v == 0)
		b[--i] = '0';
	while (v > 0) {
		b[--i] = '0' + (v % 10);
		v /= 10;
	}
	putstr(&b[i]);
}

static int fd = -1;
static const char devpath[] = "/dev/i2c-7";

static int wr(unsigned char reg, unsigned char val)
{
	unsigned char buf[2];
	long r;
	buf[0] = reg;
	buf[1] = val;
	r = sc(64, fd, (long)buf, 2, 0);
	if (r != 2) {
		putstr("wr fail reg=");
		puthex(reg);
		putstr(" val=");
		puthex(val);
		putstr(" ret=");
		putdec(r);
		putstr("\n");
		return -1;
	}
	return 0;
}

static void msleep(long ms)
{
	unsigned long ts[2];
	ts[0] = ms / 1000;
	ts[1] = (ms % 1000) * 1000000UL;
	sc(101, (long)ts, 0, 0, 0);
}

struct i2c_msg {
	unsigned short addr;
	unsigned short flags;
	unsigned short len;
	unsigned char *buf;
};
struct i2c_rdwr_data {
	struct i2c_msg *msgs;
	unsigned int nmsgs;
};

static void rdreg(unsigned char reg)
{
	unsigned char val = 0xaa;
	struct i2c_msg msgs[2];
	struct i2c_rdwr_data data;
	long r;

	msgs[0].addr = 0x11;
	msgs[0].flags = 0;
	msgs[0].len = 1;
	msgs[0].buf = &reg;
	msgs[1].addr = 0x11;
	msgs[1].flags = 1; /* I2C_M_RD */
	msgs[1].len = 1;
	msgs[1].buf = &val;
	data.msgs = msgs;
	data.nmsgs = 2;
	r = sc(29, fd, 0x0707 /* I2C_RDWR */, (long)&data, 0);
	putstr("read reg=");
	puthex(reg);
	putstr(" val=");
	puthex(val);
	putstr(" ret=");
	putdec(r);
	putstr("\n");
}

void _start(void)
{
	long r;

	putstr("lm36273on: open i2c-7\n");
	fd = sc(56, -100, (long)devpath, 2 /* O_RDWR */, 0);
	if (fd < 0) {
		putstr("open fail ");
		putdec(fd);
		putstr("\n");
		sc(94, 1, 0, 0, 0);
	}
	r = sc(29, fd, 0x0703 /* I2C_SLAVE */, 0x11, 0);
	putstr("I2C_SLAVE -> ");
	putdec(r);
	putstr("\n");
	/* lm36273_bl_bias_conf() */
	wr(0x02, 0x60); /* BC1: disable PWM */
	wr(0x03, 0x85); /* BC2: disable dimming */
	wr(0x0c, 0x24); /* BIAS_BOOST */
	wr(0x0d, 0x1e); /* VPOS +5.5V */
	wr(0x0e, 0x1e); /* VNEG -5.5V */
	/* lm36273_bias_enable(1, 5) */
	wr(0x09, 0x9c);
	msleep(5);
	wr(0x09, 0x9e);
	/* backlight: mid brightness (~1024/2047), enable */
	wr(0x04, 0x00); /* BB_LSB = 1024 & 7 */
	wr(0x05, 0x80); /* BB_MSB = 1024 >> 3 */
	wr(0x08, 0x17); /* BL_ENABLE */
	wr(0x03, 0xcd); /* BC2: dimming mode */
	rdreg(0x01);
	rdreg(0x02);
	rdreg(0x03);
	rdreg(0x08);
	rdreg(0x09);
	rdreg(0x0c);
	rdreg(0x0d);
	rdreg(0x0e);
	putstr("lm36273on: done\n");
	sc(94, 0, 0, 0, 0);
}
