// SPDX-License-Identifier: GPL-2.0
/*
 * Spreadtrum SC6531E (itel it2163) interactive 31x26 LCD TTY (/dev/ttyLCD0),
 * early boot printk console, and hardware keypad matrix driver with multi-tap.
 *
 * - Reuses the live LCDC (0x20D00000) + SPI1 (0x69000000) panel and shared
 *   40 KB RGB565 framebuffer at 0x043F6000 initialized by boot/main.c.
 * - Normal runtime flushes run from a workqueue under a mutex (IRQs enabled!)
 *   so SPI1 LCD transfers never starve USB interrupts.
 * - Reads the exact firmware keypad matrix extracted by boot/main.c into
 *   internal SRAM (0x40007F00, magic "KPD1").
 * - Feeds decoded keys + SMS multi-tap directly into /dev/ttyLCD0's tty_port
 *   (zero CONFIG_INPUT / evdev bloat).
 */
#include <linux/console.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timer.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/workqueue.h>

#define LCDC_BASE_ADDR		0x20d00000u
#define LCDC_CTRL		0x00
#define LCDC_DISP_SIZE		0x04
#define LCDC_IMG_CTRL		0x20
#define LCDC_IMG_YBASE		0x24
#define LCDC_IMG_SIZE		0x2c
#define LCDC_IMG_PITCH		0x30
#define LCDC_IMG_DISPXY		0x34
#define LCDC_CAP_BASE		0xe4
#define LCDC_IRQ_EN		0x110
#define LCDC_IRQ_CLR		0x114
#define LCDC_IRQ_RAW		0x11c

#define LCM_REG_BASE_ADDR	0x20800000u
#define LCM_DATA_BASE_ADDR	0x60000000u

#define PIN_SPI1_CLK_ADDR	0x8c00013cu
#define SPI1_BASE_ADDR		0x69000000u
#define SPI_STS2		0x34
#define SPI_CTL8		0x54
#define SPI_CTL9		0x58
#define SPI_CTL12		0x64

#define APB_PWR_EN_ADDR		0x8b0010a8u
#define KEYPAD_BASE_ADDR	0x87000000u
#define KPD_CTRL		0x00
#define KPD_INT_EN		0x04
#define KPD_INT_RAW		0x08
#define KPD_INT_CLR		0x10
#define KPD_POLARITY		0x18
#define KPD_DEBOUNCE		0x1c
#define KPD_CLK_DIVIDE		0x28
#define KPD_KEY_STATUS		0x2c

#define KPD_SRAM_ADDR		0x40007f00u
#define KPD_MAGIC		0x4b504431u	/* "KPD1" */

#define SHARED_FB_ADDR		0x043f6000u
#define SHARED_FB_SIZE		(128u * 160u * 2u)

#define MAX_COLS		31u
#define MAX_ROWS		26u
#define SB_LINES		96u	/* 96*31*(1+2) = 8928 B scrollback ring */

#include "mini_font.h"

/* Hardware register state */
static void __iomem *lcdc_base;
static void __iomem *spi_base;
static void __iomem *lcm_reg_base;
static void __iomem *lcm_data_base;
static void __iomem *kpd_base;
static u16 __iomem *fb_mem;
static u32 fb_w, fb_h, fb_cols, fb_rows, lcm_cs;
static int lcdcon_ready, lcd_inflight;
static DEFINE_MUTEX(lcd_hw_mutex);

/* Text cell buffer protected by a fast spinlock (never held across SPI flush) */
static DEFINE_SPINLOCK(lcd_buf_lock);
static char lcd_chars[MAX_ROWS][MAX_COLS];
static u16 lcd_fg[MAX_ROWS][MAX_COLS];
static char sb_chars[SB_LINES][MAX_COLS];
static u16 sb_fg[SB_LINES][MAX_COLS];
static u32 sb_head, sb_count, scroll_off;
static int alt_screen;
static u16 cur_fg = 0xffffu;
static u32 cur_x, cur_y;
static u32 saved_x, saved_y;
static int lcd_dirty;
static int lcd_tty_active;
static int cursor_on = 1;
static int dsr_pending;
static u32 dsr_row, dsr_col;

/* Minimal CSI escape parser for /bin/sh line editing */
enum { ESC_NONE = 0, ESC_SEEN, ESC_CSI };
static int esc_state, esc_priv;
static u32 esc_p[2], esc_np, esc_cur;

/* Deferred flush + cursor blink timers */
static struct work_struct lcd_flush_work;
static struct timer_list lcd_cursor_timer;

/* /dev/ttyLCD0 state */
static struct tty_driver *sc_lcd_tty_drv;
static struct tty_port sc_lcd_tty_port;
static int sc_lcd_tty_open_cnt;

/* Keypad matrix + SMS multi-tap state */
static struct timer_list kpd_timer;
static u8 kpd_map[64];
static u8 kpd_down[64];
static u32 kpd_magic, kpd_rows_mask, kpd_cols_mask;
static u32 kpd_ticks, cur_ticks, kpd_last_ev, kpd_last_st, kpd_last_idx, kpd_last_code;
static int kpd_ready;
static int kpd_mode;		/* 0 = abc, 1 = ABC, 2 = 123 */
static u8 mt_key;		/* 0 = none */
static u8 mt_idx;
static unsigned long mt_last_jiffies;
static int rsoft_down;
static int rsoft_long_fired;
static unsigned long rsoft_press_jiffies;

static void lcdcon_lcm_ramwr(void)
{
	u32 n = 50000;

	if (!lcm_reg_base || !lcm_data_base)
		return;
	while ((readl_relaxed(lcm_reg_base) & 2u) && --n)
		cpu_relax();
	writel_relaxed(1u, lcm_reg_base + 0x10u + (lcm_cs << 4));
	n = 50000;
	while ((readl_relaxed(lcm_reg_base) & 2u) && --n)
		cpu_relax();
	writew_relaxed(0x2cu, lcm_data_base);
	n = 50000;
	while ((readl_relaxed(lcm_reg_base) & 2u) && --n)
		cpu_relax();
	writel_relaxed(0x28u, lcm_reg_base + 0x10u + (lcm_cs << 4));
}

static void lcdcon_flush_hw(void)
{
	u32 n, len;

	if (!lcdcon_ready)
		return;
	if (lcd_inflight) {
		n = 100000;
		while (((readl_relaxed(lcdc_base + LCDC_IRQ_RAW) & 1u) == 0u) && --n)
			cpu_relax();
		writel_relaxed(readl_relaxed(lcdc_base + LCDC_IRQ_CLR) | 1u,
			       lcdc_base + LCDC_IRQ_CLR);
		lcd_inflight = 0;
	}
	wmb();
	if (spi_base) {
		len = fb_w * fb_h;
		n = 50000;
		while (!(readl_relaxed(spi_base + SPI_STS2) & BIT(7)) && --n)
			cpu_relax();
		n = 50000;
		while ((readl_relaxed(spi_base + SPI_STS2) & BIT(8)) && --n)
			cpu_relax();
		writel_relaxed((readl_relaxed(spi_base + SPI_CTL8) & ~0x3ffu) | (len >> 16),
			       spi_base + SPI_CTL8);
		writel_relaxed((readl_relaxed(spi_base + SPI_CTL9) & ~0xffffu) | (len & 0xffffu),
			       spi_base + SPI_CTL9);
		writel_relaxed(readl_relaxed(spi_base + SPI_CTL12) | 2u,
			       spi_base + SPI_CTL12);
	} else {
		lcdcon_lcm_ramwr();
	}
	writel_relaxed(readl_relaxed(lcdc_base + LCDC_IRQ_CLR) | 1u,
		       lcdc_base + LCDC_IRQ_CLR);
	writel_relaxed(readl_relaxed(lcdc_base + LCDC_IRQ_EN) | 1u,
		       lcdc_base + LCDC_IRQ_EN);
	writel_relaxed(readl_relaxed(lcdc_base + LCDC_CTRL) | 1u | 8u,
		       lcdc_base + LCDC_CTRL);
	lcd_inflight = 1;
}

static void lcdcon_glyph(u32 cx, u32 cy, char c, u16 fg, u16 bg)
{
	u32 x = cx * 4u + 1u;
	u32 y = cy * 6u + 1u;
	u32 idx = ((unsigned char)c >= 32 && (unsigned char)c < 127)
		? ((unsigned char)c - 32) : 0;
	u32 r, col;

	for (r = 0; r < 5; r++) {
		unsigned char bits = mini_font3x5[idx][r];
		u32 py = y + r;

		if (py >= fb_h)
			break;
		for (col = 0; col < 3 && x + col < fb_w; col++)
			writew_relaxed((bits & (4u >> col)) ? fg : bg,
				       fb_mem + py * fb_w + x + col);
		if (x + 3 < fb_w)
			writew_relaxed(bg, fb_mem + py * fb_w + x + 3);
	}
	if (y + 5 < fb_h) {
		for (col = 0; col < 4 && x + col < fb_w; col++)
			writew_relaxed(bg, fb_mem + (y + 5) * fb_w + x + col);
	}
}

static void lcd_clear_locked(void)
{
	u32 r, c;

	for (r = 0; r < fb_rows; r++) {
		for (c = 0; c < fb_cols; c++) {
			lcd_chars[r][c] = ' ';
			lcd_fg[r][c] = 0xffffu;
		}
	}
	cur_x = 0;
	cur_y = 0;
	scroll_off = 0;
	lcd_dirty = 1;
}

static void lcd_scroll_locked(void)
{
	u32 r, c;

	if (!alt_screen) {
		memcpy(sb_chars[sb_head], lcd_chars[0], fb_cols);
		memcpy(sb_fg[sb_head], lcd_fg[0], fb_cols * sizeof(u16));
		sb_head = (sb_head + 1u) % SB_LINES;
		if (sb_count < SB_LINES)
			sb_count++;
	}
	for (r = 1; r < fb_rows; r++) {
		memcpy(lcd_chars[r - 1], lcd_chars[r], fb_cols);
		memcpy(lcd_fg[r - 1], lcd_fg[r], fb_cols * sizeof(u16));
	}
	for (c = 0; c < fb_cols; c++) {
		lcd_chars[fb_rows - 1][c] = ' ';
		lcd_fg[fb_rows - 1][c] = 0xffffu;
	}
	cur_y = fb_rows - 1;
	lcd_dirty = 1;
}

static void lcd_handle_csi_locked(char act)
{
	int p0 = esc_np > 0 ? esc_p[0] : 0;
	int p1 = esc_np > 1 ? esc_p[1] : 0;
	u32 r, c;

	switch (act) {
	case 'H':
	case 'f':
		cur_y = (p0 > 0 ? (u32)(p0 - 1) : 0u);
		cur_x = (p1 > 0 ? (u32)(p1 - 1) : 0u);
		if (cur_y >= fb_rows)
			cur_y = fb_rows - 1;
		if (cur_x >= fb_cols)
			cur_x = fb_cols - 1;
		break;
	case 'A':
		cur_y = cur_y > (u32)(p0 ? p0 : 1) ? cur_y - (u32)(p0 ? p0 : 1) : 0;
		break;
	case 'B':
		cur_y = min(fb_rows - 1, cur_y + (u32)(p0 ? p0 : 1));
		break;
	case 'C':
		cur_x = min(fb_cols - 1, cur_x + (u32)(p0 ? p0 : 1));
		break;
	case 'D':
		cur_x = cur_x > (u32)(p0 ? p0 : 1) ? cur_x - (u32)(p0 ? p0 : 1) : 0;
		break;
	case 'J':
		if (p0 == 2 || p0 == 3) {
			lcd_clear_locked();
		} else if (p0 == 0) {
			for (c = cur_x; c < fb_cols; c++) {
				lcd_chars[cur_y][c] = ' ';
				lcd_fg[cur_y][c] = 0xffffu;
			}
			for (r = cur_y + 1; r < fb_rows; r++)
				for (c = 0; c < fb_cols; c++) {
					lcd_chars[r][c] = ' ';
					lcd_fg[r][c] = 0xffffu;
				}
		}
		break;
	case 'K':
		if (p0 == 2) {
			for (c = 0; c < fb_cols; c++) {
				lcd_chars[cur_y][c] = ' ';
				lcd_fg[cur_y][c] = 0xffffu;
			}
		} else if (p0 == 1) {
			for (c = 0; c <= cur_x && c < fb_cols; c++) {
				lcd_chars[cur_y][c] = ' ';
				lcd_fg[cur_y][c] = 0xffffu;
			}
		} else {
			for (c = cur_x; c < fb_cols; c++) {
				lcd_chars[cur_y][c] = ' ';
				lcd_fg[cur_y][c] = 0xffffu;
			}
		}
		break;
	case 'm':
		if (esc_np == 0 || p0 == 0)
			cur_fg = 0xffffu;
		else if (p0 == 31 || p0 == 91)
			cur_fg = 0xf800u;
		else if (p0 == 32 || p0 == 92)
			cur_fg = 0x07e0u;
		else if (p0 == 33 || p0 == 93)
			cur_fg = 0xffe0u;
		else if (p0 == 34 || p0 == 94)
			cur_fg = 0x5d9fu;
		else if (p0 == 35 || p0 == 95)
			cur_fg = 0xf81fu;
		else if (p0 == 36 || p0 == 96)
			cur_fg = 0x07ffu;
		else if (p0 == 37 || p0 == 97)
			cur_fg = 0xffffu;
		else if (p0 == 2 || p0 == 90)
			cur_fg = 0x8410u;
		break;
	case 's':
		saved_x = cur_x;
		saved_y = cur_y;
		break;
	case 'u':
		cur_x = saved_x < fb_cols ? saved_x : fb_cols - 1;
		cur_y = saved_y < fb_rows ? saved_y : fb_rows - 1;
		break;
	case 'h':
	case 'l':
		if (esc_priv && (p0 == 1049 || p0 == 1047 || p0 == 47)) {
			alt_screen = (act == 'h');
			scroll_off = 0;
		}
		break;
	case 'n':
		if (p0 == 6) {
			dsr_row = (cur_y < fb_rows ? cur_y : fb_rows - 1) + 1u;
			dsr_col = (cur_x < fb_cols ? cur_x : fb_cols - 1) + 1u;
			dsr_pending = 1;
		}
		break;
	default:
		break;
	}
	lcd_dirty = 1;
}

static void lcd_put_char_locked(char ch)
{
	if (esc_state == ESC_SEEN) {
		if (ch == '[') {
			esc_state = ESC_CSI;
			esc_priv = 0;
			esc_p[0] = 0;
			esc_p[1] = 0;
			esc_np = 0;
			esc_cur = 0;
		} else if (ch == '7') {
			saved_x = cur_x;
			saved_y = cur_y;
			esc_state = ESC_NONE;
		} else if (ch == '8') {
			cur_x = saved_x < fb_cols ? saved_x : fb_cols - 1;
			cur_y = saved_y < fb_rows ? saved_y : fb_rows - 1;
			lcd_dirty = 1;
			esc_state = ESC_NONE;
		} else {
			esc_state = ESC_NONE;
		}
		return;
	}
	if (esc_state == ESC_CSI) {
		if (ch >= '0' && ch <= '9') {
			u32 d = (u32)(ch - '0');
			esc_cur = (esc_cur <= 6553u) ? (esc_cur * 10u + d) : 65535u;
			if (esc_np == 0)
				esc_np = 1;
			if (esc_np <= 2)
				esc_p[esc_np - 1] = esc_cur;
			return;
		}
		if (ch == ';') {
			if (esc_np == 0)
				esc_np = 1;
			esc_np++;
			esc_cur = 0;
			return;
		}
		if (ch == '?' || ch == '>') {
			if (ch == '?')
				esc_priv = 1;
			return;
		}
		esc_state = ESC_NONE;
		lcd_handle_csi_locked(ch);
		return;
	}

	switch (ch) {
	case '\x1b':
		esc_state = ESC_SEEN;
		return;
	case '\r':
		cur_x = 0;
		lcd_dirty = 1;
		return;
	case '\n':
		cur_x = 0;
		cur_y++;
		if (cur_y >= fb_rows)
			lcd_scroll_locked();
		lcd_dirty = 1;
		return;
	case '\b':
	case '\x7f':
		if (cur_x > 0) {
			cur_x--;
			lcd_chars[cur_y][cur_x] = ' ';
			lcd_fg[cur_y][cur_x] = 0xffffu;
		}
		lcd_dirty = 1;
		return;
	case '\t':
		cur_x = min(fb_cols - 1, ((cur_x / 8u) + 1u) * 8u);
		lcd_dirty = 1;
		return;
	default:
		break;
	}
	if ((unsigned char)ch < 32)
		return;
	if (cur_x >= fb_cols) {
		cur_x = 0;
		cur_y++;
		if (cur_y >= fb_rows)
			lcd_scroll_locked();
	}
	lcd_chars[cur_y][cur_x] = ch;
	lcd_fg[cur_y][cur_x] = cur_fg;
	cur_x++;
	lcd_dirty = 1;
}

static void lcd_render_to_fb_locked(u32 cx, u32 cy, int show_cur, int show_mode, int mode, u32 s_off)
{
	static const char *const tags[3] = { "[abc]", "[ABC]", "[123]" };
	static const u16 tag_fg[3] = { 0x07ffu, 0xffe0u, 0xffffu };
	char sbuf[6];
	u32 r, c, i;

	for (r = 0; r < fb_rows; r++) {
		const char *row_ch;
		const u16 *row_fg;

		if (s_off == 0u) {
			row_ch = lcd_chars[r];
			row_fg = lcd_fg[r];
		} else {
			int v = (int)fb_rows - 1 - (int)r + (int)s_off;

			if (v < (int)fb_rows) {
				int lr = (int)fb_rows - 1 - v;
				row_ch = lcd_chars[lr];
				row_fg = lcd_fg[lr];
			} else {
				u32 back = (u32)(v - (int)fb_rows);

				if (back < sb_count) {
					u32 idx = (sb_head + SB_LINES - 1u - back) % SB_LINES;
					row_ch = sb_chars[idx];
					row_fg = sb_fg[idx];
				} else {
					row_ch = NULL;
					row_fg = NULL;
				}
			}
		}
		for (c = 0; c < fb_cols; c++) {
			char ch = row_ch ? row_ch[c] : ' ';
			u16 fg = row_fg ? row_fg[c] : 0xffffu;
			u16 bg = 0x0000u;

			if (s_off == 0u && show_cur && r == cy && c == cx) {
				fg = 0x0000u;
				bg = 0x07e0u;
			}
			lcdcon_glyph(c, r, ch, fg, bg);
		}
	}
	/* Compact mode / scrollback indicator in top-right corner once /dev/ttyLCD0 is active. */
	if (show_mode && fb_cols >= 6u) {
		u32 tx = fb_cols - 5u;

		if (s_off > 0u) {
			u32 d = s_off > 99u ? 99u : s_off;
			sbuf[0] = '[';
			sbuf[1] = '^';
			sbuf[2] = '0' + (char)(d / 10u);
			sbuf[3] = '0' + (char)(d % 10u);
			sbuf[4] = ']';
			for (i = 0; i < 5u; i++)
				lcdcon_glyph(tx + i, 0u, sbuf[i], 0xffe0u, 0x001fu);
		} else {
			for (i = 0; i < 5u; i++)
				lcdcon_glyph(tx + i, 0u, tags[mode][i], tag_fg[mode], 0x2104u);
		}
	}
}

/* Process-context flush: IRQs stay ENABLED so USB is never starved! */
static void lcd_flush_work_fn(struct work_struct *w)
{
	unsigned long flags;
	u32 cx, cy, s_off;
	int show_cur, show_mode, mode, dirty;

	(void)w;
	if (!lcdcon_ready)
		return;
	mutex_lock(&lcd_hw_mutex);
	spin_lock_irqsave(&lcd_buf_lock, flags);
	dirty = lcd_dirty;
	lcd_dirty = 0;
	cx = cur_x < fb_cols ? cur_x : fb_cols - 1;
	cy = cur_y < fb_rows ? cur_y : fb_rows - 1;
	show_cur = cursor_on && lcd_tty_active;
	show_mode = lcd_tty_active;
	mode = kpd_mode;
	s_off = scroll_off;
	if (dirty)
		lcd_render_to_fb_locked(cx, cy, show_cur, show_mode, mode, s_off);
	spin_unlock_irqrestore(&lcd_buf_lock, flags);
	if (dirty)
		lcdcon_flush_hw();
	mutex_unlock(&lcd_hw_mutex);
}

static void lcd_cursor_cb(struct timer_list *t)
{
	unsigned long flags;

	(void)t;
	cur_ticks++;
	if (lcd_tty_active) {
		spin_lock_irqsave(&lcd_buf_lock, flags);
		cursor_on = !cursor_on;
		lcd_dirty = 1;
		spin_unlock_irqrestore(&lcd_buf_lock, flags);
		schedule_work(&lcd_flush_work);
	}
	mod_timer(&lcd_cursor_timer, jiffies + msecs_to_jiffies(500));
}

/* Early boot / panic printk console */
static void lcdcon_write(struct console *co, const char *s, unsigned int count)
{
	unsigned long flags;
	unsigned int i;

	(void)co;
	if (!lcdcon_ready || !count)
		return;
	/* Once the interactive keypad shell owns /dev/ttyLCD0, suppress routine
	 * kernel noise unless we are inside a crash/panic. */
	if (lcd_tty_active && !oops_in_progress)
		return;

	spin_lock_irqsave(&lcd_buf_lock, flags);
	for (i = 0; i < count; i++)
		lcd_put_char_locked(s[i]);
	if (oops_in_progress) {
		lcd_render_to_fb_locked(cur_x < fb_cols ? cur_x : fb_cols - 1,
					cur_y < fb_rows ? cur_y : fb_rows - 1,
					0, 0, kpd_mode, 0u);
		lcd_dirty = 0;
		spin_unlock_irqrestore(&lcd_buf_lock, flags);
		lcdcon_flush_hw();
		return;
	}
	lcd_dirty = 1;
	spin_unlock_irqrestore(&lcd_buf_lock, flags);
	schedule_work(&lcd_flush_work);
}

static struct console sc_lcd_console = {
	.name	= "lcd",
	.write	= lcdcon_write,
	.flags	= CON_PRINTBUFFER | CON_ENABLED,
	.index	= 0,
};

/* ---------- /dev/ttyLCD0 ---------- */
static const struct tty_port_operations sc_lcd_tty_port_ops = { };

static int sc_lcd_tty_open(struct tty_struct *tty, struct file *filp)
{
	unsigned long flags;
	struct winsize ws = { 0 };
	int ret;

	ret = tty_port_open(&sc_lcd_tty_port, tty, filp);
	if (ret)
		return ret;
	ws.ws_row = fb_rows;
	ws.ws_col = fb_cols;
	tty_do_resize(tty, &ws);
	spin_lock_irqsave(&lcd_buf_lock, flags);
	if (!sc_lcd_tty_open_cnt++) {
		lcd_tty_active = 1;
		esc_state = ESC_NONE;
		saved_x = 0;
		saved_y = 0;
		dsr_pending = 0;
		alt_screen = 0;
		sb_head = 0;
		sb_count = 0;
		scroll_off = 0;
		lcd_clear_locked();
		cursor_on = 1;
	}
	spin_unlock_irqrestore(&lcd_buf_lock, flags);
	schedule_work(&lcd_flush_work);
	return 0;
}

static void sc_lcd_tty_close(struct tty_struct *tty, struct file *filp)
{
	unsigned long flags;

	tty_port_close(&sc_lcd_tty_port, tty, filp);
	spin_lock_irqsave(&lcd_buf_lock, flags);
	if (sc_lcd_tty_open_cnt > 0 && --sc_lcd_tty_open_cnt == 0)
		lcd_tty_active = 0;
	spin_unlock_irqrestore(&lcd_buf_lock, flags);
}

static ssize_t sc_lcd_tty_write(struct tty_struct *tty, const u8 *buf, size_t count)
{
	unsigned long flags;
	size_t i;
	int send_dsr = 0;
	u32 dr = 0, dc = 0;

	(void)tty;
	if (!lcdcon_ready || !count)
		return count;
	spin_lock_irqsave(&lcd_buf_lock, flags);
	for (i = 0; i < count; i++)
		lcd_put_char_locked((char)buf[i]);
	if (dsr_pending) {
		send_dsr = 1;
		dr = dsr_row;
		dc = dsr_col;
		dsr_pending = 0;
	}
	cursor_on = 1;
	scroll_off = 0;
	spin_unlock_irqrestore(&lcd_buf_lock, flags);
	if (send_dsr && sc_lcd_tty_drv) {
		char rsp[16];
		int n = scnprintf(rsp, sizeof(rsp), "\x1b[%u;%uR", dr, dc);
		if (n > 0) {
			tty_insert_flip_string(&sc_lcd_tty_port, (const u8 *)rsp, n);
			tty_flip_buffer_push(&sc_lcd_tty_port);
		}
	}
	schedule_work(&lcd_flush_work);
	return count;
}

static unsigned int sc_lcd_tty_write_room(struct tty_struct *tty)
{
	(void)tty;
	return 4096;
}

static const struct tty_operations sc_lcd_tty_ops = {
	.open		= sc_lcd_tty_open,
	.close		= sc_lcd_tty_close,
	.write		= sc_lcd_tty_write,
	.write_room	= sc_lcd_tty_write_room,
};

/* ---------- SC6531E Keypad Matrix + SMS Multi-Tap ---------- */
static void kpd_push_bytes(const u8 *b, size_t n)
{
	if (!sc_lcd_tty_drv || !n)
		return;
	tty_insert_flip_string(&sc_lcd_tty_port, b, n);
	tty_flip_buffer_push(&sc_lcd_tty_port);
}

static void kpd_push_byte(u8 ch)
{
	kpd_push_bytes(&ch, 1);
}

static const char *kpd_multitap_seq(u8 raw, int mode)
{
	if (raw == 0x2a)	/* '*' CLI symbol cycler in ALL modes */
		return "/-._|><~:*";
	if (mode == 2)		/* '123' mode: direct digits */
		return NULL;
	switch (raw) {
	case 0x31: return ".,?!'\"-1";
	case 0x32: return mode == 0 ? "abc2" : "ABC2";
	case 0x33: return mode == 0 ? "def3" : "DEF3";
	case 0x34: return mode == 0 ? "ghi4" : "GHI4";
	case 0x35: return mode == 0 ? "jkl5" : "JKL5";
	case 0x36: return mode == 0 ? "mno6" : "MNO6";
	case 0x37: return mode == 0 ? "pqrs7" : "PQRS7";
	case 0x38: return mode == 0 ? "tuv8" : "TUV8";
	case 0x39: return mode == 0 ? "wxyz9" : "WXYZ9";
	case 0x30: return " 0";
	default:   return NULL;
	}
}

static void kpd_snap_live(void)
{
	unsigned long flags;

	if (!scroll_off)
		return;
	spin_lock_irqsave(&lcd_buf_lock, flags);
	scroll_off = 0;
	lcd_dirty = 1;
	spin_unlock_irqrestore(&lcd_buf_lock, flags);
	schedule_work(&lcd_flush_work);
}

static void kpd_handle_key(u8 raw, int down)
{
	const char *seq;
	unsigned long flags;

	/* Right softkey / Back: short press = Backspace, hold >800 ms = Ctrl+C */
	if (raw == 0x09) {
		if (down) {
			kpd_snap_live();
			mt_key = 0;
			rsoft_down = 1;
			rsoft_long_fired = 0;
			rsoft_press_jiffies = jiffies;
		} else {
			if (rsoft_down && !rsoft_long_fired)
				kpd_push_byte(0x7f);
			rsoft_down = 0;
		}
		return;
	}
	if (!down)
		return;

	switch (raw) {
	case 0x04:	/* UP: 3-line scrollback in [123] normal mode, PGUP in alt screen */
		mt_key = 0;
		if (kpd_mode == 2) {
			if (alt_screen) {
				kpd_push_bytes((const u8 *)"\x1b[5~", 4);
			} else {
				spin_lock_irqsave(&lcd_buf_lock, flags);
				if (scroll_off + 3u < sb_count)
					scroll_off += 3u;
				else
					scroll_off = sb_count;
				lcd_dirty = 1;
				spin_unlock_irqrestore(&lcd_buf_lock, flags);
				schedule_work(&lcd_flush_work);
			}
		} else {
			kpd_snap_live();
			kpd_push_bytes((const u8 *)"\x1b[A", 3);
		}
		return;
	case 0x05:	/* DOWN: 3-line scrollback in [123] normal mode, PGDN in alt screen */
		mt_key = 0;
		if (kpd_mode == 2) {
			if (alt_screen) {
				kpd_push_bytes((const u8 *)"\x1b[6~", 4);
			} else {
				spin_lock_irqsave(&lcd_buf_lock, flags);
				scroll_off = scroll_off > 3u ? scroll_off - 3u : 0u;
				lcd_dirty = 1;
				spin_unlock_irqrestore(&lcd_buf_lock, flags);
				schedule_work(&lcd_flush_work);
			}
		} else {
			kpd_snap_live();
			kpd_push_bytes((const u8 *)"\x1b[B", 3);
		}
		return;
	case 0x06:	/* LEFT */
		mt_key = 0;
		kpd_snap_live();
		kpd_push_bytes((const u8 *)"\x1b[D", 3);
		return;
	case 0x07:	/* RIGHT */
		mt_key = 0;
		kpd_snap_live();
		kpd_push_bytes((const u8 *)"\x1b[C", 3);
		return;
	case 0x0d:	/* CENTER */
	case 0x01:	/* DIAL */
		mt_key = 0;
		kpd_snap_live();
		kpd_push_byte('\r');
		return;
	case 0x08:	/* LSOFT */
		mt_key = 0;
		kpd_snap_live();
		kpd_push_byte('\t');
		return;
	case 0x23:	/* '#' cycle input mode */
		mt_key = 0;
		spin_lock_irqsave(&lcd_buf_lock, flags);
		kpd_mode = (kpd_mode + 1) % 3;
		lcd_dirty = 1;
		spin_unlock_irqrestore(&lcd_buf_lock, flags);
		schedule_work(&lcd_flush_work);
		return;
	default:
		kpd_snap_live();
		break;
	}

	seq = kpd_multitap_seq(raw, kpd_mode);
	if (seq) {
		size_t slen = strlen(seq);
		unsigned long window = msecs_to_jiffies(600);

		if (mt_key == raw && time_before(jiffies, mt_last_jiffies + window)) {
			u8 repl[2];

			mt_idx = (u8)((mt_idx + 1u) % slen);
			repl[0] = 0x7f;		/* replace preview char */
			repl[1] = (u8)seq[mt_idx];
			kpd_push_bytes(repl, 2);
		} else {
			mt_key = raw;
			mt_idx = 0;
			kpd_push_byte((u8)seq[0]);
		}
		mt_last_jiffies = jiffies;
		return;
	}

	if (raw >= '0' && raw <= '9') {
		mt_key = 0;
		kpd_push_byte(raw);
	}
}

static void kpd_poll_cb(struct timer_list *t)
{
	u32 event, status;
	int i;

	(void)t;
	if (!kpd_ready)
		return;

	kpd_ticks++;

	/* Auto-commit active multi-tap after 600 ms idle. */
	if (mt_key && time_after_eq(jiffies, mt_last_jiffies + msecs_to_jiffies(600)))
		mt_key = 0;

	/* Long-press check for Right softkey -> Ctrl+C (> 800 ms). */
	if (rsoft_down && !rsoft_long_fired &&
	    time_after_eq(jiffies, rsoft_press_jiffies + msecs_to_jiffies(800))) {
		rsoft_long_fired = 1;
		kpd_push_byte(0x03);
	}

	event = readl_relaxed(kpd_base + KPD_INT_RAW);
	status = readl_relaxed(kpd_base + KPD_KEY_STATUS);
	event &= 0xffu;
	if (event) {
		kpd_last_ev = event;
		kpd_last_st = status;
		writel_relaxed(0xfffu, kpd_base + KPD_INT_CLR);
		for (i = 0; i < 8; i++) {
			if (event & (1u << i)) {
				u32 b = (status >> ((i & 3) * 8)) & 0xffu;
				u32 idx = ((b & 0x70u) >> 1) | (b & 7u);
				u8 raw = kpd_map[idx & 63u];
				int down = (i < 4);

				if (down && (status & 8u))
					continue;
				kpd_last_idx = idx & 63u;
				kpd_last_code = raw;
				if (raw == 0xffu || !raw)
					continue;
				if (down && kpd_down[idx & 63u])
					continue;
				if (!down && !kpd_down[idx & 63u])
					continue;
				kpd_down[idx & 63u] = (u8)down;
				kpd_handle_key(raw, down);
			}
		}
	}

	mod_timer(&kpd_timer, jiffies + msecs_to_jiffies(25));
}

static int kpd_proc_show(struct seq_file *m, void *v)
{
	static const char *const modes[3] = { "abc", "ABC", "123" };
	int i, first = 1;

	(void)v;
	seq_printf(m, "ticks=%u cur_ticks=%u jiffies=%lu mode=%s ready=%d scroll_off=%u sb=%u alt=%d\n",
		   kpd_ticks, cur_ticks, jiffies, modes[kpd_mode % 3], kpd_ready,
		   scroll_off, sb_count, alt_screen);
	if (kpd_base) {
		seq_printf(m, "ctrl=0x%08x raw=0x%08x st=0x%08x en=0x%08x pol=0x%08x deb=%u div=%u\n",
			   readl_relaxed(kpd_base + KPD_CTRL),
			   readl_relaxed(kpd_base + KPD_INT_RAW),
			   readl_relaxed(kpd_base + KPD_KEY_STATUS),
			   readl_relaxed(kpd_base + KPD_INT_EN),
			   readl_relaxed(kpd_base + KPD_POLARITY),
			   readl_relaxed(kpd_base + KPD_DEBOUNCE),
			   readl_relaxed(kpd_base + KPD_CLK_DIVIDE));
	}
	seq_printf(m, "magic=0x%08x rows=0x%02x cols=0x%02x\n",
		   kpd_magic, kpd_rows_mask & 0xffu, kpd_cols_mask & 0xffu);
	seq_printf(m, "last_ev=0x%02x last_st=0x%08x last_rc=%u,%u(%u) last_code=0x%02x\n",
		   kpd_last_ev, kpd_last_st,
		   (kpd_last_idx >> 3) & 7u, kpd_last_idx & 7u, kpd_last_idx, kpd_last_code);
	seq_puts(m, "map:");
	for (i = 0; i < 64; i++) {
		if (kpd_map[i] != 0xffu) {
			seq_printf(m, "%s%d:%02x", first ? " " : " ", i, kpd_map[i]);
			first = 0;
		}
	}
	seq_putc(m, '\n');
	return 0;
}

static void __init sc6531e_kpd_init(void)
{
	void __iomem *sram, *apb;
	u32 magic = 0, row_mask = 0x1fu, col_mask = 0xffu, ctrl;
	int i;

	memset(kpd_map, 0xff, sizeof(kpd_map));
	sram = ioremap(KPD_SRAM_ADDR, 0x80);
	if (sram) {
		magic = readl_relaxed(sram);
		kpd_magic = magic;
		if (magic == KPD_MAGIC) {
			row_mask = readl_relaxed(sram + 4);
			col_mask = readl_relaxed(sram + 8);
			for (i = 0; i < 64; i++)
				kpd_map[i] = readb_relaxed(sram + 12 + i);
		}
		iounmap(sram);
	}
	kpd_rows_mask = row_mask;
	kpd_cols_mask = col_mask;

	kpd_base = ioremap(KEYPAD_BASE_ADDR, 0x40);
	if (!kpd_base)
		return;

	apb = ioremap(APB_PWR_EN_ADDR, 4);
	if (apb) {
		writel_relaxed(0x80040u, apb);
		iounmap(apb);
	}

	writel_relaxed(0xfffu, kpd_base + KPD_INT_CLR);
	writel_relaxed(1u, kpd_base + KPD_CLK_DIVIDE);
	writel_relaxed(16u, kpd_base + KPD_DEBOUNCE);
	writel_relaxed(0xfffu, kpd_base + KPD_INT_EN);
	writel_relaxed(0xffffu, kpd_base + KPD_POLARITY);
	ctrl = readl_relaxed(kpd_base + KPD_CTRL);
	ctrl |= 1u | 4u;	/* enable + long key */
	ctrl &= ~2u;		/* clear sleep */
	if (magic == KPD_MAGIC) {
		ctrl &= ~0xffff00u;
		ctrl |= ((row_mask & 0xffu) << 16) | ((col_mask & 0xffu) << 8);
	}
	writel_relaxed(ctrl, kpd_base + KPD_CTRL);

	kpd_ready = 1;
	timer_setup(&kpd_timer, kpd_poll_cb, 0);
	mod_timer(&kpd_timer, jiffies + msecs_to_jiffies(25));
	proc_create_single("kpd", 0444, NULL, kpd_proc_show);
	pr_info("kpd: SC6531E ready (%s, rows=0x%02x cols=0x%02x)\n",
		magic == KPD_MAGIC ? "flash keymap" : "no map!",
		row_mask & 0xffu, col_mask & 0xffu);
}

static int __init sc6531e_lcdcon_init(void)
{
	void __iomem *pin;
	u32 ds, i;

	lcdc_base = ioremap(LCDC_BASE_ADDR, 0x200);
	fb_mem = (u16 __iomem *)ioremap(SHARED_FB_ADDR, SHARED_FB_SIZE);
	if (!lcdc_base || !fb_mem)
		return -ENOMEM;

	ds = readl_relaxed(lcdc_base + LCDC_DISP_SIZE);
	fb_w = ds & 0xffffu;
	fb_h = ds >> 16;
	if (!fb_w || !fb_h || fb_w * fb_h > (128u * 160u))
		return -ENODEV;

	pin = ioremap(PIN_SPI1_CLK_ADDR, 4);
	if (pin) {
		if ((readl_relaxed(pin) & 0x3fffu) == 0x2004u)
			spi_base = ioremap(SPI1_BASE_ADDR, 0x80);
		iounmap(pin);
	}
	if (!spi_base) {
		lcm_cs = (readl_relaxed(lcdc_base + LCDC_CAP_BASE) >> 24) & 3u;
		lcm_reg_base = ioremap(LCM_REG_BASE_ADDR, 0x60);
		lcm_data_base = ioremap(LCM_DATA_BASE_ADDR | (lcm_cs << 26), 4);
	}

	fb_cols = min(MAX_COLS, (fb_w - 1u) / 4u);
	fb_rows = min(MAX_ROWS, (fb_h - 1u) / 6u);
	lcd_clear_locked();

	for (i = 0; i < fb_w * fb_h; i++)
		writew_relaxed(0x0000u, fb_mem + i);
	writel_relaxed(readl_relaxed(lcdc_base + LCDC_CTRL) | 1u,
		       lcdc_base + LCDC_CTRL);
	writel_relaxed(SHARED_FB_ADDR >> 2, lcdc_base + LCDC_IMG_YBASE);
	writel_relaxed(fb_w | (fb_h << 16), lcdc_base + LCDC_IMG_SIZE);
	writel_relaxed(fb_w, lcdc_base + LCDC_IMG_PITCH);
	writel_relaxed(0, lcdc_base + LCDC_IMG_DISPXY);
	writel_relaxed((readl_relaxed(lcdc_base + LCDC_IMG_CTRL) & ~0x3f2u) |
		       (5u << 4) | (2u << 8) | 1u,
		       lcdc_base + LCDC_IMG_CTRL);
	INIT_WORK(&lcd_flush_work, lcd_flush_work_fn);
	lcdcon_ready = 1;

	register_console(&sc_lcd_console);
	pr_info("lcdcon %ux%u (%ux%u) %s\n", fb_w, fb_h, fb_cols, fb_rows,
		spi_base ? "SPI1" : "LCM");
	return 0;
}
arch_initcall(sc6531e_lcdcon_init);

static int __init sc6531e_lcdtty_init(void)
{
	int ret;

	if (!lcdcon_ready)
		return -ENODEV;

	tty_port_init(&sc_lcd_tty_port);
	sc_lcd_tty_port.ops = &sc_lcd_tty_port_ops;
	sc_lcd_tty_drv = tty_alloc_driver(1, TTY_DRIVER_REAL_RAW);
	if (IS_ERR(sc_lcd_tty_drv)) {
		ret = PTR_ERR(sc_lcd_tty_drv);
		sc_lcd_tty_drv = NULL;
		return ret;
	}
	sc_lcd_tty_drv->driver_name = "sc6531e_lcd";
	sc_lcd_tty_drv->name = "ttyLCD";
	sc_lcd_tty_drv->major = 230;
	sc_lcd_tty_drv->minor_start = 0;
	sc_lcd_tty_drv->type = TTY_DRIVER_TYPE_CONSOLE;
	sc_lcd_tty_drv->subtype = SYSTEM_TYPE_CONSOLE;
	sc_lcd_tty_drv->init_termios = tty_std_termios;
	sc_lcd_tty_drv->init_termios.c_cflag = B115200 | CS8 | CREAD | HUPCL | CLOCAL;
	tty_set_operations(sc_lcd_tty_drv, &sc_lcd_tty_ops);
	tty_port_link_device(&sc_lcd_tty_port, sc_lcd_tty_drv, 0);

	ret = tty_register_driver(sc_lcd_tty_drv);
	if (ret) {
		tty_driver_kref_put(sc_lcd_tty_drv);
		sc_lcd_tty_drv = NULL;
		return ret;
	}

	timer_setup(&lcd_cursor_timer, lcd_cursor_cb, 0);
	mod_timer(&lcd_cursor_timer, jiffies + msecs_to_jiffies(500));
	sc6531e_kpd_init();
	return 0;
}
device_initcall(sc6531e_lcdtty_init);
