/* Minimal PID 1 init for sc6531e-linux (SC6531E ARM926EJ-S).
 * Spawns two independent interactive shells:
 *   - USB bulk console (/dev/ttySC0, fallback /dev/console) for desktop -d / usb_term
 *   - Standalone pocket terminal (/dev/ttyLCD0, 31x26) for built-in keypad
 */
#include "pico.h"

static int spawn_shell(const char *dev, const char *fallback,
		       char *const sh_argv[], const char *const envp[])
{
	int pid = vfork();

	if (pid == 0) {
		int fd = sys(NR_open, dev, 2 | 0400 /* O_RDWR | O_NOCTTY */, 0);
		if (fd < 0 && fallback)
			fd = sys(NR_open, fallback, 2 | 0400, 0);
		if (fd < 0)
			sys(NR_exit, 127);
		sys(NR_setsid);
		sys(NR_dup2, fd, 0);
		sys(NR_dup2, fd, 1);
		sys(NR_dup2, fd, 2);
		if (fd > 2)
			sys(NR_close, fd);
		sys(NR_ioctl, 0, 0x540e /* TIOCSCTTY */, 1);
		sys(NR_execve, "/bin/sh", sh_argv, envp);
		sys(NR_exit, 127);
	}
	return pid;
}

int init_it2163_main(int argc, char **argv)
{
	static char *const usb_argv[] = { "/bin/sh", "-i", NULL };
	static char *const lcd_argv[] = { "/bin/sh", NULL };
	static const char *const usb_envp[] = {
		"PATH=/bin:/usr/bin",
		"HOME=/root",
		"TERM=xterm-256color",
		"COLORTERM=truecolor",
		"PS1=root@sc6531e:~# ",
		NULL
	};
	static const char *const lcd_envp[] = {
		"PATH=/bin:/usr/bin",
		"HOME=/root",
		"TERM=vt100",
		"COLUMNS=31",
		"LINES=26",
		"PS1=# ",
		NULL
	};
	int fd, usb_pid = -1, lcd_pid = -1;
	(void)argc;
	(void)argv;

	sys(NR_mount, "proc", "/proc", "proc", 0, NULL);
	sys(NR_mount, "tmpfs", "/tmp", "tmpfs", 0, "size=512k");
	sys(NR_sethostname, "sc6531e", 7);
	sys(NR_chdir, "/root");

	/* Dim backlight to a comfortable level once Linux has booted cleanly. */
	fd = sys(NR_open, "/proc/backlight", 1 /* O_WRONLY */, 0);
	if (fd >= 0) {
		sys(NR_write, fd, "25\n", 3);
		sys(NR_close, fd);
	}

	usb_pid = spawn_shell("/dev/ttySC0", "/dev/console", usb_argv, usb_envp);
	lcd_pid = spawn_shell("/dev/ttyLCD0", NULL, lcd_argv, lcd_envp);

	for (;;) {
		int st = 0;
		int w = sys(NR_wait4, -1, &st, 0, NULL);

		if (w < 0) {
			nap(500);
			continue;
		}
		if (w == usb_pid) {
			if ((st & 0x7f) || ((st >> 8) & 0xff) == 127)
				nap(1000);
			usb_pid = spawn_shell("/dev/ttySC0", "/dev/console", usb_argv, usb_envp);
		} else if (w == lcd_pid) {
			if ((st & 0x7f) || ((st >> 8) & 0xff) == 127)
				nap(1000);
			lcd_pid = spawn_shell("/dev/ttyLCD0", NULL, lcd_argv, lcd_envp);
		}
		if (usb_pid < 0 || lcd_pid < 0)
			nap(1000);
	}
}

__asm__(
	".pushsection .rodata.applets,\"a\"\n"
	".balign 4\n"
	".global applets\n"
	"applets: .word 9f-., init_it2163_main-., 0, 0\n"
	"9: .asciz \"init\"\n"
	".popsection\n"
);
