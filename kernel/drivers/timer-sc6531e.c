// SPDX-License-Identifier: GPL-2.0
/*
 * Spreadtrum SC6531E timer driver:
 *   - TIM2 (base + 0x0040, 26 MHz countdown, INTC0 bit 6): clockevent
 *   - SYST (base + 0x3000, 1 kHz up-counter): clocksource & sched_clock
 */
#include <linux/clockchips.h>
#include <linux/clocksource.h>
#include <linux/delay.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_irq.h>
#include <linux/sched_clock.h>

#define TIM2_BASE		0x0040
#define TIM_LOAD		0x00
#define TIM_VALUE		0x04
#define TIM_CTRL		0x08
#define TIM_INT			0x0c

#define TIM_CTRL_ENABLE		BIT(7)
#define TIM_CTRL_PERIODIC	BIT(6)
#define TIM_INT_EN		BIT(0)
#define TIM_INT_CLR		BIT(3)

#define SYST_VALUE		0x300c

#define APB_CTRL_BASE		0x8b001000u
#define APB_RST_SET		0x0068u
#define APB_RST_CLR		0x1068u
#define APB_EB_SET		0x00a8u
#define APB_TIM02_EB		0x00410000u	/* TIM0..2 clock enable (SC6531E) */
#define APB_TIM02_RST		0x00002000u	/* TIM0..2 soft reset */

#define SC6531E_TIM2_HZ		26000000u
#define SC6531E_SYST_HZ		1000u

static void __iomem *tim_base;

/* Double-read equality debounce required by SC6531E SYST hardware. */
static u64 notrace sc6531e_read_syst(void)
{
	u32 a, b = readl_relaxed(tim_base + SYST_VALUE);

	do {
		a = b;
		b = readl_relaxed(tim_base + SYST_VALUE);
	} while (a != b);
	return a;
}

static u64 sc6531e_cs_read(struct clocksource *cs)
{
	return sc6531e_read_syst();
}

static int sc6531e_tim2_shutdown(struct clock_event_device *ce)
{
	writel_relaxed(0, tim_base + TIM2_BASE + TIM_CTRL);
	writel_relaxed(TIM_INT_CLR, tim_base + TIM2_BASE + TIM_INT);
	return 0;
}

static int sc6531e_tim2_set_periodic(struct clock_event_device *ce)
{
	u32 load = SC6531E_TIM2_HZ / HZ;

	writel_relaxed(0, tim_base + TIM2_BASE + TIM_CTRL);
	writel_relaxed(TIM_INT_CLR, tim_base + TIM2_BASE + TIM_INT);
	writel_relaxed(load, tim_base + TIM2_BASE + TIM_LOAD);
	writel_relaxed(TIM_INT_EN, tim_base + TIM2_BASE + TIM_INT);
	writel_relaxed(TIM_CTRL_ENABLE | TIM_CTRL_PERIODIC,
		       tim_base + TIM2_BASE + TIM_CTRL);
	return 0;
}

static int sc6531e_tim2_set_next(unsigned long delta,
				 struct clock_event_device *ce)
{
	writel_relaxed(0, tim_base + TIM2_BASE + TIM_CTRL);
	writel_relaxed(TIM_INT_CLR, tim_base + TIM2_BASE + TIM_INT);
	writel_relaxed(delta ? delta : 1, tim_base + TIM2_BASE + TIM_LOAD);
	writel_relaxed(TIM_INT_EN, tim_base + TIM2_BASE + TIM_INT);
	writel_relaxed(TIM_CTRL_ENABLE, tim_base + TIM2_BASE + TIM_CTRL);
	return 0;
}

static struct clock_event_device sc6531e_ce = {
	.name			= "sc6531e-tim2",
	.features		= CLOCK_EVT_FEAT_ONESHOT | CLOCK_EVT_FEAT_PERIODIC,
	.rating			= 300,
	.set_state_shutdown	= sc6531e_tim2_shutdown,
	.set_state_periodic	= sc6531e_tim2_set_periodic,
	.set_state_oneshot	= sc6531e_tim2_shutdown,
	.set_next_event		= sc6531e_tim2_set_next,
};

static irqreturn_t sc6531e_tim2_irq(int irq, void *dev_id)
{
	writel_relaxed(TIM_INT_EN | TIM_INT_CLR,
		       tim_base + TIM2_BASE + TIM_INT);
	if (clockevent_state_oneshot(&sc6531e_ce))
		writel_relaxed(0, tim_base + TIM2_BASE + TIM_CTRL);
	if (sc6531e_ce.event_handler)
		sc6531e_ce.event_handler(&sc6531e_ce);
	return IRQ_HANDLED;
}

static int __init sc6531e_timer_init(struct device_node *np)
{
	int irq = irq_of_parse_and_map(np, 0);
	void __iomem *apb;

	tim_base = of_iomap(np, 0);
	if (!tim_base || !irq) {
		if (tim_base) {
			iounmap(tim_base);
			tim_base = NULL;
		}
		return -EINVAL;
	}

	/* Enable TIM0..2 APB clock and pulse soft reset (matches SC6531E HW init). */
	apb = ioremap(APB_CTRL_BASE, 0x1100);
	if (apb) {
		writel_relaxed(APB_TIM02_EB, apb + APB_EB_SET);
		writel_relaxed(APB_TIM02_RST, apb + APB_RST_SET);
		udelay(50);
		writel_relaxed(APB_TIM02_RST, apb + APB_RST_CLR);
		udelay(50);
		iounmap(apb);
	}

	sc6531e_tim2_shutdown(&sc6531e_ce);
	sched_clock_register(sc6531e_read_syst, 32, SC6531E_SYST_HZ);
	clocksource_mmio_init(tim_base + SYST_VALUE, "sc6531e-syst",
			      SC6531E_SYST_HZ, 200, 32, sc6531e_cs_read);

	if (request_irq(irq, sc6531e_tim2_irq, IRQF_TIMER, "sc6531e-tim2", NULL)) {
		iounmap(tim_base);
		tim_base = NULL;
		return -EBUSY;
	}

	sc6531e_ce.cpumask = cpumask_of(0);
	clockevents_config_and_register(&sc6531e_ce, SC6531E_TIM2_HZ,
					16, 0x7fffffff);

	pr_info("sc6531e-timer: TIM2@26MHz + SYST@1kHz ready (irq %d)\n", irq);
	return 0;
}
TIMER_OF_DECLARE(sc6531e_timer, "sprd,sc6531e-timer", sc6531e_timer_init);
