// SPDX-License-Identifier: GPL-2.0
/*
 * Spreadtrum SC6531E strictly READ-ONLY SDIO0 char driver (/dev/sd0, c 231:0).
 *
 * - Zero CONFIG_BLOCK / CONFIG_MMC / CONFIG_FAT_FS bloat.
 * - Uses PIO (buf_port) guarded by a mutex (never irqsave spinlock) so USB
 *   and TIM2 IRQs stay responsive during sector reads.
 * - Lazy-initializes on first open/read/ioctl so missing cards never stall boot.
 * - Bounded jiffies timeouts on every SDIO polling loop.
 * - Shares ADI access safely with sc6531e-usb via sc6531e_adi_update_bits().
 */
#include <linux/cdev.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/ioctl.h>
#include <linux/jiffies.h>
#include <linux/mutex.h>
#include <linux/proc_fs.h>
#include <linux/seq_file.h>
#include <linux/uaccess.h>

#define SD_MAJOR		231
#define SD_MINOR		0
#define SD_SECTOR_SIZE		512u

#define SDIO0_BASE_ADDR		0x20700000u
#define AHB_SDIO_RST_SET_ADDR	0x20501040u
#define AHB_SDIO_RST_CLR_ADDR	0x20502040u
#define AHB_SDIO_EB_ADDR	0x20501080u
#define AHB_SDIO_SLOT_ADDR	0x205000b0u
#define CLK_SDIO_MUX_ADDR	0x8d200044u
#define PIN_SDIO_BASE_ADDR	0x8c00009cu
#define ADI_LDO_SD_REG1		0x145cu
#define ADI_LDO_SD_REG2		0x1460u

/* SDIO0 register offsets (matches fpdoom/sdio.c sdio_base_t) */
#define SDIO_DMA_ADDR		0x00
#define SDIO_BLK_SIZE		0x04
#define SDIO_ARG		0x08
#define SDIO_TR_MODE		0x0c
#define SDIO_RESP0		0x10
#define SDIO_RESP1		0x14
#define SDIO_RESP2		0x18
#define SDIO_RESP3		0x1c
#define SDIO_BUF_PORT		0x20
#define SDIO_STATE		0x24
#define SDIO_CTRL1		0x28
#define SDIO_CTRL2		0x2c
#define SDIO_INT_ST		0x30
#define SDIO_INT_EN		0x34
#define SDIO_INT_SIG		0x38

#define SDIO_CMD_DATA		BIT(21)
#define SDIO_CMD_IND_CHK	BIT(20)
#define SDIO_CMD_CRC_CHK	BIT(19)
#define SDIO_CMD_RESP_0		(0u << 16)
#define SDIO_CMD_RESP_136	(1u << 16)
#define SDIO_CMD_RESP_48	(2u << 16)
#define SDIO_CMD_RESP_48_BUSY	(3u << 16)
#define SDIO_CMD_DATA_READ	BIT(4)

#define SDIO_INT_TARGET_RESP	BIT(28)
#define SDIO_INT_DATA_END	BIT(22)
#define SDIO_INT_DATA_CRC	BIT(21)
#define SDIO_INT_DATA_TIMEOUT	BIT(20)
#define SDIO_INT_CMD_INDEX	BIT(19)
#define SDIO_INT_CMD_END	BIT(18)
#define SDIO_INT_CMD_CRC	BIT(17)
#define SDIO_INT_CMD_TIMEOUT	BIT(16)
#define SDIO_INT_ERR		BIT(15)
#define SDIO_INT_TR_COMPLETE	BIT(1)
#define SDIO_INT_CMD_COMPLETE	BIT(0)

#define SDIO_MAKE_CMD(cmd, resp) (((cmd) << 24) | SDIO_CMD_RESP_##resp)
#define SDIO_INT_COMMON (SDIO_INT_CMD_COMPLETE | SDIO_INT_TARGET_RESP | \
			 SDIO_INT_CMD_INDEX | SDIO_INT_CMD_END | \
			 SDIO_INT_CMD_CRC | SDIO_INT_CMD_TIMEOUT)
#define SDIO_INT_R2 (SDIO_INT_CMD_COMPLETE | SDIO_INT_TARGET_RESP | \
		     SDIO_INT_CMD_END | SDIO_INT_CMD_CRC | SDIO_INT_CMD_TIMEOUT)
#define SDIO_INT_DATA_RD (SDIO_INT_COMMON | SDIO_INT_DATA_END | \
			  SDIO_INT_DATA_CRC | SDIO_INT_DATA_TIMEOUT | \
			  SDIO_INT_TR_COMPLETE)

#define SDIO_CMD0_TR	SDIO_MAKE_CMD(0, 0)
#define SDIO_CMD2_TR	(SDIO_MAKE_CMD(2, 136) | SDIO_CMD_CRC_CHK)
#define SDIO_CMD3_TR	(SDIO_MAKE_CMD(3, 48) | SDIO_CMD_IND_CHK | SDIO_CMD_CRC_CHK)
#define SDIO_CMD7_TR	(SDIO_MAKE_CMD(7, 48_BUSY) | SDIO_CMD_IND_CHK | SDIO_CMD_CRC_CHK)
#define SDIO_CMD8_TR	(SDIO_MAKE_CMD(8, 48) | SDIO_CMD_IND_CHK | SDIO_CMD_CRC_CHK)
#define SDIO_CMD9_TR	(SDIO_MAKE_CMD(9, 136) | SDIO_CMD_CRC_CHK)
#define SDIO_CMD16_TR	(SDIO_MAKE_CMD(16, 48) | SDIO_CMD_IND_CHK | SDIO_CMD_CRC_CHK)
#define SDIO_CMD17_TR	(SDIO_MAKE_CMD(17, 48) | SDIO_CMD_IND_CHK | SDIO_CMD_CRC_CHK | \
			 SDIO_CMD_DATA_READ | SDIO_CMD_DATA)
#define SDIO_CMD55_TR	(SDIO_MAKE_CMD(55, 48) | SDIO_CMD_IND_CHK | SDIO_CMD_CRC_CHK)
#define SDIO_ACMD6_TR	(SDIO_MAKE_CMD(6, 48) | SDIO_CMD_IND_CHK | SDIO_CMD_CRC_CHK)
#define SDIO_ACMD41_TR	SDIO_MAKE_CMD(41, 48)
#define SDIO_ACMD41_INT (SDIO_INT_CMD_COMPLETE | SDIO_INT_TARGET_RESP | \
			 SDIO_INT_CMD_END | SDIO_INT_CMD_TIMEOUT)

#define SD_IOC_GET_INFO	_IOR('S', 1, struct sc6531e_sd_info)

struct sc6531e_sd_info {
	u32 sectors;
	u32 type;	/* 0 = none, 1 = SDSC, 2 = SDHC/SDXC */
	u32 rca;
	u32 state;	/* 0 = uninit, 1 = ready, 2 = error */
};

extern int sc6531e_adi_update_bits(u32 off, u32 clr, u32 set);

static void __iomem *sdio_base;
static struct cdev sd_cdev;
static DEFINE_MUTEX(sd_lock);

static u32 sd_state;		/* 0 = uninit, 1 = ready, 2 = error */
static u32 sd_type;		/* 0 = none, 1 = SDSC, 2 = SDHC/SDXC */
static u32 sd_shl;		/* 0 = SDHC/SDXC, 9 = SDSC */
static u32 sd_rca;
static u32 sd_sectors;
static u32 sd_last_cmd;
static int sd_last_err;
static u32 sd_last_int_st;

static u8 sd_bounce[SD_SECTOR_SIZE] __aligned(4);
static u32 sd_bounce_lba;
static int sd_bounce_valid;

static int sdio_wait_mask(u32 off, u32 mask, int set, unsigned long ms)
{
	unsigned long deadline = jiffies + msecs_to_jiffies(ms);

	for (;;) {
		u32 v = readl_relaxed(sdio_base + off);

		if (set ? (v & mask) : !(v & mask))
			return 0;
		if (time_after(jiffies, deadline))
			return -ETIMEDOUT;
		cpu_relax();
	}
}

static int sdio_sw_reset(void)
{
	writel_relaxed(readl_relaxed(sdio_base + SDIO_CTRL2) | BIT(24),
		       sdio_base + SDIO_CTRL2);
	return sdio_wait_mask(SDIO_CTRL2, BIT(24), 0, 200);
}

static int sdio_intclk_on(void)
{
	writel_relaxed(readl_relaxed(sdio_base + SDIO_CTRL2) | 1u,
		       sdio_base + SDIO_CTRL2);
	return sdio_wait_mask(SDIO_CTRL2, 2u, 1, 200);
}

static int sdio_sdclk_on(void)
{
	writel_relaxed(readl_relaxed(sdio_base + SDIO_CTRL2) | 4u,
		       sdio_base + SDIO_CTRL2);
	return sdio_wait_mask(SDIO_CTRL2, 2u, 1, 200);
}

static void sdio_sdclk_off(void)
{
	writel_relaxed(readl_relaxed(sdio_base + SDIO_CTRL2) & ~4u,
		       sdio_base + SDIO_CTRL2);
}

static void sdio_sdfreq_val(u32 val)
{
	u32 c2 = readl_relaxed(sdio_base + SDIO_CTRL2);

	writel_relaxed((c2 & ~(0xffu << 8)) | ((val & 0xffu) << 8),
		       sdio_base + SDIO_CTRL2);
}

static void sdio_data_timeout(u32 cnt)
{
	u32 ie = readl_relaxed(sdio_base + SDIO_INT_EN);

	writel_relaxed(ie & ~BIT(20), sdio_base + SDIO_INT_EN);
	writel_relaxed((readl_relaxed(sdio_base + SDIO_CTRL2) & ~(15u << 16)) |
		       ((cnt & 15u) << 16), sdio_base + SDIO_CTRL2);
	writel_relaxed(ie, sdio_base + SDIO_INT_EN);
}

static void sdio_ahb_reset(void)
{
	void __iomem *rst_s = ioremap(AHB_SDIO_RST_SET_ADDR, 4);
	void __iomem *rst_c = ioremap(AHB_SDIO_RST_CLR_ADDR, 4);

	if (rst_s && rst_c) {
		writel_relaxed(0x100u, rst_s);
		udelay(100);
		writel_relaxed(0x100u, rst_c);
		udelay(100);
	}
	if (rst_s)
		iounmap(rst_s);
	if (rst_c)
		iounmap(rst_c);
}

static void sdio_reset_cmd_dat(void)
{
	writel_relaxed(readl_relaxed(sdio_base + SDIO_CTRL2) | BIT(25) | BIT(26),
		       sdio_base + SDIO_CTRL2);
	sdio_wait_mask(SDIO_CTRL2, BIT(25) | BIT(26), 0, 50);
}

static int sdio_cmd(u32 cmd_tr, u32 arg, u32 cmd_int, u8 *data, u32 size, u32 *resp)
{
	u32 clr = 0x11ff01ffu;
	u32 st = 0;
	unsigned long deadline;
	int ret = 0;

	if (data && (size & 3u))
		return -EINVAL;
	sd_last_cmd = cmd_tr >> 24;
	ret = sdio_sdclk_on();
	if (ret) {
		sd_last_err = ret;
		return ret;
	}

	writel_relaxed(readl_relaxed(sdio_base + SDIO_INT_EN) & ~clr,
		       sdio_base + SDIO_INT_EN);
	writel_relaxed(clr, sdio_base + SDIO_INT_ST);
	writel_relaxed(readl_relaxed(sdio_base + SDIO_INT_EN) | cmd_int,
		       sdio_base + SDIO_INT_EN);

	if (data) {
		u32 bsz = (1u << 16) | ((size & 0x1000u) << 3) | (7u << 12) | (size & 0xfffu);
		writel_relaxed(bsz, sdio_base + SDIO_BLK_SIZE);
	}

	writel_relaxed(arg, sdio_base + SDIO_ARG);
	writel_relaxed((readl_relaxed(sdio_base + SDIO_TR_MODE) & 0xc004ff80u) | cmd_tr,
		       sdio_base + SDIO_TR_MODE);

	if (data) {
		u32 i;
		u32 *p = (u32 *)data;

		deadline = jiffies + msecs_to_jiffies(500);
		for (i = 0; i < size; i += 4) {
			for (;;) {
				st = readl_relaxed(sdio_base + SDIO_INT_ST);
				if (st & (SDIO_INT_ERR | SDIO_INT_DATA_TIMEOUT | SDIO_INT_CMD_TIMEOUT)) {
					ret = (st & (SDIO_INT_DATA_TIMEOUT | SDIO_INT_CMD_TIMEOUT)) ? -ETIMEDOUT : -EIO;
					goto out;
				}
				if (readl_relaxed(sdio_base + SDIO_STATE) & BIT(11))
					break;
				if (time_after(jiffies, deadline)) {
					ret = -ETIMEDOUT;
					goto out;
				}
				cpu_relax();
			}
			*p++ = readl_relaxed(sdio_base + SDIO_BUF_PORT);
		}
	}

	deadline = jiffies + msecs_to_jiffies(500);
	for (;;) {
		st = readl_relaxed(sdio_base + SDIO_INT_ST);
		if (st & (SDIO_INT_ERR | SDIO_INT_CMD_TIMEOUT | SDIO_INT_DATA_TIMEOUT))
			break;
		if (data) {
			if ((st & (SDIO_INT_CMD_COMPLETE | SDIO_INT_TR_COMPLETE)) ==
			    (SDIO_INT_CMD_COMPLETE | SDIO_INT_TR_COMPLETE))
				break;
		} else {
			if (st & SDIO_INT_CMD_COMPLETE)
				break;
		}
		if (time_after(jiffies, deadline)) {
			ret = -ETIMEDOUT;
			goto out;
		}
		cpu_relax();
	}

	if (resp) {
		resp[0] = readl_relaxed(sdio_base + SDIO_RESP0);
		if ((cmd_tr & (3u << 16)) == SDIO_CMD_RESP_136) {
			resp[1] = readl_relaxed(sdio_base + SDIO_RESP1);
			resp[2] = readl_relaxed(sdio_base + SDIO_RESP2);
			resp[3] = readl_relaxed(sdio_base + SDIO_RESP3);
		}
	}

	if ((st & (SDIO_INT_ERR | SDIO_INT_CMD_TIMEOUT | SDIO_INT_DATA_TIMEOUT)) ||
	    !(st & SDIO_INT_CMD_COMPLETE))
		ret = (st & (SDIO_INT_CMD_TIMEOUT | SDIO_INT_DATA_TIMEOUT)) ? -ETIMEDOUT : -EIO;

out:
	if (ret)
		sdio_reset_cmd_dat();
	sd_last_int_st = st;
	sd_last_err = ret;
	sdio_sdclk_off();
	return ret;
}

static int sc_sd_hw_init_locked(void)
{
	void __iomem *eb, *slot, *clk, *pins;
	u32 resp[4] = { 0 };
	u32 sd_ver = 0, rca = 0, csd_ver;
	unsigned long deadline;
	int i, ret;

	sd_state = 2;
	sd_type = 0;
	sd_sectors = 0;
	sd_rca = 0;
	sd_bounce_valid = 0;

	if (!sdio_base) {
		sdio_base = ioremap(SDIO0_BASE_ADDR, 0x100);
		if (!sdio_base)
			return -ENOMEM;
	}

	eb = ioremap(AHB_SDIO_EB_ADDR, 4);
	slot = ioremap(AHB_SDIO_SLOT_ADDR, 4);
	clk = ioremap(CLK_SDIO_MUX_ADDR, 4);
	pins = ioremap(PIN_SDIO_BASE_ADDR, 0x18);
	if (!eb || !slot || !clk || !pins) {
		if (eb) iounmap(eb);
		if (slot) iounmap(slot);
		if (clk) iounmap(clk);
		if (pins) iounmap(pins);
		return -ENOMEM;
	}

	/* Enable AHB SDIO0 clock gate, reset, select slot 0, 48 MHz mux. */
	writel_relaxed(0x200u, eb);
	sdio_ahb_reset();
	writel_relaxed(readl_relaxed(slot) & ~3u, slot);
	writel_relaxed((readl_relaxed(clk) & ~7u) | 2u, clk);

	/* SW reset + intclk sequence from fpdoom/sdio.c */
	ret = sdio_sw_reset();
	if (ret) {
		iounmap(eb); iounmap(slot); iounmap(clk); iounmap(pins);
		sd_last_err = ret;
		return ret;
	}
	ret = sdio_intclk_on();
	if (ret) {
		iounmap(eb); iounmap(slot); iounmap(clk); iounmap(pins);
		sd_last_err = ret;
		return ret;
	}
	ret = sdio_sw_reset();
	if (ret) {
		iounmap(eb); iounmap(slot); iounmap(clk); iounmap(pins);
		sd_last_err = ret;
		return ret;
	}
	sdio_ahb_reset();

	writel_relaxed(readl_relaxed(sdio_base + SDIO_CTRL1) & ~0x26u,
		       sdio_base + SDIO_CTRL1); /* 1-bit, normal speed */

	/* Pinmux clk0, cmd, d0..d3 (0x8c00009c..0x8c0000b0, state=0 -> 0x80) */
	for (i = 0; i < 6; i++) {
		u32 v = readl_relaxed(pins + i * 4);
		writel_relaxed((v & ~0xc0u) | 0x80u, pins + i * 4);
	}
	udelay(100);

	iounmap(eb);
	iounmap(slot);
	iounmap(clk);
	iounmap(pins);

	/* Power on microSD LDO safely via shared ADI lock. */
	ret = sc6531e_adi_update_bits(ADI_LDO_SD_REG2, 1u, 0u);
	if (ret) {
		sd_last_err = ret;
		return ret;
	}

	sdio_sdfreq_val(0x40u);
	ret = sdio_intclk_on();
	if (ret)
		goto err_pwr_off;
	ret = sdio_sdclk_on();
	if (ret)
		goto err_pwr_off;
	msleep(100);
	sdio_data_timeout(14u);

	/* CMD0: GO_IDLE_STATE */
	sdio_cmd(SDIO_CMD0_TR, 0, SDIO_INT_CMD_COMPLETE, NULL, 0, NULL);

	/* CMD8: SEND_IF_COND */
	deadline = jiffies + msecs_to_jiffies(400);
	for (;;) {
		ret = sdio_cmd(SDIO_CMD8_TR, 0x1aau, SDIO_INT_COMMON, NULL, 0, resp);
		if (!ret && resp[0] == 0x1aau) {
			sd_ver = 1;
			break;
		}
		if (ret == -ETIMEDOUT && time_before(jiffies, deadline)) {
			msleep(15);
			continue;
		}
		if (ret == -ETIMEDOUT)
			break;
		goto err_pwr_off;
	}

	/* CMD55 + ACMD41 */
	deadline = jiffies + msecs_to_jiffies(1500);
	for (;;) {
		ret = sdio_cmd(SDIO_CMD55_TR, 0, SDIO_INT_COMMON, NULL, 0, NULL);
		if (!ret)
			ret = sdio_cmd(SDIO_ACMD41_TR, 0xff8000u | (sd_ver << 30),
				       SDIO_ACMD41_INT, NULL, 0, resp);
		if (!ret && (s32)resp[0] < 0)
			break;
		if (time_after(jiffies, deadline)) {
			ret = -ENODEV;
			goto err_pwr_off;
		}
		msleep(20);
	}

	if (sd_ver == 1 && ((resp[0] >> 30) & 1u)) {
		sd_shl = 0;
		sd_type = 2;	/* SDHC / SDXC */
	} else {
		sd_shl = 9;
		sd_type = 1;	/* SDSC */
	}

	/* CMD2: ALL_SEND_CID */
	ret = sdio_cmd(SDIO_CMD2_TR, 0, SDIO_INT_R2, NULL, 0, resp);
	if (ret)
		goto err_pwr_off;

	/* CMD3: SEND_RELATIVE_ADDR */
	ret = sdio_cmd(SDIO_CMD3_TR, 0, SDIO_INT_COMMON, NULL, 0, resp);
	if (ret)
		goto err_pwr_off;
	rca = resp[0] & 0xffff0000u;
	sd_rca = rca >> 16;

	/* CMD9: SEND_CSD (capacity extraction; SDHCI R2 omits CRC7 byte) */
	ret = sdio_cmd(SDIO_CMD9_TR, rca, SDIO_INT_R2, NULL, 0, resp);
	if (ret)
		goto err_pwr_off;
	csd_ver = (resp[3] >> 22) & 3u;
	if (csd_ver == 1u) {
		u32 c_size = (resp[1] >> 8) & 0x3fffffu;
		u64 secs = (u64)(c_size + 1u) * 1024u;
		sd_sectors = secs > 0xffffffffu ? 0xffffffffu : (u32)secs;
	} else if (csd_ver == 0u) {
		u32 read_bl_len = (resp[2] >> 8) & 0xfu;
		u32 c_size = ((resp[2] & 0x3u) << 10) | ((resp[1] >> 22) & 0x3ffu);
		u32 c_size_mult = (resp[1] >> 7) & 0x7u;
		u32 shift = c_size_mult + 2u + read_bl_len;
		u64 secs = (shift >= 9u && shift < 41u) ? ((u64)(c_size + 1u) << (shift - 9u)) : 0u;
		sd_sectors = secs > 0xffffffffu ? 0xffffffffu : (u32)secs;
	} else {
		sd_sectors = 0u;
	}
	if (!sd_sectors) {
		ret = -ENODEV;
		goto err_pwr_off;
	}

	/* Switch to ~24 MHz default speed (skip optional CMD6 HS for safety). */
	sdio_sdfreq_val(1u);

	/* CMD7: SELECT_CARD */
	ret = sdio_cmd(SDIO_CMD7_TR, rca, SDIO_INT_COMMON, NULL, 0, resp);
	if (ret)
		goto err_pwr_off;

	/* Try 4-bit bus width (CMD55 + ACMD6); keep 1-bit if card declines. */
	ret = sdio_cmd(SDIO_CMD55_TR, rca, SDIO_INT_COMMON, NULL, 0, NULL);
	if (!ret)
		ret = sdio_cmd(SDIO_ACMD6_TR, 2u, SDIO_INT_COMMON, NULL, 0, resp);
	if (!ret)
		writel_relaxed((readl_relaxed(sdio_base + SDIO_CTRL1) & ~0x22u) | 2u,
			       sdio_base + SDIO_CTRL1);

	/* CMD16: SET_BLOCKLEN = 512 */
	ret = sdio_cmd(SDIO_CMD16_TR, SD_SECTOR_SIZE, SDIO_INT_COMMON, NULL, 0, resp);
	if (ret)
		goto err_pwr_off;

	sd_state = 1;
	sd_last_err = 0;
	pr_info("sc6531e-sd: %s ready, rca=0x%04x sectors=%u (%u MiB) [RO]\n",
		sd_type == 2 ? "SDHC/SDXC" : "SDSC",
		sd_rca, sd_sectors, sd_sectors >> 11);
	return 0;

err_pwr_off:
	sdio_sdclk_off();
	writel_relaxed(readl_relaxed(sdio_base + SDIO_CTRL2) & ~1u,
		       sdio_base + SDIO_CTRL2);
	sc6531e_adi_update_bits(ADI_LDO_SD_REG2, 0u, 1u);
	sd_sectors = 0;
	sd_type = 0;
	sd_rca = 0;
	sd_last_err = ret;
	return ret;
}

static int sc_sd_ensure_ready_locked(void)
{
	if (sd_state == 1)
		return 0;
	return sc_sd_hw_init_locked();
}

static int sc_sd_read_sector_locked(u32 lba)
{
	int ret;

	if (sd_bounce_valid && sd_bounce_lba == lba)
		return 0;
	if (!sd_sectors || lba >= sd_sectors)
		return -EINVAL;
	if (sd_shl && lba > (0xffffffffu >> sd_shl))
		return -EINVAL;
	ret = sdio_cmd(SDIO_CMD17_TR, lba << sd_shl, SDIO_INT_DATA_RD,
		       sd_bounce, SD_SECTOR_SIZE, NULL);
	if (ret) {
		sd_bounce_valid = 0;
		return ret;
	}
	sd_bounce_lba = lba;
	sd_bounce_valid = 1;
	return 0;
}

static int sc_sd_open(struct inode *inode, struct file *filp)
{
	int ret;

	(void)inode;
	if ((filp->f_mode & FMODE_WRITE) ||
	    (filp->f_flags & (O_WRONLY | O_RDWR | O_TRUNC | O_CREAT)))
		return -EROFS;

	mutex_lock(&sd_lock);
	ret = sc_sd_ensure_ready_locked();
	mutex_unlock(&sd_lock);
	return ret;
}

static loff_t sc_sd_llseek(struct file *filp, loff_t off, int whence)
{
	loff_t max_sz = (loff_t)sd_sectors * SD_SECTOR_SIZE;

	if (!max_sz)
		return -ENODEV;
	return fixed_size_llseek(filp, off, whence, max_sz);
}

static ssize_t sc_sd_read(struct file *filp, char __user *buf, size_t len, loff_t *ppos)
{
	size_t done = 0;
	int ret = 0;

	if (!len)
		return 0;

	mutex_lock(&sd_lock);
	ret = sc_sd_ensure_ready_locked();
	if (ret) {
		mutex_unlock(&sd_lock);
		return ret;
	}
	while (done < len) {
		loff_t pos = *ppos;
		u32 lba, off, chunk;

		if (sd_sectors && pos >= (loff_t)sd_sectors * SD_SECTOR_SIZE)
			break;
		lba = (u32)((u64)pos >> 9);
		off = (u32)(pos & 511u);
		chunk = min_t(size_t, len - done, SD_SECTOR_SIZE - off);

		ret = sc_sd_read_sector_locked(lba);
		if (ret)
			break;
		if (copy_to_user(buf + done, sd_bounce + off, chunk)) {
			ret = -EFAULT;
			break;
		}
		*ppos += chunk;
		done += chunk;
	}
	mutex_unlock(&sd_lock);
	return done ? (ssize_t)done : ret;
}

static long sc_sd_ioctl(struct file *filp, unsigned int cmd, unsigned long arg)
{
	struct sc6531e_sd_info info;
	int ret;

	(void)filp;
	if (cmd != SD_IOC_GET_INFO)
		return -ENOTTY;

	mutex_lock(&sd_lock);
	ret = sc_sd_ensure_ready_locked();
	info.sectors = sd_sectors;
	info.type = sd_type;
	info.rca = sd_rca;
	info.state = sd_state;
	mutex_unlock(&sd_lock);

	if (ret)
		return ret;
	if (copy_to_user((void __user *)arg, &info, sizeof(info)))
		return -EFAULT;
	return 0;
}

static const struct file_operations sc_sd_fops = {
	.owner		= THIS_MODULE,
	.open		= sc_sd_open,
	.read		= sc_sd_read,
	.write		= NULL,		/* strictly read-only */
	.llseek		= sc_sd_llseek,
	.unlocked_ioctl	= sc_sd_ioctl,
};

static int sc_sd_proc_show(struct seq_file *m, void *v)
{
	static const char *const states[3] = { "uninit", "ready", "error" };
	static const char *const types[3] = { "none", "SDSC", "SDHC/SDXC" };

	(void)v;
	seq_printf(m, "state=%s type=%s rca=0x%04x sectors=%u mib=%u\n",
		   states[sd_state < 3 ? sd_state : 2],
		   types[sd_type < 3 ? sd_type : 0],
		   sd_rca, sd_sectors, sd_sectors >> 11);
	seq_printf(m, "last_cmd=CMD%u last_err=%d int_st=0x%08x\n",
		   sd_last_cmd, sd_last_err, sd_last_int_st);
	return 0;
}

static int __init sc6531e_sd_init(void)
{
	dev_t dev = MKDEV(SD_MAJOR, SD_MINOR);
	int ret;

	ret = register_chrdev_region(dev, 1, "sd0");
	if (ret)
		return ret;
	cdev_init(&sd_cdev, &sc_sd_fops);
	sd_cdev.owner = THIS_MODULE;
	ret = cdev_add(&sd_cdev, dev, 1);
	if (ret) {
		unregister_chrdev_region(dev, 1);
		return ret;
	}
	proc_create_single("sd", 0444, NULL, sc_sd_proc_show);
	pr_info("sc6531e-sd: /dev/sd0 (%d:%d) registered (lazy init, RO)\n",
		SD_MAJOR, SD_MINOR);
	return 0;
}
device_initcall(sc6531e_sd_init);
