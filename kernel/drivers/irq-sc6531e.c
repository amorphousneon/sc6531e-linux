// SPDX-License-Identifier: GPL-2.0
/*
 * Spreadtrum SC6531E dual-bank interrupt controller (INTC0 + INTC1).
 *   INTC0: 0x80000000 -> Linux hwirq  0..31
 *   INTC1: 0x80001000 -> Linux hwirq 32..63 (USB UDC = bit 5 -> hwirq 37)
 *
 * Register layout per bank:
 *   +0x00 IRQ_MSK_STS (RO)
 *   +0x04 IRQ_RAW_STS (RO)
 *   +0x08 IRQ_EN      (W1S)
 *   +0x0C IRQ_DIS     (W1C)
 */
#include <linux/irq.h>
#include <linux/irqchip.h>
#include <linux/irqdomain.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/io.h>
#include <asm/exception.h>

#define INTC_IRQ_MSK_STS	0x00
#define INTC_IRQ_EN		0x08
#define INTC_IRQ_DIS		0x0c

#define SC6531E_NR_BANKS	2
#define SC6531E_NR_IRQS		(SC6531E_NR_BANKS * 32)

static void __iomem *intc_base[SC6531E_NR_BANKS];
static struct irq_domain *sc6531e_domain;

static void sc6531e_irq_mask(struct irq_data *d)
{
	unsigned int bank = d->hwirq >> 5;
	unsigned int bit = d->hwirq & 31;

	writel_relaxed(BIT(bit), intc_base[bank] + INTC_IRQ_DIS);
}

static void sc6531e_irq_unmask(struct irq_data *d)
{
	unsigned int bank = d->hwirq >> 5;
	unsigned int bit = d->hwirq & 31;

	writel_relaxed(BIT(bit), intc_base[bank] + INTC_IRQ_EN);
}

static struct irq_chip sc6531e_irq_chip = {
	.name		= "sc6531e-intc",
	.irq_mask	= sc6531e_irq_mask,
	.irq_unmask	= sc6531e_irq_unmask,
	.irq_ack	= sc6531e_irq_mask,
};

static void __exception_irq_entry sc6531e_handle_irq(struct pt_regs *regs)
{
	unsigned int bank;

	for (bank = 0; bank < SC6531E_NR_BANKS; bank++) {
		u32 status = readl_relaxed(intc_base[bank] + INTC_IRQ_MSK_STS);

		while (status) {
			u32 bit = __ffs(status);

			status &= ~BIT(bit);
			generic_handle_domain_irq(sc6531e_domain, (bank << 5) + bit);
		}
	}
}

static int sc6531e_irq_map(struct irq_domain *d, unsigned int irq,
			   irq_hw_number_t hw)
{
	irq_set_chip_and_handler(irq, &sc6531e_irq_chip, handle_level_irq);
	irq_set_probe(irq);
	return 0;
}

static const struct irq_domain_ops sc6531e_irq_ops = {
	.map	= sc6531e_irq_map,
	.xlate	= irq_domain_xlate_onecell,
};

static int __init sc6531e_intc_init(struct device_node *np,
				    struct device_node *parent)
{
	unsigned int bank;

	for (bank = 0; bank < SC6531E_NR_BANKS; bank++) {
		intc_base[bank] = of_iomap(np, bank);
		if (!intc_base[bank])
			return -ENOMEM;
		/* Mask everything until drivers request their IRQ. */
		writel_relaxed(0xffffffffu, intc_base[bank] + INTC_IRQ_DIS);
	}

	sc6531e_domain = irq_domain_add_linear(np, SC6531E_NR_IRQS,
					       &sc6531e_irq_ops, NULL);
	if (!sc6531e_domain)
		return -ENOMEM;

	set_handle_irq(sc6531e_handle_irq);
	pr_info("sc6531e-intc: %u IRQs ready\n", SC6531E_NR_IRQS);
	return 0;
}
IRQCHIP_DECLARE(sc6531e_intc, "sprd,sc6531e-intc", sc6531e_intc_init);
