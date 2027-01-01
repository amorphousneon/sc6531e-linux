/* Self-contained SC6531E bootloader for sc6531e-linux.bin (tested on itel it2163).
 *
 * Uses the live LCDC (0x20D00000) + SPI1 (0x69000000) panel already initialized
 * by fpmenu to print crisp 3x5 verbose boot progress straight into the shared
 * 40 KB framebuffer at 0x043F6000 (which Linux lcdcon inherits!).
 */
#include <stdint.h>
#include "mini_font.h"

#define MEM4(a)		(*(volatile uint32_t *)(uintptr_t)(a))

/* Exact SC6531E LCDC + SPI1 addresses from fpdoom/syscode.h & lcd_spi.h */
#define LCDC_BASE	0x20d00000u
#define LCDC_CTRL	(LCDC_BASE + 0x00)
#define LCDC_DISP_SIZE	(LCDC_BASE + 0x04)
#define LCDC_BG_COLOR	(LCDC_BASE + 0x10)
#define LCDC_IMG_CTRL	(LCDC_BASE + 0x20)
#define LCDC_IMG_YBASE	(LCDC_BASE + 0x24)
#define LCDC_IMG_SIZE	(LCDC_BASE + 0x2c)
#define LCDC_IMG_PITCH	(LCDC_BASE + 0x30)
#define LCDC_IMG_DISPXY	(LCDC_BASE + 0x34)
#define LCDC_CAP_CTRL	(LCDC_BASE + 0xe0)
#define LCDC_CAP_BASE	(LCDC_BASE + 0xe4)
#define LCDC_IRQ_EN	(LCDC_BASE + 0x110)
#define LCDC_IRQ_CLR	(LCDC_BASE + 0x114)
#define LCDC_IRQ_RAW	(LCDC_BASE + 0x11c)

#define LCM_REG_BASE	0x20800000u
#define MEM2(a)		(*(volatile uint16_t *)(uintptr_t)(a))

#define PIN_SPI1_CLK	0x8c00013cu
#define SPI1_BASE	0x69000000u
#define SPI_STS2	(SPI1_BASE + 0x34)
#define SPI_CTL8	(SPI1_BASE + 0x54)
#define SPI_CTL9	(SPI1_BASE + 0x58)
#define SPI_CTL12	(SPI1_BASE + 0x64)

#define SYST_VALUE	0x8100300cu

#define AHB_USB_PWR	0x20501080u
#define GR_USB_CTRL	0x8b000220u
#define ADI_FIFO_STS	0x82000004u
#define ADI_RD_CMD	0x82000008u
#define ADI_RD_DATA	0x8200000cu
#define ADI_LDO_USB	0x8200147cu
#define ADI_WHTLED_CTRL	0x8200153cu

/* Non-overlapping 4 MB PSRAM layout (0x04000000..0x043FFFFF, MEM_REMAP == 0) */
/* Direct uncompressed Linux Image boot @ 0x04008000 (bypasses zImage/AUTO_ZRELADDR!) */
#define IMAGE_DST	0x04008000u
#define DTB_DST		0x04366000u
#define ROMFS_DST	0x0436e000u
#define FB_ADDR		0x043f6000u  /* 40 KB = 128*160*2 */
#define BG_COLOR	0xf800u      /* bright solid RED (RGB565) */

extern const uint8_t __payload_start[];
extern const uint8_t __payload_zimage_end[];
extern const uint8_t __payload_dtb_end[];
extern const uint8_t __payload_romfs_end[];

extern void clean_dcache(void);

static uint32_t fb_w, fb_h, fb_spi, fb_spi_base, fb_row, fb_ok, fb_inflight, fb_lcm_cs, fb_lcm_ok;
static uint16_t fb_bg_color;

static uint32_t timer_ms(void)
{
	uint32_t a, b = MEM4(SYST_VALUE);
	do {
		a = b;
		b = MEM4(SYST_VALUE);
	} while (a != b);
	return a;
}

static int adi_read_checked(uint32_t addr, uint32_t *out)
{
	uint32_t a, n = 200000u;
	while (!(MEM4(ADI_FIFO_STS) & (1u << 21)) && --n)
		;
	if (!n)
		return 0;
	MEM4(ADI_RD_CMD) = addr & 0xfffu;
	n = 200000u;
	do {
		a = MEM4(ADI_RD_DATA);
	} while ((a >> 31) && --n);
	if (!n)
		return 0;
	*out = a & 0xffffu;
	return 1;
}

static void adi_write(uint32_t addr, uint32_t val)
{
	uint32_t n = 200000u;
	while ((MEM4(ADI_FIFO_STS) & (1u << 22)) && --n)
		;
	MEM4(addr) = val;
	n = 200000u;
	while (!(MEM4(ADI_FIFO_STS) & (1u << 21)) && --n)
		;
}

static void set_backlight(uint32_t pct)
{
	uint32_t val, cur = 0, tmp;
	if (pct > 100u)
		pct = 100u;
	val = (pct * 16u + 50u) / 100u;
	if (!adi_read_checked(ADI_WHTLED_CTRL, &cur))
		return;
	tmp = cur & ~0x1fu;
	if (!val)
		tmp |= 1u;
	else
		val--;
	adi_write(ADI_WHTLED_CTRL, tmp | (val << 1));
}

static void lcm_send_ramwr(void)
{
	uint32_t cs = fb_lcm_cs & 3u;
	uint32_t addr = (cs << 26) | 0x60000000u;
	uint32_t n = 10000u;
	while ((MEM4(LCM_REG_BASE) & 2u) && --n)
		;
	MEM4(LCM_REG_BASE + 0x10u + (cs << 4)) = 1u;		/* 8-bit cmd mode */
	n = 10000u;
	while ((MEM4(LCM_REG_BASE) & 2u) && --n)
		;
	MEM2(addr) = 0x2cu;					/* DCS RAMWR */
	n = 10000u;
	while ((MEM4(LCM_REG_BASE) & 2u) && --n)
		;
	MEM4(LCM_REG_BASE + 0x10u + (cs << 4)) = 0x28u;		/* 8x2 BE pixel mode */
}

static void lcd_flush(void)
{
	uint32_t n, t0;
	if (!fb_ok)
		return;
	/* Retire any previous in-flight transfer (including sakurafpdoom's last
	 * refresh, which jumps to readbin without a trailing sys_wait_refresh). */
	if (fb_inflight || (MEM4(LCDC_IRQ_EN) & 1u)) {
		t0 = timer_ms();
		while (((MEM4(LCDC_IRQ_RAW) & 1u) == 0u) && (timer_ms() - t0) < 100u)
			;
		MEM4(LCDC_IRQ_CLR) |= 1u;
		fb_inflight = 0;
	}
	clean_dcache();
	if (fb_spi && fb_spi_base) {
		uint32_t len = fb_w * fb_h;
		n = 100000u;
		while (!(MEM4(fb_spi_base + 0x34u) & (1u << 7)) && --n)
			;
		n = 100000u;
		while ((MEM4(fb_spi_base + 0x34u) & (1u << 8)) && --n)
			;
		/* Match fpdoomod lcd_spi.h spi_refresh_init() + spi_refresh_next() */
		MEM4(fb_spi_base + 0x4cu) |= 0x80u;		/* SPI_TX_HLD_EN */
		MEM4(fb_spi_base + 0x54u) = (MEM4(fb_spi_base + 0x54u) & ~0x3ffu)
			| (1u << 15) | (len >> 16);		/* CD=1 (data), dummy=0, len[19:16] */
		MEM4(fb_spi_base + 0x58u) = (MEM4(fb_spi_base + 0x58u) & ~0xffffu)
			| (len & 0xffffu);			/* len[15:0] */
		MEM4(fb_spi_base + 0x64u) |= 2u;		/* SW_TX_REQ */
	} else if (fb_lcm_ok) {
		/* Parallel LCM panel (e.g. GC9106): reset page pointer with DCS 0x2C */
		lcm_send_ramwr();
	}
	MEM4(LCDC_IRQ_CLR) |= 1u;
	MEM4(LCDC_IRQ_EN) |= 1u;
	MEM4(LCDC_CTRL) |= 1u | 8u;	/* ensure lcdc_enable + start refresh */
	fb_inflight = 1;
	/* Bounded 100ms wait: full 128x160 SPI transfer completes in ~15-30ms. */
	t0 = timer_ms();
	while (((MEM4(LCDC_IRQ_RAW) & 1u) == 0u) && (timer_ms() - t0) < 100u)
		;
	MEM4(LCDC_IRQ_CLR) |= 1u;
	fb_inflight = 0;
}

static void lcd_init_boot(void)
{
	uint32_t ds = MEM4(LCDC_DISP_SIZE);
	uint32_t w = ds & 0xffffu;
	uint32_t h = ds >> 16;
	uint32_t cap_ctrl = MEM4(LCDC_CAP_CTRL);
	uint32_t cap_addr = MEM4(LCDC_CAP_BASE) << 2;
	volatile uint16_t *fb = (volatile uint16_t *)(uintptr_t)FB_ADDR;
	uint32_t i, n;

	if (w < 2u || h == 0 || w * h > (128u * 160u)) {
		w = 128u;
		h = 160u;
	}
	w &= ~1u;
	fb_w = w;
	fb_h = h;
	/* Detect bus from LCDC_CAP_BASE directly — do NOT trust cap.ctrl[7:6]
	 * because fpdoomod/fpdoom/syscode.c:757 uses '|=' instead of '='! */
	if ((cap_addr & 0xfffff000u) == 0x68000000u ||
	    (cap_addr & 0xfffff000u) == 0x69000000u) {
		fb_spi_base = cap_addr & ~0xfffu;
		fb_spi = 1u;
		fb_lcm_ok = 0u;
	} else if ((cap_addr & 0xf8000000u) == 0x60000000u) {
		fb_spi_base = 0u;
		fb_spi = 0u;
		fb_lcm_cs = (cap_addr >> 26) & 3u;
		fb_lcm_ok = 1u;
	} else if ((MEM4(PIN_SPI1_CLK) & 0x3fffu) == 0x2004u) {
		fb_spi_base = SPI1_BASE;
		fb_spi = 1u;
		fb_lcm_ok = 0u;
	} else {
		fb_spi_base = 0u;
		fb_spi = 0u;
		fb_lcm_cs = 0u;
		fb_lcm_ok = 1u;
	}
	fb_row = 0;
	fb_inflight = 0;
	fb_ok = 1;

	/* Clear shared framebuffer to fb_bg_color */
	n = w * h;
	for (i = 0; i < n; i++)
		fb[i] = fb_bg_color;

	/* Match fpdoomod syscode.c:734-785 + 835-836 exactly (and fix cap.ctrl |= bug) */
	MEM4(LCDC_CTRL) = (MEM4(LCDC_CTRL) & ~((7u << 5) | 4u)) | 3u; /* en=1, fmark_mode=1, pol=0 */
	MEM4(LCDC_BASE + 0x08u) = 0u;				/* lcm_start = 0 */
	MEM4(LCDC_BASE + 0x0cu) = w | (h << 16);		/* lcm_size */
	MEM4(LCDC_CAP_CTRL) = (cap_ctrl & ~(3u << 6)) | 0x20u | (fb_spi ? 0u : (2u << 6));
	MEM4(LCDC_BG_COLOR) = (fb_bg_color == 0u) ? 0x00000000u : 0x00ff0000u;
	MEM4(LCDC_IRQ_CLR) |= 1u;
	/* Disable OSD1..3 overlays so img0 is guaranteed visible */
	MEM4(LCDC_BASE + 0x50u) &= ~1u;
	MEM4(LCDC_BASE + 0x80u) &= ~1u;
	MEM4(LCDC_BASE + 0xb0u) &= ~1u;
	MEM4(LCDC_IMG_YBASE) = FB_ADDR >> 2;
	MEM4(LCDC_IMG_SIZE) = w | (h << 16);
	MEM4(LCDC_IMG_PITCH) = w;
	MEM4(LCDC_IMG_DISPXY) = 0;
	MEM4(LCDC_IMG_CTRL) = (MEM4(LCDC_IMG_CTRL) & ~0x3f2u) | (5u << 4) | (2u << 8) | 1u;
}

static void lcd_draw_char(uint32_t x, uint32_t y, char c, uint16_t fg, uint16_t bg)
{
	volatile uint16_t *fb = (volatile uint16_t *)(uintptr_t)FB_ADDR;
	uint32_t idx = ((unsigned char)c >= 32 && (unsigned char)c < 127)
		? ((unsigned char)c - 32) : 0;
	uint32_t r, col;

	for (r = 0; r < 5; r++) {
		unsigned char bits = mini_font3x5[idx][r];
		uint32_t py = y + r;
		if (py >= fb_h)
			break;
		for (col = 0; col < 3; col++) {
			uint32_t px = x + col;
			if (px < fb_w)
				fb[py * fb_w + px] = (bits & (4u >> col)) ? fg : bg;
		}
		if (x + 3 < fb_w)
			fb[py * fb_w + x + 3] = bg;
	}
	if (y + 5 < fb_h) {
		for (col = 0; col < 4 && x + col < fb_w; col++)
			fb[(y + 5) * fb_w + x + col] = bg;
	}
}

static void lcd_puts(const char *s, uint16_t fg)
{
	uint32_t x = 1, y;
	if (!fb_ok)
		return;
	y = fb_row * 6u + 1u;
	if (y + 6u > fb_h) {
		fb_row = 0;
		y = 1u;
	}
	while (*s && x + 4u <= fb_w) {
		lcd_draw_char(x, y, *s++, fg, fb_bg_color);
		x += 4u;
	}
	fb_row++;
}

static void lcd_hex32(const char *label, uint32_t v, uint16_t fg)
{
	static const char hx[] = "0123456789ABCDEF";
	char buf[32];
	uint32_t i = 0, j;
	while (label[i] && i < 20) {
		buf[i] = label[i];
		i++;
	}
	for (j = 0; j < 8; j++)
		buf[i++] = hx[(v >> (28 - j * 4)) & 15u];
	buf[i] = 0;
	lcd_puts(buf, fg);
}

static void copy_rev_or_fwd(uint8_t *dst, const uint8_t *src, uint32_t len)
{
	uint32_t i;
	if (dst > src && dst < src + len) {
		if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
			uint32_t n32 = len >> 2;
			uint32_t *d32 = (uint32_t *)dst;
			const uint32_t *s32 = (const uint32_t *)src;
			for (i = len; i > (n32 << 2); i--)
				dst[i - 1] = src[i - 1];
			for (i = n32; i > 0; i--)
				d32[i - 1] = s32[i - 1];
		} else {
			for (i = len; i > 0; i--)
				dst[i - 1] = src[i - 1];
		}
	} else if ((((uintptr_t)dst | (uintptr_t)src) & 3u) == 0u) {
		uint32_t *d32 = (uint32_t *)dst;
		const uint32_t *s32 = (const uint32_t *)src;
		uint32_t n32 = len >> 2;
		for (i = 0; i < n32; i++)
			d32[i] = s32[i];
		for (i = n32 << 2; i < len; i++)
			dst[i] = src[i];
	} else {
		for (i = 0; i < len; i++)
			dst[i] = src[i];
	}
}

#define KPD_SRAM_ADDR	0x40007f00u
#define KPD_MAGIC	0x4b504431u	/* "KPD1" */
#define LZMA_BASE	0x20e00000u
#define LZMA_TMP_BUF	0x041f0000u	/* free PSRAM between __bss_end and DTB_DST */
#define LZMA_TMP_MAX	0x00160000u

static int kpd_check_keymap(const uint16_t *s, uint32_t *out_nrow, uint32_t *out_ncol)
{
	uint32_t i, n, nrow, ncol, a, tmp, t0 = 0, t1 = ~0u;
	for (i = 0; i < 48; i++) {
		a = s[i];
		if (a == 0xffffu) { t0++; continue; }
		if (a == 0x3du) continue;
		if (a - 0x68u < 6u) continue;
		if (a - 0x70u < 6u) continue;
		if (a - 1u >= 0x39u) break;
	}
	for (n = 7; n < i; n += 8)
		t1 &= (uint32_t)s[n - 1] | ((uint32_t)s[n] << 16);
	ncol = 8; nrow = 5;
	if (i < 40) {
		if (i < 35) return 0;
		ncol = 7;
	} else if (t1 == ~0u) {
		ncol = i >> 3;
		nrow = 8;
	}
	n = nrow * ncol;
	if (t0 < n - 32u) return 0;
	t0 = 0; t1 = 0;
	for (i = 0; i < n; i++) {
		a = s[i];
		if (a >= 0x40u) continue;
		tmp = 1u << (a & 31u);
		if (a & 32u) t1 |= tmp; else t0 |= tmp;
	}
	if (!(t0 == 0x20f2u && !t1) && !(t0 == 0x63f2u && t1 == 0x3fe0400u)) {
		t0 |= ~(1u << 8);
		tmp = 0x03ff0000u | (1u << ('*' & 31u)) | (1u << ('#' & 31u));
		t1 |= ~tmp;
		if (~(t1 & t0)) return 0;
	}
	*out_nrow = nrow;
	*out_ncol = ncol;
	return (int)n;
}

static uint32_t kpd_lzma_decode(const uint8_t *src, uint32_t src_sz, uint8_t *dst, uint32_t dst_sz)
{
	volatile uint32_t guard;
	uint32_t err, t0;
	if (!src_sz || !dst_sz || dst_sz > LZMA_TMP_MAX)
		return 0xffu;
	MEM4(0x20501080u) = 0x10000u;		/* LZMA enable */
	MEM4(0x20501040u) = 0x2000u;		/* reset assert */
	for (guard = 0; guard < 1000u; guard++)
		__asm__ volatile("" ::: "memory");
	MEM4(0x20502040u) = 0x2000u;		/* reset release */
	MEM4(0x8d200088u) |= 3u;		/* 208 MHz */

	MEM4(LZMA_BASE + 0x0cu) = (uint32_t)(uintptr_t)src;
	MEM4(LZMA_BASE + 0x14u) = src_sz;
	MEM4(LZMA_BASE + 0x10u) = (uint32_t)(uintptr_t)dst;
	MEM4(LZMA_BASE + 0x18u) = dst_sz;
	MEM4(LZMA_BASE + 0x08u) |= 0x1fu << 8;
	clean_dcache();
	MEM4(LZMA_BASE + 0x00u) = MEM4(LZMA_BASE + 0x04u) | 1u;
	t0 = timer_ms();
	for (;;) {
		err = MEM4(LZMA_BASE + 0x08u);
		if (err & (1u << 24))
			break;
		if ((uint32_t)(timer_ms() - t0) >= 500u) {
			MEM4(0x20501040u) = 0x2000u;	/* assert reset on timeout */
			MEM4(0x20502080u) = 0x10000u;	/* LZMA disable */
			return 0xfeu;			/* timeout */
		}
	}
	err = (err >> 24) & 0x1fu;
	if (dst_sz != MEM4(LZMA_BASE + 0x30u))
		err |= 0x20u;
	MEM4(0x20502080u) = 0x10000u;		/* LZMA disable */
	return err;
}

static void kpd_store_handoff(const uint16_t *km, uint32_t nrow, uint32_t ncol)
{
	volatile uint32_t *hdr = (volatile uint32_t *)(uintptr_t)KPD_SRAM_ADDR;
	volatile uint8_t *map = (volatile uint8_t *)(uintptr_t)(KPD_SRAM_ADDR + 12u);
	uint32_t i, j, row_mask = 0, col_mask = 0;

	for (i = 0; i < 64u; i++)
		map[i] = 0xffu;
	for (i = 0; i < ncol && i < 8u; i++) {
		for (j = 0; j < nrow && j < 8u; j++) {
			uint16_t a = km[i * nrow + j];
			if (a != 0xffffu) {
				col_mask |= 1u << i;
				row_mask |= 1u << j;
				map[j * 8u + i] = (a <= 0xffu) ? (uint8_t)a : 0xffu;
			}
		}
	}
	hdr[1] = row_mask;
	hdr[2] = col_mask;
	hdr[0] = KPD_MAGIC;
}

static int kpd_scan_buf(const uint32_t *p, const uint32_t *end, uint32_t *nrow, uint32_t *ncol, const uint16_t **out_km)
{
	for (; p < end; p++) {
		if (p[0] == 0x4du && p[1] == 0x400u && p[2] == 0xau) {
			int ret = kpd_check_keymap((const uint16_t *)(p + 3), nrow, ncol);
			if (ret) {
				*out_km = (const uint16_t *)(p + 3);
				return 1;
			}
		}
	}
	return 0;
}

#ifndef KPD_SAFE_SKIP
#define KPD_SAFE_SKIP	0
#endif

static inline uint32_t kpd_rd32(uint32_t addr)
{
	uint32_t v;
	__asm__ volatile("ldr %0, [%1]" : "=r"(v) : "r"(addr) : "memory");
	return v;
}

static int kpd_extract_from_flash(uint32_t *out_err)
{
#if KPD_SAFE_SKIP
	volatile uint32_t *hdr = (volatile uint32_t *)(uintptr_t)KPD_SRAM_ADDR;
	if (out_err)
		*out_err = 0x5au;
	hdr[0] = 0u;
	return 0;
#else
	uint32_t off, trap_off = 0xffffffffu;
	const uint16_t *km = 0;
	uint32_t nrow = 0, ncol = 0;
	volatile uint32_t *hdr = (volatile uint32_t *)(uintptr_t)KPD_SRAM_ADDR;

	if (out_err)
		*out_err = 0u;
	hdr[0] = 0u;

	lcd_puts("KPD 1:HDR", 0xffe0u);
	lcd_flush();
	for (off = 0u; off + 108u <= 0x00200000u; off += 4u) {
		uint32_t w0 = kpd_rd32(off);
		/* Match syscomm.c: stop at start of compressed DRPS/CAPN region */
		if (w0 == 0x53505244u && kpd_rd32(off + 16u) == 0x4e504143u)
			break;
		if (trap_off == 0xffffffffu && off < 0x00011000u &&
		    w0 == 0x50415254u && kpd_rd32(off + 4u) == 0x494d4147u) {
			uint32_t d = kpd_rd32(off + 8u);
			if ((d & 0xff000003u) == 0u)
				trap_off = d;
		}
		if (w0 == 0x4du && kpd_rd32(off + 4u) == 0x400u &&
		    kpd_rd32(off + 8u) == 0xau) {
			if (kpd_check_keymap((const uint16_t *)(uintptr_t)(off + 12u), &nrow, &ncol)) {
				km = (const uint16_t *)(uintptr_t)(off + 12u);
				kpd_store_handoff(km, nrow, ncol);
				lcd_puts("KPD 5:DONE", 0x07e0u);
				lcd_flush();
				return 1;
			}
		}
	}
	if (trap_off != 0xffffffffu && trap_off < 0x003ff000u) {
		lcd_puts("KPD 2:DRPS", 0xffe0u);
		lcd_flush();
		if (kpd_rd32(trap_off) == 0x53505244u &&
		    kpd_rd32(trap_off + 12u) == 1u) {
			uint32_t coff = kpd_rd32(trap_off + 8u);
			if ((coff & 3u) == 0u && coff < 0x00200000u && coff < 0x003fffe0u - trap_off) {
				uint32_t caddr = trap_off + coff;
				if (kpd_rd32(caddr) == 0x424c4f43u &&
				    kpd_rd32(caddr + 4u) == 0x494d4147u) {
					uint32_t s_off = kpd_rd32(caddr + 8u);
					uint32_t s_sz = kpd_rd32(caddr + 12u);
					uint32_t d_sz = kpd_rd32(caddr + 16u);
					uint8_t *dst = (uint8_t *)(uintptr_t)LZMA_TMP_BUF;
					if ((s_off & 3u) == 0u && s_sz > 0u &&
					    s_off <= 0x00400000u - trap_off &&
					    s_sz <= 0x00400000u - (trap_off + s_off) &&
					    d_sz > 140u && d_sz <= LZMA_TMP_MAX) {
						uint32_t err;
						lcd_puts("KPD 3:LZMA", 0xffe0u);
						lcd_flush();
						err = kpd_lzma_decode(
							(const uint8_t *)(uintptr_t)(trap_off + s_off),
							s_sz, dst, d_sz);
						if (out_err)
							*out_err = err;
						if (err == 1u) {
							const uint32_t *dp = (const uint32_t *)dst;
							const uint32_t *dend = (const uint32_t *)(dst + d_sz - 140u);
							lcd_puts("KPD 4:MAP", 0xffe0u);
							lcd_flush();
							if (kpd_scan_buf(dp, dend, &nrow, &ncol, &km)) {
								kpd_store_handoff(km, nrow, ncol);
								lcd_puts("KPD 5:DONE", 0x07e0u);
								lcd_flush();
								return 2;
							}
						}
					}
				}
			}
		}
	}
	return 0;
#endif
}

uint32_t boot_get_dtb(void)
{
	return DTB_DST;
}

uint32_t boot_main(void)
{
	uint32_t ilen = (uint32_t)(__payload_zimage_end - __payload_start);
	uint32_t dlen = (uint32_t)(__payload_dtb_end - __payload_zimage_end);
	uint32_t rlen = (uint32_t)(__payload_romfs_end - __payload_dtb_end);

	/* Bright backlight (80%) + RED 3x5 LCD console straight on entry. */
	fb_bg_color = BG_COLOR;
	set_backlight(80u);
	lcd_init_boot();
	lcd_puts("sc6531e-linux v0.4", 0xffffu);
	lcd_hex32("LCD ", (fb_w << 16) | fb_h, 0xffffu);
	lcd_puts(fb_spi ? "BUS SPI1 (0x69000000)" : "BUS LCM/RAMWR 0x2C", 0xffe0u);
	lcd_flush();

	/* Soft-disconnect USB D+ pull-up while copying + booting Linux. */
	MEM4(AHB_USB_PWR) = 1u << 4;
	MEM4(GR_USB_CTRL) |= 1u << 5;
	{
		uint32_t ldo = 0;
		if (adi_read_checked(ADI_LDO_USB, &ldo))
			adi_write(ADI_LDO_USB, ldo | 1u);
	}

	/* Copy highest->lowest so Image @ 0x04008000 is copied last (overlap-safe). */
	copy_rev_or_fwd((uint8_t *)(uintptr_t)ROMFS_DST, __payload_dtb_end, rlen);
	lcd_hex32("RFS ", ROMFS_DST, 0xffffu);
	copy_rev_or_fwd((uint8_t *)(uintptr_t)DTB_DST, __payload_zimage_end, dlen);
	lcd_hex32("DTB ", DTB_DST, 0xffffu);

	/* Extract exact it2163 keypad matrix table into SRAM (0x40007F00) for Linux. */
	lcd_puts("KPD SCAN...", 0xffe0u);
	lcd_flush();
	{
		uint32_t kerr = 0;
		int kret = kpd_extract_from_flash(&kerr);
		if (kret == 1)
			lcd_puts("KPD OK", 0x07e0u);
		else if (kret == 2)
			lcd_puts("KPD LZMA OK", 0x07e0u);
		else
			lcd_hex32("KPD SKIP ", kerr, 0xffe0u);
		lcd_flush();
	}

	/* Verify payload Image header before overlapping copy. */
	{
		const volatile uint32_t *src32 = (const volatile uint32_t *)(uintptr_t)__payload_start;
		uint32_t val;
		__asm__ volatile("ldr %0, [%1]" : "=r"(val) : "r"(src32) : "memory");
		if (val != 0xe321f0d3u) {
			lcd_puts("ERR: bad payload magic", 0xffe0u);
			lcd_hex32("GOT ", val, 0xffffu);
			lcd_flush();
			for (;;)
				;
		}
	}

	lcd_puts("JUMP Image @04008000", 0xffe0u);
	lcd_flush();

	/* Copy uncompressed Linux Image directly to 0x04008000. */
	copy_rev_or_fwd((uint8_t *)(uintptr_t)IMAGE_DST, __payload_start, ilen);

	/* Verify Image word 0 landed intact at 0x04008000. */
	if (MEM4(IMAGE_DST) != 0xe321f0d3u) {
		lcd_puts("ERR: copy failed", 0xffe0u);
		lcd_hex32("GOT ", MEM4(IMAGE_DST), 0xffffu);
		lcd_flush();
		for (;;)
			;
	}
	return IMAGE_DST;
}
