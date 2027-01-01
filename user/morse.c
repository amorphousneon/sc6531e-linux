/* Torch / KPLED blinker and ITU Morse encoder.
 * Default target: /proc/torch (1/0). Flags: --kpled, --both, -b, --wpm N, --loop.
 */
#include "pico.h"

static volatile int g_stop;

static void on_sig(int sig)
{
	(void)sig;
	g_stop = 1;
}

static const char *const morse_az[26] = {
	".-", "-...", "-.-.", "-..", ".", "..-.", "--.", "....", "..", ".---",
	"-.-", ".-..", "--", "-.", "---", ".--.", "--.-", ".-.", "...", "-",
	"..-", "...-", ".--", "-..-", "-.--", "--.."
};

static const char *const morse_09[10] = {
	"-----", ".----", "..---", "...--", "....-",
	".....", "-....", "--...", "---..", "----."
};

static const char *morse_sym(unsigned char c)
{
	if (c >= 'a' && c <= 'z')
		c -= 32;
	if (c >= 'A' && c <= 'Z')
		return morse_az[c - 'A'];
	if (c >= '0' && c <= '9')
		return morse_09[c - '0'];
	switch (c) {
	case '.': return ".-.-.-";
	case ',': return "--..--";
	case '?': return "..--..";
	case '/': return "-..-.";
	case '-': return "-....-";
	default:  return 0;
	}
}

static void write_ctrl(const char *path, const char *val, u32 len)
{
	int fd = (int)sys(NR_open, path, 1 /* O_WRONLY */, 0);
	if (fd >= 0) {
		sys(NR_write, fd, val, len);
		sys(NR_close, fd);
	}
}

static void set_leds(int use_torch, int use_kpled, int use_bl, int on)
{
	if (use_torch)
		write_ctrl("/proc/torch", on ? "1\n" : "0\n", 2);
	if (use_kpled)
		write_ctrl("/proc/kpled", on ? "15\n" : "0\n", on ? 3 : 2);
	if (use_bl)
		write_ctrl("/proc/backlight", on ? "80\n" : "0\n", on ? 3 : 2);
}

static void read_bl_saved(char *out, u32 cap)
{
	int fd = (int)sys(NR_open, "/proc/backlight", 0 /* O_RDONLY */, 0);
	if (fd >= 0) {
		long n = sys(NR_read, fd, out, cap - 1);
		sys(NR_close, fd);
		if (n > 0) {
			out[n] = 0;
			return;
		}
	}
	memcpy(out, "25\n", 4);
}

static void nap_ms(u32 ms)
{
	while (ms > 0 && !g_stop) {
		u32 step = ms > 25u ? 25u : ms;
		nap(step);
		ms -= step;
	}
}

static void pulse(int ut, int uk, int ub, u32 on_ms, u32 off_ms)
{
	if (g_stop)
		return;
	set_leds(ut, uk, ub, 1);
	nap_ms(on_ms);
	set_leds(ut, uk, ub, 0);
	if (off_ms)
		nap_ms(off_ms);
}

static void play_raw(int ut, int uk, int ub, const char *s, u32 dot)
{
	for (int i = 0; s[i] && !g_stop; i++) {
		char ch = s[i];
		if (ch == '.') {
			pulse(ut, uk, ub, dot, dot);
		} else if (ch == '-') {
			pulse(ut, uk, ub, dot * 3u, dot);
		} else if (ch == ' ') {
			nap_ms(dot * 2u);
		} else if (ch == '/') {
			nap_ms(dot * 6u);
		}
	}
}

static void play_text(int ut, int uk, int ub, int argc, char **argv, int start, u32 dot)
{
	int need_word_gap = 0;
	for (int i = start; i < argc && !g_stop; i++) {
		const char *s = argv[i];
		if (need_word_gap)
			nap_ms(dot * 7u);
		need_word_gap = 1;
		for (int j = 0; s[j] && !g_stop; j++) {
			const char *pat;
			if (s[j] == ' ') {
				nap_ms(dot * 7u);
				continue;
			}
			pat = morse_sym((unsigned char)s[j]);
			if (!pat)
				continue;
			for (int k = 0; pat[k] && !g_stop; k++) {
				if (k)
					nap_ms(dot);
				pulse(ut, uk, ub, pat[k] == '-' ? dot * 3u : dot, 0);
			}
			if (s[j + 1] && s[j + 1] != ' ')
				nap_ms(dot * 3u);
		}
	}
}

static u32 parse_u32(const char *p)
{
	u32 v = 0;
	while (*p >= '0' && *p <= '9')
		v = v * 10u + (u32)(*p++ - '0');
	return v;
}

static void morse_usage(void)
{
	ps("usage: morse [FLAGS] <MODE|TEXT...>\n"
	   "flags:\n"
	   "  --kpled    drive /proc/kpled (15/0)\n"
	   "  --both     drive torch + kpled\n"
	   "  -b         drive /proc/backlight\n"
	   "  --wpm N    speed 1..40 (default 12)\n"
	   "  --loop     repeat text/raw\n"
	   "modes:\n"
	   "  sos | beacon | blink | fast | strobe\n"
	   "  double | heartbeat | random | on | off\n"
	   "  raw \"... --- ...\" | text MSG...\n");
}

int morse_main(int argc, char **argv)
{
	int i = 1, use_torch = 1, use_kpled = 0, use_bl = 0, loop = 0;
	u32 wpm = 12u, dot, rng = 0x13579bdfu;
	char saved_bl[16];
	u32 sa_on[5] = { (u32)on_sig, 0, 0, 0, 0 };
	u32 sa_dfl[5] = { 0, 0, 0, 0, 0 };
	const char *mode;

	g_stop = 0;
	while (i < argc && argv[i][0] == '-') {
		if (!strcmp(argv[i], "-h") || !strcmp(argv[i], "--help")) {
			morse_usage();
			return 0;
		} else if (!strcmp(argv[i], "--kpled")) {
			use_torch = 0;
			use_kpled = 1;
			i++;
		} else if (!strcmp(argv[i], "--both")) {
			use_torch = 1;
			use_kpled = 1;
			i++;
		} else if (!strcmp(argv[i], "-b")) {
			use_torch = 0;
			use_kpled = 0;
			use_bl = 1;
			i++;
		} else if (!strcmp(argv[i], "--loop")) {
			loop = 1;
			i++;
		} else if (!strcmp(argv[i], "--wpm") && i + 1 < argc) {
			wpm = parse_u32(argv[++i]);
			if (wpm < 1u)
				wpm = 1u;
			if (wpm > 40u)
				wpm = 40u;
			i++;
		} else if (!strcmp(argv[i], "--")) {
			i++;
			break;
		} else {
			morse_usage();
			return 1;
		}
	}
	if (i >= argc) {
		morse_usage();
		return 1;
	}

	dot = 1200u / wpm;
	mode = argv[i];
	if (!strcmp(mode, "on")) {
		set_leds(use_torch, use_kpled, use_bl, 1);
		return 0;
	}
	if (!strcmp(mode, "off")) {
		set_leds(use_torch, use_kpled, use_bl, 0);
		return 0;
	}

	if (use_bl)
		read_bl_saved(saved_bl, sizeof(saved_bl));

	sys(NR_sigaction, 2 /* SIGINT */, sa_on, 0, 8);
	sys(NR_sigaction, 15 /* SIGTERM */, sa_on, 0, 8);

	if (!strcmp(mode, "sos")) {
		while (!g_stop) {
			play_raw(use_torch, use_kpled, use_bl, "... --- ...", dot);
			nap_ms(dot * 7u);
		}
	} else if (!strcmp(mode, "beacon")) {
		while (!g_stop)
			pulse(use_torch, use_kpled, use_bl, 60u, 1440u);
	} else if (!strcmp(mode, "blink")) {
		while (!g_stop)
			pulse(use_torch, use_kpled, use_bl, 500u, 500u);
	} else if (!strcmp(mode, "fast")) {
		while (!g_stop)
			pulse(use_torch, use_kpled, use_bl, 100u, 100u);
	} else if (!strcmp(mode, "strobe")) {
		while (!g_stop)
			pulse(use_torch, use_kpled, use_bl, 40u, 40u);
	} else if (!strcmp(mode, "double")) {
		while (!g_stop) {
			pulse(use_torch, use_kpled, use_bl, 50u, 80u);
			pulse(use_torch, use_kpled, use_bl, 50u, 800u);
		}
	} else if (!strcmp(mode, "heartbeat")) {
		while (!g_stop) {
			pulse(use_torch, use_kpled, use_bl, 70u, 110u);
			pulse(use_torch, use_kpled, use_bl, 70u, 750u);
		}
	} else if (!strcmp(mode, "random")) {
		while (!g_stop) {
			u32 on_ms, off_ms;
			rng ^= rng << 13;
			rng ^= rng >> 17;
			rng ^= rng << 5;
			on_ms = 25u + (rng % 160u);
			rng ^= rng << 13;
			rng ^= rng >> 17;
			rng ^= rng << 5;
			off_ms = 25u + (rng % 220u);
			pulse(use_torch, use_kpled, use_bl, on_ms, off_ms);
		}
	} else if (!strcmp(mode, "raw")) {
		if (i + 1 >= argc) {
			set_leds(use_torch, use_kpled, use_bl, 0);
			morse_usage();
			return 1;
		}
		do {
			play_raw(use_torch, use_kpled, use_bl, argv[i + 1], dot);
			if (loop)
				nap_ms(dot * 7u);
		} while (loop && !g_stop);
	} else {
		int start = !strcmp(mode, "text") ? i + 1 : i;
		if (start >= argc) {
			morse_usage();
			return 1;
		}
		do {
			play_text(use_torch, use_kpled, use_bl, argc, argv, start, dot);
			if (loop)
				nap_ms(dot * 7u);
		} while (loop && !g_stop);
	}

	set_leds(use_torch, use_kpled, use_bl, 0);
	if (use_bl)
		write_ctrl("/proc/backlight", saved_bl, strlen(saved_bl));
	sys(NR_sigaction, 2, sa_dfl, 0, 8);
	sys(NR_sigaction, 15, sa_dfl, 0, 8);
	return 0;
}

static int print_proc_val(const char *path)
{
	char buf[16];
	int fd = (int)sys(NR_open, path, 0 /* O_RDONLY */, 0);
	long n;

	if (fd < 0)
		return fail(path, fd);
	n = sys(NR_read, fd, buf, sizeof(buf) - 1);
	sys(NR_close, fd);
	if (n < 0)
		return fail(path, n);
	buf[n] = 0;
	ps(buf);
	return 0;
}

int torch_main(int argc, char **argv)
{
	if (argc < 2)
		return print_proc_val("/proc/torch");
	if (!strcmp(argv[1], "-h") || !strcmp(argv[1], "--help")) {
		ps("usage: torch [-on|on|1|-off|off|0]\n");
		return 0;
	}
	if (!strcmp(argv[1], "-on") || !strcmp(argv[1], "on") || !strcmp(argv[1], "1")) {
		write_ctrl("/proc/torch", "1\n", 2);
		return 0;
	}
	if (!strcmp(argv[1], "-off") || !strcmp(argv[1], "off") || !strcmp(argv[1], "0")) {
		write_ctrl("/proc/torch", "0\n", 2);
		return 0;
	}
	ps("usage: torch [-on|on|1|-off|off|0]\n");
	return 1;
}

int keypad_main(int argc, char **argv)
{
	const char *p;
	char buf[8];
	u32 val = 0;
	int n = 0;

	if (argc < 2)
		return print_proc_val("/proc/kpled");
	p = argv[1];
	if (!strcmp(p, "-h") || !strcmp(p, "--help")) {
		ps("usage: keypad [-on|on|-off|off|0..15]\n");
		return 0;
	}
	if (!strcmp(p, "-on") || !strcmp(p, "on")) {
		write_ctrl("/proc/kpled", "15\n", 3);
		return 0;
	}
	if (!strcmp(p, "-off") || !strcmp(p, "off")) {
		write_ctrl("/proc/kpled", "0\n", 2);
		return 0;
	}
	if (!*p) {
		ps("usage: keypad [-on|on|-off|off|0..15]\n");
		return 1;
	}
	for (const char *q = p; *q; q++) {
		if (*q < '0' || *q > '9') {
			ps("usage: keypad [-on|on|-off|off|0..15]\n");
			return 1;
		}
		val = val * 10u + (u32)(*q - '0');
	}
	if (val > 15u) {
		ps("usage: keypad [-on|on|-off|off|0..15]\n");
		return 1;
	}
	if (val >= 10u) {
		buf[n++] = '1';
		buf[n++] = (char)('0' + (val - 10u));
	} else {
		buf[n++] = (char)('0' + val);
	}
	buf[n++] = '\n';
	write_ctrl("/proc/kpled", buf, (u32)n);
	return 0;
}
