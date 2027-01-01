/* pwm, uart: the peripherals driven directly from the command line. Included by tools.c. */
#define PWM 0x400a8000u
static int pin(const char *s) { u32 p = num(s, NULL); if (s[0] < '0' || s[0] > '9' || p > 28 || (p > 22 && p < 26)) { ps("the pin must be 0-22 or 26-28\n"); return -1; } return p; }
static void route(u32 p, u32 func, u32 pad) { R32(PADS_BANK0 + 4 + p * 4) = pad; R32(IO_BANK0 + p * 8 + 4) = func; }

int pwm_main(int c, char **v)
{
	int p, servo = c == 4 && !strcmp(v[2], "servo"); u32 s, f, duty, div, top, level;
	if (c != 4 && !(c == 3 && !strcmp(v[2], "off"))) { ps("usage: pwm PIN HERTZ PERCENT\n       pwm PIN servo DEGREES     50 Hz, 0-180\n       pwm PIN off\neven and odd neighbours (14 and 15) share one frequency\n"); return 1; }
	if ((p = pin(v[1])) < 0) return 1;
	s = PWM + (p >> 1 & 7) * 20;
	if (c == 3) { route(p, 5, 0x52); R32(SIO + 0x20) = 1u << p; R32(SIO + 0x38) = 1u << p; return 0; }
	f = servo ? 50 : num(v[2], NULL); duty = num(v[3], NULL);
	if (!f || f > 37500000 || duty > (servo ? 180 : 100)) return fail("pwm", 22);
	div = (150000000u / 4096 + f - 1) / f; if (div < 16) div = 16;	/* sixteenths; the counter has 16 bits */
	if (div > 4095) { ps("pwm: 9 Hz is the lowest\n"); return 1; }
	top = (u32)(150000000ull * 16 / div) / f - 1; if (top > 65535) top = 65535;
	level = servo ? (top + 1) / 40 + (top + 1) / 10 * duty / 180 : (u32)((u64)(top + 1) * duty / 100);	/* servo: 0.5 to 2.5 ms */
	R32(s + 4) = div; R32(s + 16) = top;
	R32(s + 12) = p & 1 ? (R32(s + 12) & 0xffff) | level << 16 : (R32(s + 12) & ~0xffffu) | level;
	R32(s) = 1; route(p, 4, 0x52);
	return 0;
}

/* uart BAUD [PIN]: talks through a serial port until Ctrl-C, or until the input ends and the line is quiet */
int uart_main(int c, char **v)
{
	struct { int fd; short ev, re; } p = { 0, 1, 0 }; int t = c > 2 ? pin(v[2]) : 0, open = 1; u32 b, baud, div, n, quiet = 0, last, now, was = 0;
	if (c < 2 || c > 3 || t < 0 || (t & 3) || !(baud = num(v[1], NULL))) { ps("usage: uart BAUD [PIN]   sends on PIN (0, 4, 8, 12, 16), receives on the next one; default 0\n"); return 1; }
	b = (t >> 2 & 3) == 0 || (t >> 2 & 3) == 3 ? 0x40070000 : 0x40078000;
	route(t, 2, 0x52); route(t + 1, 2, 0x5a);
	div = (u32)(150000000ull * 4 / baud); R32(b + 0x30) = 0; R32(b + 0x24) = div >> 6; R32(b + 0x28) = div & 63; R32(b + 0x2c) = 3 << 5 | 1 << 4; R32(b + 0x30) = 1 | 3 << 8;
	for (last = R32(0x400b0028); open || quiet < 1000000; last = now) {
		for (n = 0; n < 1024 && !(R32(b + 0x18) & 1 << 4); n++) scratch[n] = R32(b);
		now = R32(0x400b0028);
		if (n) sys(NR_write, 1, scratch, n), quiet = 0; else quiet += now - last;
		if (open && now - was > 2000 && !(was = now, 0) && sys(NR_poll, &p, 1, 0) > 0) {
			long k = sys(NR_read, 0, scratch, 1024), i; if (k <= 0) { open = 0; quiet = 0; continue; }
			for (i = 0; i < k; i++) { while (R32(b + 0x18) & 1 << 5) ; R32(b) = scratch[i]; }
		}
	}
	return 0;
}
