// SPDX-License-Identifier: GPL-2.0
/*
 * Spreadtrum SC6531E USB bulk console + /dev/pico control device.
 *
 * Implements the exact fpj2me cold-boot SC6531E UDC sequence (1782:4d00):
 *   1. AHB USB power SET (0x20501080 = BIT(4))
 *   2. GR USB module ctrl (0x8B000220 |= BIT(5))
 *   3. 300 ms island settle delay
 *   4. ADI LDO_USB OFF (0x8200147C |= 1) — soft disconnect
 *   5. USB_CTRL |= SELF_PWR (BIT(1)) | USB_EN (BIT(0))
 *   6. Arm EP0 (8B), EP2 OUT (64B), EP3 IN (64B), TIMEOUT_LMT = 15
 *   7. Register IRQ 37 AND a 10 ms fallback pump timer (mirrors fpj_usb_pump)
 *   8. ADI LDO_USB ON (0x8200147C &= ~1) — LAST, so EP0 answers GET_DESCRIPTOR
 *      immediately when D+ pull-up asserts and the host enumerates 1782:4d00.
 *
 * Note: SC6531E USB FIFOs transfer 32-bit big-endian words!
 */
#include <linux/console.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/miscdevice.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/pm.h>
#include <linux/proc_fs.h>
#include <linux/reboot.h>
#include <linux/spinlock.h>
#include <linux/timer.h>
#include <linux/tty.h>
#include <linux/tty_driver.h>
#include <linux/tty_flip.h>
#include <linux/uaccess.h>

#define AHB_USB_PWR_ADDR	0x20501080u
#define GR_USB_CTRL_ADDR	0x8b000220u
#define INTC1_BASE_ADDR		0x80001000u
#define INTC1_RAW_STS		0x04
#define ADI_BASE_ADDR		0x82000000u
#define ADI_FIFO_STS		0x0004
#define ADI_RD_CMD		0x0008
#define ADI_RD_DATA		0x000c
#define ADI_LDO_USB		0x147c
#define ADI_WHTLED_CTRL		0x153c
#define ADI_KPLED_CTRL		0x1540
#define ADI_CHGR_STATUS		0x155c
#define ADI_MIXED_CTRL1		0x1564
#define ADI_ADC_CTRL		0x1300
#define ADI_ADC_CH_CFG		0x1304
#define ADI_ADC_SLOW_HW		0x1348
#define ADI_ADC_DATA		0x134c
#define ADI_ADC_INT_EN		0x1350
#define ADI_ADC_INT_CLR		0x1354
#define ADI_ADC_INT_MASK	0x1358
#define ADI_ADC_INT_RAW		0x135c
#define ADI_AUXAD_CTL		0x1530
#define ADI_ADC_RST		0x140c	/* AUXADC enable/reset bits 5-6 */
#define ADI_ADC_SOFT_RST	0x1414	/* bit 5 = ADC_SOFT_RST */
#define ADI_ANA_EN0		0x1408
#define ADI_ANA_EN1		0x1410
#define GPIO0_BASE_ADDR		0x8a000000u
#define GPIO_BANK1_OFF		0x80u	/* GPIO_16..GPIO_31 (torch = GPIO_22, bit 6) */
#define TORCH_GPIO_BIT		6u
#define GPIO_DATA		0x00
#define GPIO_DMSK		0x04
#define GPIO_DIR		0x08
#define GPIO_INEN		0x28
#define ADI_WDG_BASE		0x1040
#define ADI_WDG_LOAD_LOW	(ADI_WDG_BASE + 0x00)
#define ADI_WDG_LOAD_HIGH	(ADI_WDG_BASE + 0x04)
#define ADI_WDG_CTRL		(ADI_WDG_BASE + 0x08)
#define ADI_WDG_LOCK		(ADI_WDG_BASE + 0x20)

#define USB_CTRL		0x000
#define USB_INT_STS		0x018
#define USB_INT_CLR		0x01c
#define USB_TIMEOUT_LMT		0x028

#define TR_SIZE_IN_EP0		0x040
#define REQ_SETUP_LOW		0x05c
#define REQ_SETUP_HIGH		0x060
#define EP0_CTRL		0x064
#define INT_CTRL_EP0		0x068
#define INT_STS_EP0		0x06c
#define INT_CLR_EP0		0x070

#define EP2_CTRL		0x100
#define RCV_DATA_EP2		0x104
#define INT_CTRL_EP2		0x10c
#define INT_STS_EP2		0x110
#define INT_CLR_EP2		0x114

#define EP3_CTRL		0x140
#define TRANS_SIZE_EP3		0x148
#define INT_CTRL_EP3		0x14c
#define INT_STS_EP3		0x150
#define INT_CLR_EP3		0x154

#define FIFO_EP0_IN		0x80000
#define FIFO_EP3_IN		0x80008
#define FIFO_EP2_OUT		0x80010

#define USB_MAXPKT		64
#define USB_TX_RING_SIZE	16384	/* power of 2 */
#define USB_TX_BUSY_TICKS	2	/* 20 ms stale-busy recovery */
#define USB_TX_DISCONN_TICKS	200	/* ~2 s un-ACKed EP3 -> treat host disconnected */

static void __iomem *usb_base;
static void __iomem *adi_base;
static void __iomem *intc1_base;
static void __iomem *gpio0_base;
static void __iomem *gclk_base;
static DEFINE_SPINLOCK(usb_lock);
static DEFINE_SPINLOCK(adi_lock);
static DEFINE_MUTEX(adc_lock);
static int usb_host_ready;
static int usb_in_service;
static int auxadc_inited;
static u32 bl_pct = 80u;
static u8 kpled_level;
static u8 torch_on;
static u8 usb_ep0_log_mask;
static u8 usb_ep0_logged_mask;

/* Non-blocking EP3 IN TX ring buffer (avoids busy-wait timeouts & FIFO clobber). */
static u8 ep3_tx_buf[USB_TX_RING_SIZE];
static u32 ep3_tx_r, ep3_tx_w;
static int ep3_busy;
static u32 ep3_busy_tick;
static u32 usb_pump_ticks;

static struct tty_driver *sc_tty_drv;
static struct tty_port sc_tty_port;
static struct timer_list usb_pump_timer;

#define MS_VENDOR_CODE		0x20

static const u8 sc_dev_desc[] __aligned(4) = {
	0x12, 0x01, 0x10, 0x01, 0x00, 0x00, 0x00, 0x40,
	0x82, 0x17, 0x00, 0x4d, 0x03, 0x02, 0x00, 0x00,
	0x00, 0x01
};

static const u8 sc_cfg_desc[] __aligned(4) = {
	0x09, 0x02, 0x20, 0x00, 0x01, 0x01, 0x00, 0xc0, 0x32,
	0x09, 0x04, 0x00, 0x00, 0x02, 0xff, 0x00, 0x00, 0x00,
	0x07, 0x05, 0x83, 0x02, 0x40, 0x00, 0x00,
	0x07, 0x05, 0x02, 0x02, 0x40, 0x00, 0x00
};

static const u8 sc_langid_desc[] __aligned(4) = {
	0x04, 0x03, 0x09, 0x04
};

/* Microsoft OS 1.0 String Descriptor (index 0xEE) for zero-Zadig WinUSB binding */
static const u8 sc_ms_os_string_desc[] __aligned(4) = {
	0x12, 0x03,
	'M', 0x00, 'S', 0x00, 'F', 0x00, 'T', 0x00,
	'1', 0x00, '0', 0x00, '0', 0x00,
	MS_VENDOR_CODE, 0x00
};

/* Microsoft OS 1.0 Extended Compat ID OS Feature Descriptor (wIndex = 0x0004) */
static const u8 sc_ms_os_compat_id_desc[] __aligned(4) = {
	0x28, 0x00, 0x00, 0x00,				/* dwLength = 40 */
	0x00, 0x01,					/* bcdVersion = 1.00 */
	0x04, 0x00,					/* wIndex = 0x0004 */
	0x01,						/* bCount = 1 */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,	/* reserved */
	0x00,						/* bFirstInterfaceNumber = 0 */
	0x01,						/* reserved = 1 */
	'W', 'I', 'N', 'U', 'S', 'B', 0x00, 0x00,	/* compatibleID */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,	/* subCompatibleID */
	0x00, 0x00, 0x00, 0x00, 0x00, 0x00		/* reserved */
};

static int sc_adi_read_checked(u32 off, u32 *out)
{
	u32 a, n = 200000;

	while (!(readl_relaxed(adi_base + ADI_FIFO_STS) & BIT(21)) && --n)
		cpu_relax();
	if (!n)
		return -ETIMEDOUT;
	writel_relaxed(off & 0xfffu, adi_base + ADI_RD_CMD);
	n = 200000;
	do {
		a = readl_relaxed(adi_base + ADI_RD_DATA);
	} while ((a >> 31) && --n);
	if (!n)
		return -ETIMEDOUT;
	*out = a & 0xffffu;
	return 0;
}

static u32 sc_adi_read(u32 off)
{
	u32 a, n = 200000;

	writel_relaxed(off & 0xfffu, adi_base + ADI_RD_CMD);
	do {
		a = readl_relaxed(adi_base + ADI_RD_DATA);
	} while ((a >> 31) && --n);
	return a & 0xffffu;
}

static void sc_adi_write(u32 off, u32 val)
{
	u32 n = 200000;

	while ((readl_relaxed(adi_base + ADI_FIFO_STS) & BIT(22)) && --n)
		cpu_relax();
	writel_relaxed(val, adi_base + off);
	n = 200000;
	while (!(readl_relaxed(adi_base + ADI_FIFO_STS) & BIT(21)) && --n)
		cpu_relax();
}

int sc6531e_adi_read_reg(u32 off, u32 *out)
{
	unsigned long flags;
	int ret;

	if (!adi_base || !out)
		return -ENODEV;
	spin_lock_irqsave(&adi_lock, flags);
	ret = sc_adi_read_checked(off, out);
	spin_unlock_irqrestore(&adi_lock, flags);
	return ret;
}

int sc6531e_adi_update_bits(u32 off, u32 clr, u32 set)
{
	unsigned long flags;
	u32 cur;
	int ret;

	if (!adi_base)
		return -ENODEV;
	spin_lock_irqsave(&adi_lock, flags);
	ret = sc_adi_read_checked(off, &cur);
	if (!ret)
		sc_adi_write(off, (cur & ~clr) | set);
	spin_unlock_irqrestore(&adi_lock, flags);
	return ret;
}

static void sc_set_backlight_pct(u32 pct)
{
	unsigned long flags;
	u32 val, cur, tmp;

	if (!adi_base)
		return;
	if (pct > 100u)
		pct = 100u;
	val = (pct * 16u + 50u) / 100u;
	spin_lock_irqsave(&adi_lock, flags);
	bl_pct = pct;
	if (!sc_adi_read_checked(ADI_WHTLED_CTRL, &cur)) {
		tmp = cur & ~0x1fu;
		if (!val)
			tmp |= 1u;
		else
			val--;
		sc_adi_write(ADI_WHTLED_CTRL, tmp | (val << 1));
	}
	spin_unlock_irqrestore(&adi_lock, flags);
}

static ssize_t bl_proc_read(struct file *f, char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[8];
	int n = scnprintf(tmp, sizeof(tmp), "%u\n", bl_pct);

	return simple_read_from_buffer(buf, len, ppos, tmp, n);
}

static ssize_t bl_proc_write(struct file *f, const char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[16];
	u32 pct;

	if (len >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';
	if (kstrtou32(strim(tmp), 10, &pct))
		return -EINVAL;
	sc_set_backlight_pct(pct);
	return len;
}

static const struct proc_ops bl_proc_ops = {
	.proc_read	= bl_proc_read,
	.proc_write	= bl_proc_write,
};

static ssize_t usb_ready_proc_read(struct file *f, char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[4];
	int n = scnprintf(tmp, sizeof(tmp), "%d\n", usb_host_ready ? 1 : 0);

	return simple_read_from_buffer(buf, len, ppos, tmp, n);
}

static const struct proc_ops usb_ready_proc_ops = {
	.proc_read	= usb_ready_proc_read,
};

/* Matches stock SC6531E flash.bin AUXADC init (0x00DC3A, 0x02541A, 0x02546E). */
static int sc_auxadc_hw_init(void)
{
	unsigned long flags;
	int ret;

	ret = sc6531e_adi_update_bits(ADI_ANA_EN0, 0u, BIT(5));
	if (ret)
		return ret;
	ret = sc6531e_adi_update_bits(ADI_ADC_RST, 0u, 3u << 5);
	if (ret)
		return ret;
	ret = sc6531e_adi_update_bits(ADI_ADC_SOFT_RST, 0u, BIT(5));
	if (ret)
		return ret;
	udelay(20);
	ret = sc6531e_adi_update_bits(ADI_ADC_SOFT_RST, BIT(5), 0u);
	if (ret)
		return ret;
	udelay(20);
	ret = sc6531e_adi_update_bits(ADI_ADC_CTRL, 0u, BIT(0));
	if (ret)
		return ret;
	spin_lock_irqsave(&adi_lock, flags);
	sc_adi_write(ADI_ADC_SLOW_HW, 0x00e0u);
	spin_unlock_irqrestore(&adi_lock, flags);
	return 0;
}

static int sc_auxadc_sample_vbat(u32 *raw_out, int *timed_out)
{
	u32 val = 0, sts = 0;
	int attempt, i, ret;

	*timed_out = 0;
	*raw_out = 0;
	if (!adi_base)
		return -ENODEV;

	mutex_lock(&adc_lock);
	if (!auxadc_inited) {
		ret = sc_auxadc_hw_init();
		if (ret) {
			mutex_unlock(&adc_lock);
			return ret;
		}
		auxadc_inited = 1;
	}

	/* Matches stock flash.bin (0x00DCEC for ch=0, scale=1) with 1 retry (0x00DD30). */
	for (attempt = 0; attempt < 2; attempt++) {
		sts = 0;
		ret = sc6531e_adi_update_bits(ADI_ADC_INT_CLR, 0u, BIT(0));
		if (!ret)
			ret = sc6531e_adi_update_bits(ADI_ADC_CH_CFG, 0x1fu | BIT(5), BIT(6));
		if (!ret)
			ret = sc6531e_adi_update_bits(ADI_ADC_CTRL, 0u, BIT(1));
		if (ret) {
			mutex_unlock(&adc_lock);
			return ret;
		}

		for (i = 0; i < 2000; i++) {
			ret = sc6531e_adi_read_reg(ADI_ADC_INT_RAW, &sts);
			if (ret) {
				mutex_unlock(&adc_lock);
				return ret;
			}
			if (sts & BIT(0))
				break;
			udelay(10);
		}
		if (sts & BIT(0))
			break;
		if (attempt == 0)
			sc_auxadc_hw_init();
	}

	ret = sc6531e_adi_read_reg(ADI_ADC_DATA, &val);
	sc6531e_adi_update_bits(ADI_ADC_INT_CLR, 0u, 0x0fffu);
	mutex_unlock(&adc_lock);
	if (!(sts & BIT(0))) {
		*timed_out = 1;
		*raw_out = val & 0x0fffu;
		return 0;
	}
	if (ret)
		return ret;

	*raw_out = val & 0x0fffu;
	return 0;
}

static ssize_t battery_proc_read(struct file *f, char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[320];
	u32 raw = 0, chgr_sts = 0, mixed1 = 0, auxad = 0;
	u32 r_en0 = 0, r_rst = 0, r_srst = 0, r_ctrl = 0;
	u32 r_cfg = 0, r_slow = 0, r_data = 0, r_ien = 0, r_iclr = 0, r_imsk = 0, r_iraw = 0;
	int n, ret, timed_out = 0;

	ret = sc_auxadc_sample_vbat(&raw, &timed_out);
	if (ret)
		return ret;
	/* TODO: Apply linear mV calibration once `raw` is measured against a known voltage. */
	sc6531e_adi_read_reg(ADI_CHGR_STATUS, &chgr_sts);
	sc6531e_adi_read_reg(ADI_MIXED_CTRL1, &mixed1);
	sc6531e_adi_read_reg(ADI_AUXAD_CTL, &auxad);
	sc6531e_adi_read_reg(ADI_ANA_EN0, &r_en0);
	sc6531e_adi_read_reg(ADI_ADC_RST, &r_rst);
	sc6531e_adi_read_reg(ADI_ADC_SOFT_RST, &r_srst);
	sc6531e_adi_read_reg(ADI_ADC_CTRL, &r_ctrl);
	sc6531e_adi_read_reg(ADI_ADC_CH_CFG, &r_cfg);
	sc6531e_adi_read_reg(ADI_ADC_SLOW_HW, &r_slow);
	sc6531e_adi_read_reg(ADI_ADC_DATA, &r_data);
	sc6531e_adi_read_reg(ADI_ADC_INT_EN, &r_ien);
	sc6531e_adi_read_reg(ADI_ADC_INT_CLR, &r_iclr);
	sc6531e_adi_read_reg(ADI_ADC_INT_MASK, &r_imsk);
	sc6531e_adi_read_reg(ADI_ADC_INT_RAW, &r_iraw);

	n = scnprintf(tmp, sizeof(tmp),
		      "timeout=%d\nraw=%u\nchgr=%u\ncv=%u\nbatdet=%u\n"
		      "1408=%04x 140c=%04x 1414=%04x 1530=%04x\n"
		      "1300=%04x 1304=%04x 1348=%04x 134c=%04x\n"
		      "1350=%04x 1354=%04x 1358=%04x 135c=%04x\n",
		      timed_out, raw,
		      (chgr_sts >> 2) & 1u,
		      (chgr_sts >> 4) & 1u,
		      (mixed1 >> 9) & 1u,
		      r_en0, r_rst, r_srst, auxad,
		      r_ctrl, r_cfg, r_slow, r_data,
		      r_ien, r_iclr, r_imsk, r_iraw);
	return simple_read_from_buffer(buf, len, ppos, tmp, n);
}

static const struct proc_ops battery_proc_ops = {
	.proc_read	= battery_proc_read,
};

/* Drives KPLED_CTRL (0x82001540): 0 = off (KPLED_PD bit 11), 1..15 = 0.9..79.2 mA. */
static int sc_set_kpled(u32 level)
{
	int ret;

	if (!adi_base)
		return -ENODEV;
	if (level)
		ret = sc6531e_adi_update_bits(ADI_KPLED_CTRL,
					      BIT(11) | (0xfu << 12),
					      level << 12);
	else
		ret = sc6531e_adi_update_bits(ADI_KPLED_CTRL, 0u, BIT(11));
	if (!ret)
		kpled_level = (u8)level;
	return ret;
}

static ssize_t kpled_proc_read(struct file *f, char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[8];
	int n = scnprintf(tmp, sizeof(tmp), "%u\n", kpled_level);

	return simple_read_from_buffer(buf, len, ppos, tmp, n);
}

static ssize_t kpled_proc_write(struct file *f, const char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[16];
	u32 val;
	int ret;

	if (len >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';
	if (kstrtou32(strim(tmp), 10, &val) || val > 15u)
		return -EINVAL;
	ret = sc_set_kpled(val);
	return ret ? ret : (ssize_t)len;
}

static const struct proc_ops kpled_proc_ops = {
	.proc_read	= kpled_proc_read,
	.proc_write	= kpled_proc_write,
};

/* Hardware torch on itel it2163: GPIO_22 (bank 1 @ 0x8A000080, bit 6). */
static int sc_set_torch(int on)
{
	void __iomem *bank;
	u32 mask = BIT(TORCH_GPIO_BIT);

	if (!gpio0_base)
		return -ENODEV;
	bank = gpio0_base + GPIO_BANK1_OFF;
	writel_relaxed(readl_relaxed(bank + GPIO_DMSK) | mask, bank + GPIO_DMSK);
	writel_relaxed(readl_relaxed(bank + GPIO_DIR) | mask, bank + GPIO_DIR);
	writel_relaxed(readl_relaxed(bank + GPIO_INEN) & ~mask, bank + GPIO_INEN);
	if (on)
		writel_relaxed(readl_relaxed(bank + GPIO_DATA) | mask, bank + GPIO_DATA);
	else
		writel_relaxed(readl_relaxed(bank + GPIO_DATA) & ~mask, bank + GPIO_DATA);
	torch_on = on ? 1u : 0u;
	return 0;
}

static ssize_t torch_proc_read(struct file *f, char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[4];
	int n = scnprintf(tmp, sizeof(tmp), "%u\n", torch_on ? 1u : 0u);

	return simple_read_from_buffer(buf, len, ppos, tmp, n);
}

static ssize_t torch_proc_write(struct file *f, const char __user *buf, size_t len, loff_t *ppos)
{
	char tmp[16];
	u32 val;
	int ret;

	if (len >= sizeof(tmp))
		return -EINVAL;
	if (copy_from_user(tmp, buf, len))
		return -EFAULT;
	tmp[len] = '\0';
	if (kstrtou32(strim(tmp), 10, &val) || val > 1u)
		return -EINVAL;
	ret = sc_set_torch(val != 0u);
	return ret ? ret : (ssize_t)len;
}

static const struct proc_ops torch_proc_ops = {
	.proc_read	= torch_proc_read,
	.proc_write	= torch_proc_write,
};

static inline void usb_set_maxpsize(u32 off, u32 n)
{
	u32 v = readl_relaxed(usb_base + off);

	writel_relaxed((v & ~0x7ff000u) | (n << 12), usb_base + off);
}

static inline void usb_set_trsize(u32 off, u32 n)
{
	u32 v = readl_relaxed(usb_base + off);

	writel_relaxed((v & ~0x1ffffu) | n, usb_base + off);
}

static void usb_fifo_write(u32 fifo_off, const u8 *src, u32 len)
{
	u32 i;

	for (i = 0; i < len; i += 4) {
		u32 w = 0;
		u32 n = len - i;

		if (n > 4)
			n = 4;
		if (n > 0) w |= (u32)src[i + 0] << 24;
		if (n > 1) w |= (u32)src[i + 1] << 16;
		if (n > 2) w |= (u32)src[i + 2] << 8;
		if (n > 3) w |= (u32)src[i + 3];
		writel_relaxed(w, usb_base + fifo_off);
	}
}

static void usb_send_ep0(const u8 *src, u32 len)
{
	u32 mps;

	if (len > USB_MAXPKT)
		len = USB_MAXPKT;
	mps = len ? len : USB_MAXPKT;
	usb_set_maxpsize(EP0_CTRL, mps);
	usb_set_trsize(TR_SIZE_IN_EP0, len);
	if (len)
		usb_fifo_write(FIFO_EP0_IN, src, len);
	writel_relaxed(readl_relaxed(usb_base + EP0_CTRL) | BIT(27),
		       usb_base + EP0_CTRL);
}

/* Caller must hold usb_lock. Kicks one packet (splitting exact 64B into 32+32). */
static void usb_ep3_kick_locked(void)
{
	u8 pkt[USB_MAXPKT];
	u32 avail, n, i;

	if (!usb_base || !usb_host_ready || ep3_busy)
		return;
	avail = (ep3_tx_w - ep3_tx_r) & (USB_TX_RING_SIZE - 1);
	if (!avail)
		return;
	n = avail > USB_MAXPKT ? USB_MAXPKT : avail;
	if (n == USB_MAXPKT)
		n = 32;	/* match usbio.c: avoid exact 64B ZLP stall */
	for (i = 0; i < n; i++)
		pkt[i] = ep3_tx_buf[(ep3_tx_r + i) & (USB_TX_RING_SIZE - 1)];
	ep3_tx_r = (ep3_tx_r + n) & (USB_TX_RING_SIZE - 1);

	usb_set_maxpsize(EP3_CTRL, n);
	usb_set_trsize(TRANS_SIZE_EP3, n);
	usb_fifo_write(FIFO_EP3_IN, pkt, n);
	ep3_busy = 1;
	ep3_busy_tick = usb_pump_ticks;
	writel_relaxed(readl_relaxed(usb_base + EP3_CTRL) | BIT(27),
		       usb_base + EP3_CTRL);
}

static size_t usb_send_ep3(const u8 *src, size_t len)
{
	unsigned long flags;
	size_t i;

	if (!usb_base || !usb_host_ready)
		return len;	/* discard when no host is attached so init/sh never stall */
	if (!len || usb_in_service)
		return 0;
	spin_lock_irqsave(&usb_lock, flags);
	for (i = 0; i < len; i++) {
		u32 next = (ep3_tx_w + 1) & (USB_TX_RING_SIZE - 1);

		if (next == ep3_tx_r)
			break;	/* ring full; report partial write for TTY backpressure */
		ep3_tx_buf[ep3_tx_w] = src[i];
		ep3_tx_w = next;
	}
	usb_ep3_kick_locked();
	spin_unlock_irqrestore(&usb_lock, flags);
	return i;
}

static void usb_reset_host_state_locked(int *wake_tty)
{
	int had_data = (ep3_tx_r != ep3_tx_w);

	usb_host_ready = 0;
	ep3_busy = 0;
	ep3_tx_r = 0;
	ep3_tx_w = 0;
	if (usb_base)
		writel_relaxed(0x3fff, usb_base + INT_CLR_EP3);
	if (wake_tty && had_data)
		*wake_tty = 1;
}

static void usb_handle_ep0(int *wake_tty)
{
	u32 sts = readl_relaxed(usb_base + INT_STS_EP0);

	if (sts & BIT(8)) {
		u32 a = readl_relaxed(usb_base + REQ_SETUP_LOW);
		u32 hi = readl_relaxed(usb_base + REQ_SETUP_HIGH);
		u32 widx = hi & 0xffff;
		u32 len = hi >> 16;
		u32 req = (a >> 8) & 0xff;
		u32 wval = (a >> 16) & 0xffff;
		u32 bm = a & 0xff;

		writel_relaxed(0x3fff, usb_base + INT_CLR_EP0);
		if (bm == 0x80 && req == 6) { /* IN: GET_DESCRIPTOR */
			u32 type = a >> 24;
			u32 idx = (a >> 16) & 0xff;
			const u8 *p = NULL;
			u32 n = 0;

			if (type == 1) {
				if (usb_host_ready)
					usb_reset_host_state_locked(wake_tty);
				p = sc_dev_desc;
				n = sizeof(sc_dev_desc);
				usb_ep0_log_mask |= BIT(0);
			} else if (type == 2) {
				p = sc_cfg_desc;
				n = sizeof(sc_cfg_desc);
				usb_ep0_log_mask |= BIT(1);
			} else if (type == 3 && idx == 0) {
				p = sc_langid_desc;
				n = sizeof(sc_langid_desc);
			} else if (type == 3 && idx == 0xee) {
				p = sc_ms_os_string_desc;
				n = sizeof(sc_ms_os_string_desc);
			}
			if (p && len)
				usb_send_ep0(p, len < n ? len : n);
		} else if ((bm == 0xc0 || bm == 0xc1) &&
			   req == MS_VENDOR_CODE && widx == 0x0004) {
			/* MS OS 1.0 Extended Compat ID Feature Descriptor (WinUSB) */
			u32 n = sizeof(sc_ms_os_compat_id_desc);

			if (len)
				usb_send_ep0(sc_ms_os_compat_id_desc, len < n ? len : n);
		} else if (bm == 0x00 && req == 9) { /* OUT: SET_CONFIGURATION (HW auto-ZLP) */
			if (wval == 0) {
				usb_reset_host_state_locked(wake_tty);
			} else {
				usb_host_ready = 1;
				usb_ep0_log_mask |= BIT(2);
			}
		}
		return;
	}
	writel_relaxed(0x3fff, usb_base + INT_CLR_EP0);
}

static void usb_handle_ep3(void)
{
	u32 sts = readl_relaxed(usb_base + INT_STS_EP3);

	writel_relaxed(0x3fff, usb_base + INT_CLR_EP3);
	if (sts & BIT(9)) {
		usb_host_ready = 1;
		ep3_busy = 0;
		usb_ep3_kick_locked();
	}
}

static void usb_handle_ep2(void)
{
	u8 buf[USB_MAXPKT];
	u32 len, i;
	u32 sts = readl_relaxed(usb_base + INT_STS_EP2);

	if (sts & 1) {
		usb_host_ready = 1; /* host is talking on bulk OUT */
		len = readl_relaxed(usb_base + EP2_CTRL) & 0x3ff;
		if (len > USB_MAXPKT)
			len = USB_MAXPKT;
		for (i = 0; i < len; i += 4) {
			u32 w = readl_relaxed(usb_base + FIFO_EP2_OUT);
			u32 rem = len - i;

			if (rem > 0) buf[i + 0] = (w >> 24) & 0xff;
			if (rem > 1) buf[i + 1] = (w >> 16) & 0xff;
			if (rem > 2) buf[i + 2] = (w >> 8) & 0xff;
			if (rem > 3) buf[i + 3] = w & 0xff;
		}
		writel_relaxed(0x3fff, usb_base + INT_CLR_EP2);
		writel_relaxed(readl_relaxed(usb_base + EP2_CTRL) | BIT(28),
			       usb_base + EP2_CTRL);
		if (len) {
			tty_insert_flip_string(&sc_tty_port, buf, len);
			tty_flip_buffer_push(&sc_tty_port);
		}
		return;
	}
	writel_relaxed(0x3fff, usb_base + INT_CLR_EP2);
}

static void sc6531e_usb_flush_logs(u8 mask)
{
	if (mask & BIT(0))
		pr_info("usb: EP0 GET_DESC(DEV)\n");
	if (mask & BIT(1))
		pr_info("usb: EP0 GET_DESC(CFG)\n");
	if (mask & BIT(2))
		pr_info("usb: EP0 SET_CFG OK!\n");
}

/* Shared handler called by both IRQ 37 and the 10 ms fallback pump timer.
 * Caller must hold usb_lock. Returns deferred EP0 log bits to print unlocked. */
static u8 sc6531e_usb_service(int force_poll, int *wake_tty)
{
	u32 mask, old_r;
	u8 new_logs = 0;

	if (!usb_base)
		return 0;
	usb_in_service = 1;
	old_r = ep3_tx_r;
	if (force_poll || !intc1_base ||
	    (readl_relaxed(intc1_base + INTC1_RAW_STS) & BIT(5))) {
		mask = readl_relaxed(usb_base + USB_INT_STS);
		if (mask & 0x3fff) {
			if (mask & BIT(10))
				usb_handle_ep2();
			if (mask & BIT(11))
				usb_handle_ep3();
			if (mask & BIT(8))
				usb_handle_ep0(wake_tty);
			writel_relaxed(0x7f, usb_base + USB_INT_CLR);
		}
	}
	if (ep3_busy && (usb_pump_ticks - ep3_busy_tick) >= USB_TX_BUSY_TICKS) {
		if (readl_relaxed(usb_base + INT_STS_EP3) & BIT(9)) {
			writel_relaxed(0x3fff, usb_base + INT_CLR_EP3);
			ep3_busy = 0;
		} else if ((usb_pump_ticks - ep3_busy_tick) >= USB_TX_DISCONN_TICKS) {
			usb_reset_host_state_locked(wake_tty);
		}
	}
	if (!ep3_busy)
		usb_ep3_kick_locked();
	if (wake_tty && ep3_tx_r != old_r) {
		u32 used = (ep3_tx_w - ep3_tx_r) & (USB_TX_RING_SIZE - 1);
		u32 free_sp = (USB_TX_RING_SIZE - 1) - used;

		if (!used || free_sp >= 512)
			*wake_tty = 1;
	}

	new_logs = usb_ep0_log_mask & ~usb_ep0_logged_mask;
	usb_ep0_logged_mask |= new_logs;
	usb_in_service = 0;
	return new_logs;
}

static irqreturn_t sc6531e_usb_irq(int irq, void *dev_id)
{
	unsigned long flags;
	int wake_tty = 0;
	u8 logs;

	spin_lock_irqsave(&usb_lock, flags);
	logs = sc6531e_usb_service(0, &wake_tty);
	spin_unlock_irqrestore(&usb_lock, flags);
	if (wake_tty)
		tty_port_tty_wakeup(&sc_tty_port);
	if (logs)
		sc6531e_usb_flush_logs(logs);
	return IRQ_HANDLED;
}

static void usb_pump_cb(struct timer_list *t)
{
	unsigned long flags;
	int wake_tty = 0;
	u8 logs;

	spin_lock_irqsave(&usb_lock, flags);
	++usb_pump_ticks;
	logs = sc6531e_usb_service(1, &wake_tty);
	spin_unlock_irqrestore(&usb_lock, flags);
	if (wake_tty)
		tty_port_tty_wakeup(&sc_tty_port);
	if (logs)
		sc6531e_usb_flush_logs(logs);

	mod_timer(&usb_pump_timer, jiffies + max(1, HZ / 100));
}

static int sc_tty_open(struct tty_struct *tty, struct file *filp)
{
	return tty_port_open(&sc_tty_port, tty, filp);
}

static void sc_tty_close(struct tty_struct *tty, struct file *filp)
{
	tty_port_close(&sc_tty_port, tty, filp);
}

static ssize_t sc_tty_write(struct tty_struct *tty, const u8 *buf, size_t count)
{
	return (ssize_t)usb_send_ep3(buf, count);
}

static unsigned int sc_tty_write_room(struct tty_struct *tty)
{
	unsigned long flags;
	u32 used;

	if (!usb_base || !usb_host_ready)
		return USB_TX_RING_SIZE - 1;
	spin_lock_irqsave(&usb_lock, flags);
	used = (ep3_tx_w - ep3_tx_r) & (USB_TX_RING_SIZE - 1);
	spin_unlock_irqrestore(&usb_lock, flags);
	return (USB_TX_RING_SIZE - 1) - used;
}

static const struct tty_port_operations sc_tty_port_ops = { };

static const struct tty_operations sc_tty_ops = {
	.open		= sc_tty_open,
	.close		= sc_tty_close,
	.write		= sc_tty_write,
	.write_room	= sc_tty_write_room,
};

static void sc_con_write(struct console *co, const char *s, unsigned int count)
{
	usb_send_ep3((const u8 *)s, count);
}

static struct tty_driver *sc_con_device(struct console *co, int *index)
{
	*index = 0;
	return sc_tty_drv;
}

static struct console sc_console = {
	.name	= "ttySC",
	.write	= sc_con_write,
	.device	= sc_con_device,
	.flags	= CON_PRINTBUFFER,
	.index	= 0,
};

/* Minimal /dev/pico control device so sc6531e-linux userland tools run cleanly. */
static ssize_t pico_read(struct file *f, char __user *buf, size_t len, loff_t *p)
{
	static const char msg[] = "ok\n";

	return simple_read_from_buffer(buf, len, p, msg, sizeof(msg) - 1);
}

static ssize_t pico_write(struct file *f, const char __user *buf, size_t len, loff_t *p)
{
	return len;
}

static const struct file_operations pico_fops = {
	.owner	= THIS_MODULE,
	.read	= pico_read,
	.write	= pico_write,
};

static struct miscdevice pico_dev = {
	.minor	= 240,
	.name	= "pico",
	.fops	= &pico_fops,
};

static void sc6531e_usb_arm_eps(void)
{
	writel_relaxed(readl_relaxed(usb_base + USB_CTRL) | BIT(0), usb_base + USB_CTRL);
	usb_set_maxpsize(EP0_CTRL, 8);
	writel_relaxed(BIT(8), usb_base + INT_CLR_EP0);
	writel_relaxed(BIT(8), usb_base + INT_CTRL_EP0);
	writel_relaxed(readl_relaxed(usb_base + EP0_CTRL) | BIT(28), usb_base + EP0_CTRL);

	usb_set_maxpsize(EP2_CTRL, USB_MAXPKT);
	usb_set_trsize(RCV_DATA_EP2, 0x2000);
	writel_relaxed(0x3fff, usb_base + INT_CLR_EP2);
	writel_relaxed(1, usb_base + INT_CTRL_EP2);
	writel_relaxed(readl_relaxed(usb_base + EP2_CTRL) | BIT(25) | BIT(28),
		       usb_base + EP2_CTRL);

	usb_set_maxpsize(EP3_CTRL, USB_MAXPKT);
	usb_set_trsize(TRANS_SIZE_EP3, USB_MAXPKT);
	writel_relaxed(0x3fff, usb_base + INT_CLR_EP3);
	writel_relaxed(BIT(9), usb_base + INT_CTRL_EP3);
	writel_relaxed(readl_relaxed(usb_base + EP3_CTRL) | BIT(25),
		       usb_base + EP3_CTRL);
	writel_relaxed(15, usb_base + USB_TIMEOUT_LMT);
}

static void __noreturn sc_wdg_reset(u32 ticks)
{
	unsigned long flags;

	local_irq_disable();
	if (!adi_base)
		for (;;)
			cpu_relax();
	spin_lock_irqsave(&adi_lock, flags);
	/* Enable SC6531E watchdog clock/module (exact fpdoom sys_wdg_reset sequence). */
	sc_adi_write(ADI_ANA_EN0, sc_adi_read(ADI_ANA_EN0) | BIT(2));
	sc_adi_write(ADI_ANA_EN1, sc_adi_read(ADI_ANA_EN1) | BIT(2));
	sc_adi_write(ADI_WDG_LOCK, 0xe551u);
	sc_adi_write(ADI_WDG_CTRL, sc_adi_read(ADI_WDG_CTRL) | 9u);
	sc_adi_write(ADI_WDG_LOAD_LOW, ticks & 0xffffu);
	sc_adi_write(ADI_WDG_LOAD_HIGH, ticks >> 16);
	sc_adi_write(ADI_WDG_CTRL, sc_adi_read(ADI_WDG_CTRL) | 2u);
	sc_adi_write(ADI_WDG_LOCK, (~0xe551u) & 0xffffu);
	spin_unlock_irqrestore(&adi_lock, flags);
	for (;;)
		cpu_relax();
}

static int sc_restart_notify(struct notifier_block *nb, unsigned long action, void *data)
{
	(void)nb;
	(void)action;
	(void)data;
	sc_wdg_reset(3276u);	/* ~100 ms @ 32768 Hz */
	return NOTIFY_DONE;
}

static struct notifier_block sc_restart_nb = {
	.notifier_call	= sc_restart_notify,
	.priority	= 128,
};

static void sc_power_off(void)
{
	unsigned long flags;

	local_irq_disable();
	if (adi_base) {
		spin_lock_irqsave(&adi_lock, flags);
		/* Turn off backlight and soft-disconnect USB D+ pull-up. */
		sc_adi_write(ADI_WHTLED_CTRL, (sc_adi_read(ADI_WHTLED_CTRL) & ~0x1fu) | 1u);
		sc_adi_write(ADI_LDO_USB, sc_adi_read(ADI_LDO_USB) | 1u);
		spin_unlock_irqrestore(&adi_lock, flags);
	}
	/* fpdoom sys_exit() uses a 0.5 s watchdog reset (0x4000 @ 32768 Hz). */
	sc_wdg_reset(0x4000u);
}

static int __init sc6531e_usb_init(void)
{
	struct device_node *np;
	void __iomem *ahb_pwr = NULL, *gr_ctrl = NULL;
	unsigned long flags;
	int irq, ret;

	np = of_find_compatible_node(NULL, NULL, "sprd,sc6531e-usb-console");
	if (!np)
		return -ENODEV;

	usb_base = of_iomap(np, 0);
	irq = irq_of_parse_and_map(np, 0);
	of_node_put(np);
	if (!usb_base || !irq) {
		ret = -EINVAL;
		goto err_unmap;
	}

	ahb_pwr = ioremap(AHB_USB_PWR_ADDR, 4);
	gr_ctrl = ioremap(GR_USB_CTRL_ADDR, 4);
	adi_base = ioremap(ADI_BASE_ADDR, 0x2000);
	intc1_base = ioremap(INTC1_BASE_ADDR, 0x40);
	gpio0_base = ioremap(GPIO0_BASE_ADDR, 0x100);
	gclk_base = ioremap(0x8b000000u, 0x1100);
	if (gclk_base)
		writel((1u << 23) | (1u << 7), gclk_base + 0x10a8);
	if (!ahb_pwr || !gr_ctrl || !adi_base || !intc1_base) {
		ret = -ENOMEM;
		goto err_unmap;
	}

	/* Exact fpj2me cold-boot SC6531E UDC sequence (1782:4d00): */
	writel_relaxed(BIT(4), ahb_pwr);
	writel_relaxed(readl_relaxed(gr_ctrl) | BIT(5), gr_ctrl);
	mdelay(300);

	/* Soft-disconnect D+ pull-up while reconfiguring UDC. */
	spin_lock_irqsave(&adi_lock, flags);
	sc_adi_write(ADI_LDO_USB, sc_adi_read(ADI_LDO_USB) | 1u);
	spin_unlock_irqrestore(&adi_lock, flags);
	mdelay(20);

	writel_relaxed(readl_relaxed(usb_base + USB_CTRL) | BIT(1), usb_base + USB_CTRL);
	writel_relaxed(readl_relaxed(usb_base + USB_CTRL) | BIT(0), usb_base + USB_CTRL);
	sc6531e_usb_arm_eps();

	iounmap(ahb_pwr);
	iounmap(gr_ctrl);
	ahb_pwr = NULL;
	gr_ctrl = NULL;

	tty_port_init(&sc_tty_port);
	sc_tty_port.ops = &sc_tty_port_ops;
	sc_tty_drv = tty_alloc_driver(1, TTY_DRIVER_REAL_RAW);
	if (IS_ERR(sc_tty_drv)) {
		ret = PTR_ERR(sc_tty_drv);
		sc_tty_drv = NULL;
		goto err_unmap;
	}

	sc_tty_drv->driver_name = "sc6531e_usb";
	sc_tty_drv->name = "ttySC";
	sc_tty_drv->major = 229;
	sc_tty_drv->minor_start = 0;
	sc_tty_drv->type = TTY_DRIVER_TYPE_SERIAL;
	sc_tty_drv->subtype = SERIAL_TYPE_NORMAL;
	sc_tty_drv->init_termios = tty_std_termios;
	tty_set_operations(sc_tty_drv, &sc_tty_ops);
	tty_port_link_device(&sc_tty_port, sc_tty_drv, 0);

	ret = tty_register_driver(sc_tty_drv);
	if (ret)
		goto err_tty;

	proc_create("backlight", 0644, NULL, &bl_proc_ops);
	proc_create("usb_ready", 0444, NULL, &usb_ready_proc_ops);
	proc_create("battery", 0444, NULL, &battery_proc_ops);
	proc_create("kpled", 0644, NULL, &kpled_proc_ops);
	proc_create("torch", 0644, NULL, &torch_proc_ops);

	/* Arm IRQ 37 AND 10 ms fallback pump BEFORE asserting D+ pull-up! */
	ret = request_irq(irq, sc6531e_usb_irq, 0, "sc6531e-usb", NULL);
	if (ret)
		pr_warn("sc6531e-usb: request_irq(%d) failed (%d), using timer poll\n", irq, ret);

	timer_setup(&usb_pump_timer, usb_pump_cb, 0);
	mod_timer(&usb_pump_timer, jiffies + max(1, HZ / 100));

	register_console(&sc_console);
	misc_register(&pico_dev);
	register_restart_handler(&sc_restart_nb);
	pm_power_off = sc_power_off;

	/* D+ pull-up ON LAST (exact fpj2me order) -> host enumerates 1782:4d00. */
	spin_lock_irqsave(&adi_lock, flags);
	sc_adi_write(ADI_LDO_USB, sc_adi_read(ADI_LDO_USB) & ~1u);
	spin_unlock_irqrestore(&adi_lock, flags);

	pr_info("sc6531e-usb: cold-boot init done, D+ pull-up asserted (irq %d)\n", irq);
	return 0;

err_tty:
	tty_driver_kref_put(sc_tty_drv);
	sc_tty_drv = NULL;
err_unmap:
	if (ahb_pwr) iounmap(ahb_pwr);
	if (gr_ctrl) iounmap(gr_ctrl);
	if (adi_base) { iounmap(adi_base); adi_base = NULL; }
	if (intc1_base) { iounmap(intc1_base); intc1_base = NULL; }
	if (gpio0_base) { iounmap(gpio0_base); gpio0_base = NULL; }
	if (gclk_base) { iounmap(gclk_base); gclk_base = NULL; }
	if (usb_base) { iounmap(usb_base); usb_base = NULL; }
	return ret;
}
device_initcall(sc6531e_usb_init);
