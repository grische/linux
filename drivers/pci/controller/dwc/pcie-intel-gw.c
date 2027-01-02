// SPDX-License-Identifier: GPL-2.0
/*
 * PCIe host controller driver for Intel Gateway SoCs
 *
 * Copyright (c) 2019 Intel Corporation.
 */

#include <linux/bitfield.h>
#include <linux/clk.h>
#include <linux/gpio/consumer.h>
#include <linux/iopoll.h>
#include <linux/mfd/syscon.h>
#include <linux/mod_devicetable.h>
#include <linux/pci_regs.h>
#include <linux/phy/phy.h>
#include <linux/platform_device.h>
#include <linux/property.h>
#include <linux/regmap.h>
#include <linux/reset.h>

#include "../../pci.h"
#include "pcie-designware.h"

#define PORT_AFR_N_FTS_GEN12_DFT		(SZ_128 - 1)
#define PORT_AFR_N_FTS_GEN3			180
#define PORT_AFR_N_FTS_GEN4			196

/* PCIe Application logic Registers */
#define PCIE_APP_CCR				0x10
#define PCIE_APP_CCR_LTSSM_ENABLE		BIT(0)

/* RC Core Debug Register */
#define PCIE_APP_RC_DR				0x14
#define PCIE_APP_RC_DR_DLL_UP			BIT(0)

/* PHY Link Status Register */
#define PCIE_APP_PHY_SR				0x18
#define PCIE_APP_PHY_SR_PHY_LINK_UP		BIT(0)

#define PCIE_APP_MSG_CR				0x30
#define PCIE_APP_MSG_XMT_PM_TURNOFF		BIT(0)

#define PCIE_APP_PMC				0x44
#define PCIE_APP_PMC_IN_L2			BIT(20)

/* AHB Control Register, fixed bus enumeration exception */
#define PCIE_APP_AHB_CTRL			0x78
#define PCIE_APP_AHB_CTRL_BUS_ERROR_SUPPRESS	BIT(0)

#define PCIE_APP_IRNEN				0xF4
#define PCIE_APP_IRNCR				0xF8
#define PCIE_APP_IRN_AER_REPORT			BIT(0)
#define PCIE_APP_IRN_PME			BIT(2)
#define PCIE_APP_IRN_RX_VDM_MSG			BIT(4)
#define PCIE_APP_IRN_PM_TO_ACK			BIT(9)
#define PCIE_APP_IRN_LINK_AUTO_BW_STAT		BIT(11)
#define PCIE_APP_IRN_BW_MGT			BIT(12)
#define PCIE_APP_IRN_INTA			BIT(13)
#define PCIE_APP_IRN_INTB			BIT(14)
#define PCIE_APP_IRN_INTC			BIT(15)
#define PCIE_APP_IRN_INTD			BIT(16)
#define PCIE_APP_IRN_MSG_LTR			BIT(18)
#define PCIE_APP_IRN_SYS_ERR_RC			BIT(29)
#define PCIE_APP_INTX_OFST			12

#define PCIE_APP_IRNICR				0xFC

#define PCIE_APP_IRN_INTX \
	(PCIE_APP_IRN_INTA | PCIE_APP_IRN_INTB | \
	PCIE_APP_IRN_INTC | PCIE_APP_IRN_INTD)

#define PCIE_APP_IRN_INT \
	(PCIE_APP_IRN_AER_REPORT | PCIE_APP_IRN_PME | \
	PCIE_APP_IRN_RX_VDM_MSG | PCIE_APP_IRN_SYS_ERR_RC | \
	PCIE_APP_IRN_PM_TO_ACK | PCIE_APP_IRN_MSG_LTR | \
	PCIE_APP_IRN_BW_MGT | PCIE_APP_IRN_LINK_AUTO_BW_STAT | \
	PCIE_APP_IRN_INTX)

#define RESET_INTERVAL_MS		100

#define PCI_VENDOR_ID_INFINEON		0x15D1
#define PCI_DEVICE_ID_INFINEON_PCIE	0x0011
#define PCI_VENDOR_ID_LANTIQ		0x1BEF
#define PCI_DEVICE_ID_LANTIQ_PCIE	0x0011

struct intel_pcie_soc {
	const struct dw_pcie_ops		dw_pcie_ops;
	const struct dw_pcie_host_ops		dw_pcie_host_ops;
	const struct regmap_access_table	*app_regmap_rd_table;
	u32					irn_mask;
	bool					phy_resets_core;
	bool					native_ecam;
	bool					needs_endian_syscon;
};

struct intel_pcie {
	struct dw_pcie		pci;
	struct regmap_config	app_regmap_config;
	struct regmap		*app_regmap;
	struct gpio_desc	*reset_gpio;
	u32			rst_intrvl;
	u32			irn_mask;
	struct clk_bulk_data	clks[3];
	struct reset_control	*core_rst;
	struct phy		*phy;
	struct regmap		*syscon;
	unsigned int		endian_off;
	u32			inbound_shift;
	u32			outbound_shift;
	u32			inbound_swap;
	u32			outbound_swap;
};

static const struct regmap_range intel_pcie_app_regmap_rd_ranges[] = {
	regmap_reg_range(PCIE_APP_CCR, PCIE_APP_PHY_SR),
	regmap_reg_range(PCIE_APP_MSG_CR, PCIE_APP_MSG_CR),
	regmap_reg_range(PCIE_APP_PMC, PCIE_APP_PMC),
	regmap_reg_range(PCIE_APP_IRNEN, PCIE_APP_IRNICR),
};

static const struct regmap_access_table intel_pcie_app_regmap_rd_table = {
	.yes_ranges = intel_pcie_app_regmap_rd_ranges,
	.n_yes_ranges = ARRAY_SIZE(intel_pcie_app_regmap_rd_ranges),
};

static const struct regmap_range lantiq_pcie_app_regmap_rd_ranges[] = {
	regmap_reg_range(PCIE_APP_CCR, PCIE_APP_PHY_SR),
	regmap_reg_range(PCIE_APP_MSG_CR, PCIE_APP_MSG_CR),
	regmap_reg_range(PCIE_APP_AHB_CTRL, PCIE_APP_AHB_CTRL),
	regmap_reg_range(PCIE_APP_IRNEN, PCIE_APP_IRNICR),
};

static const struct regmap_access_table lantiq_pcie_app_regmap_rd_table = {
	.yes_ranges = lantiq_pcie_app_regmap_rd_ranges,
	.n_yes_ranges = ARRAY_SIZE(lantiq_pcie_app_regmap_rd_ranges),
};

static int lantiq_pcie_own_config_read32(struct pci_bus *bus,
					 unsigned int devfn, int where,
					 int size, u32 *val)
{
	struct dw_pcie_rp *pp = bus->sysdata;
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);

	if (PCI_SLOT(devfn) > 0)
		return PCIBIOS_DEVICE_NOT_FOUND;

	*val = dw_pcie_read_dbi(pci, where, size);

	return PCIBIOS_SUCCESSFUL;
}

static int lantiq_pcie_own_config_write32(struct pci_bus *bus,
					  unsigned int devfn, int where,
					  int size, u32 val)
{
	struct dw_pcie_rp *pp = bus->sysdata;
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);

	if (PCI_SLOT(devfn) > 0)
		return PCIBIOS_DEVICE_NOT_FOUND;

	dw_pcie_write_dbi(pci, where, size, val);

	return PCIBIOS_SUCCESSFUL;
}

static struct pci_ops lantiq_pcie_own_pci_ops = {
	.read = lantiq_pcie_own_config_read32,
	.write = lantiq_pcie_own_config_write32,
};

static void __iomem *lantiq_pcie_child_config_map_bus(struct pci_bus *bus,
						      unsigned int devfn,
						      int where)
{
	struct dw_pcie_rp *pp = bus->sysdata;
	u32 addr;

	/*
	 * According to the vendor kernel this implementation matches the
	 * description from "PCI Express Base Specification v1.1" in
	 * "Table 7-1" on page 341.
	 * We are: type 1, only support 8 buses
	 */
	addr = (bus->number & 0x7) << 20;

	addr |= PCI_SLOT(devfn) << 15;
	addr |= PCI_FUNC(devfn) << 12;
	addr |= where & 0xfff;

	return pp->va_cfg0_base + addr;
}

static struct pci_ops lantiq_pcie_child_pci_ops = {
	.map_bus = lantiq_pcie_child_config_map_bus,
	.read = pci_generic_config_read32,
	.write = pci_generic_config_write32,
};

/*
 * The xRX500 answers DBI and configuration reads with a numerically correct
 * value in the wrong byte order, so every access through this window has to
 * be swapped in software. The quirk is per-SoC, not per-board.
 */
static u32 intel_pcie_xrx500_read_dbi(struct dw_pcie *pci, void __iomem *base,
				      u32 reg, size_t size)
{
	u32 val = readl(base + (reg & ~0x3));

	if (size == 4)
		return val;

	val >>= (reg & 0x3) * BITS_PER_BYTE;

	return val & (BIT(size * BITS_PER_BYTE) - 1);
}

static void intel_pcie_xrx500_write_dbi(struct dw_pcie *pci, void __iomem *base,
					u32 reg, size_t size, u32 val)
{
	void __iomem *addr = base + (reg & ~0x3);
	u32 mask, shift;

	if (size == 4) {
		writel(val, addr);
		return;
	}

	shift = (reg & 0x3) * BITS_PER_BYTE;
	mask = (BIT(size * BITS_PER_BYTE) - 1) << shift;

	writel((readl(addr) & ~mask) | ((val << shift) & mask), addr);
}

/*
 * The root bus does not go through .read_dbi/.write_dbi -- dw_pcie_ops
 * installs pci_generic_config_read()/write(), which reach dbi_base with a
 * bare readb()/readw() and land in the same trap. The 32-bit variants read
 * and write whole dwords and do the lane extraction themselves, which is
 * exactly what this controller needs.
 */
static int intel_pcie_xrx500_rd_own_conf(struct pci_bus *bus, unsigned int devfn,
					 int where, int size, u32 *val)
{
	/* RC BAR0 and BAR1 are not usable on this controller. */
	if ((where & ~0x3) == PCI_BASE_ADDRESS_0 ||
	    (where & ~0x3) == PCI_BASE_ADDRESS_1) {
		*val = 0;
		return PCIBIOS_SUCCESSFUL;
	}

	return pci_generic_config_read32(bus, devfn, where, size, val);
}

static struct pci_ops intel_pcie_xrx500_own_ops = {
	.map_bus	= dw_pcie_own_conf_map_bus,
	.read		= intel_pcie_xrx500_rd_own_conf,
	.write		= pci_generic_config_write32,
};

static void __iomem *intel_pcie_xrx500_child_map_bus(struct pci_bus *bus,
						     unsigned int devfn,
						     int where)
{
	struct dw_pcie_rp *pp = bus->sysdata;

	/* A point-to-point link has exactly one device on it. */
	if (pci_is_root_bus(bus->parent) && PCI_SLOT(devfn) > 0)
		return NULL;

	if (!dw_pcie_link_up(to_dw_pcie_from_pp(pp)))
		return NULL;

	return pp->va_cfg0_base + (((bus->number & 0x7) << 20) |
				   (PCI_SLOT(devfn) << 15) |
				   (PCI_FUNC(devfn) << 12) |
				   (where & 0xffc));
}

/*
 * This controller decodes the "config" window itself; there is no address
 * translation unit in the path, which is why the vendor devicetree says
 * "intel,iatu = <0>". Providing .child_ops at all is what tells
 * dw_pcie_setup_rc() so: it programs the iATU only when child_ops is still
 * the DesignWare default. The eight bus numbers the window decodes are also
 * why the devicetree bus-range must stop at 7 -- bus 8 would alias onto DBI.
 */
static struct pci_ops intel_pcie_xrx500_child_ops = {
	.map_bus	= intel_pcie_xrx500_child_map_bus,
	.read		= pci_generic_config_read32,
	.write		= pci_generic_config_write32,
};

/*
 * Byte-swap control for the xRX500 root complexes lives in the chiptop syscon
 * rather than in the controller itself: one bit per direction per RC in a word
 * that "intel,syscon" gives the offset of, at the bit positions
 * "intel,inbound-shift" and "intel,outbound-shift" name.
 */
static void intel_pcie_endian_setup(struct intel_pcie *pcie)
{
	struct device *dev = pcie->pci.dev;
	u32 mask, val = 0;

	if (!pcie->syscon)
		return;

	mask = BIT(pcie->inbound_shift) | BIT(pcie->outbound_shift);

	/*
	 * The chiptop swappers exist for a big-endian CPU; the vendor BSP
	 * compiles the "set" side out on little-endian and clears both bits
	 * unconditionally there. Keep that, but as a plain condition so both
	 * arms stay compile-checked.
	 */
	if (IS_ENABLED(CONFIG_CPU_BIG_ENDIAN)) {
		if (pcie->inbound_swap)
			val |= BIT(pcie->inbound_shift);
		if (pcie->outbound_swap)
			val |= BIT(pcie->outbound_shift);
	}

	regmap_update_bits(pcie->syscon, pcie->endian_off, mask, val);

	if (!regmap_read(pcie->syscon, pcie->endian_off, &val))
		dev_info(dev, "chiptop endian %#04x: %#010x (in bit %u swap %u, out bit %u swap %u)\n",
			 pcie->endian_off, val, pcie->inbound_shift,
			 pcie->inbound_swap, pcie->outbound_shift,
			 pcie->outbound_swap);
}

static void intel_pcie_ltssm_enable(struct intel_pcie *pcie)
{
	regmap_update_bits(pcie->app_regmap, PCIE_APP_CCR,
			   PCIE_APP_CCR_LTSSM_ENABLE,
			   PCIE_APP_CCR_LTSSM_ENABLE);
}

static void intel_pcie_ltssm_disable(struct intel_pcie *pcie)
{
	regmap_update_bits(pcie->app_regmap, PCIE_APP_CCR,
			   PCIE_APP_CCR_LTSSM_ENABLE, 0);
}

static void intel_pcie_link_setup(struct intel_pcie *pcie)
{
	u32 val;
	u8 offset = dw_pcie_find_capability(&pcie->pci, PCI_CAP_ID_EXP);

	val = dw_pcie_readl_dbi(&pcie->pci, offset + PCI_EXP_LNKCTL);

	val &= ~(PCI_EXP_LNKCTL_LD | PCI_EXP_LNKCTL_ASPMC);
	dw_pcie_writel_dbi(&pcie->pci, offset + PCI_EXP_LNKCTL, val);
}

static void intel_pcie_init_n_fts(struct dw_pcie *pci)
{
	switch (pci->max_link_speed) {
	case 3:
		pci->n_fts[1] = PORT_AFR_N_FTS_GEN3;
		break;
	case 4:
		pci->n_fts[1] = PORT_AFR_N_FTS_GEN4;
		break;
	default:
		pci->n_fts[1] = PORT_AFR_N_FTS_GEN12_DFT;
		break;
	}
	pci->n_fts[0] = PORT_AFR_N_FTS_GEN12_DFT;
}

static int intel_pcie_ep_rst_init(struct intel_pcie *pcie)
{
	struct device *dev = pcie->pci.dev;
	int ret;

	pcie->reset_gpio = devm_gpiod_get(dev, "reset", GPIOD_OUT_LOW);
	if (IS_ERR(pcie->reset_gpio)) {
		ret = PTR_ERR(pcie->reset_gpio);
		if (ret != -EPROBE_DEFER)
			dev_err(dev, "Failed to request PCIe GPIO: %d\n", ret);
		return ret;
	}

	/* Make initial reset last for 100us */
	usleep_range(100, 200);

	return 0;
}

static void intel_pcie_core_rst_assert(struct intel_pcie *pcie)
{
	reset_control_assert(pcie->core_rst);
}

static void intel_pcie_core_rst_deassert(struct intel_pcie *pcie)
{
	/*
	 * One micro-second delay to make sure the reset pulse
	 * wide enough so that core reset is clean.
	 */
	udelay(1);
	reset_control_deassert(pcie->core_rst);

	/*
	 * Some SoC core reset also reset PHY, more delay needed
	 * to make sure the reset process is done.
	 */
	usleep_range(1000, 2000);
}

static void intel_pcie_device_rst_assert(struct intel_pcie *pcie)
{
	gpiod_set_value_cansleep(pcie->reset_gpio, 1);
}

static void intel_pcie_device_rst_deassert(struct intel_pcie *pcie)
{
	msleep(pcie->rst_intrvl);
	gpiod_set_value_cansleep(pcie->reset_gpio, 0);
}

static void intel_pcie_core_irq_disable(struct intel_pcie *pcie)
{
	regmap_write(pcie->app_regmap, PCIE_APP_IRNEN, 0);
	regmap_write(pcie->app_regmap, PCIE_APP_IRNCR, pcie->irn_mask);
}

static int intel_pcie_get_resources(struct platform_device *pdev,
				    const struct intel_pcie_soc *data)
{
	struct intel_pcie *pcie = platform_get_drvdata(pdev);
	struct dw_pcie *pci = &pcie->pci;
	struct device *dev = pci->dev;
	void __iomem *app_base;
	int ret;

	pcie->clks[0].id = NULL;
	pcie->clks[1].id = "pcie_bus";
	pcie->clks[2].id = "ahb";
	ret = devm_clk_bulk_get_optional(dev, ARRAY_SIZE(pcie->clks),
					 pcie->clks);
	if (ret) {
		dev_err_probe(dev, ret, "Failed to fetch the clocks: %d\n",
			      ret);
		return ret;
	}

	if (!pcie->clks[0].clk)
		return dev_err_probe(dev, -EINVAL, "Missing the pcie clock\n");

	if (!data->phy_resets_core) {
		pcie->core_rst = devm_reset_control_get(dev, NULL);
		if (IS_ERR(pcie->core_rst)) {
			ret = PTR_ERR(pcie->core_rst);
			if (ret != -EPROBE_DEFER)
				dev_err(dev, "Failed to get resets: %d\n",
					ret);
			return ret;
		}
	}

	ret = device_property_read_u32(dev, "reset-assert-ms",
				       &pcie->rst_intrvl);
	if (ret)
		pcie->rst_intrvl = RESET_INTERVAL_MS;

	app_base = devm_platform_ioremap_resource_byname(pdev, "app");
	if (IS_ERR(app_base))
		return PTR_ERR(app_base);

	pcie->app_regmap_config.name = "app",
	pcie->app_regmap_config.reg_bits = 8,
	pcie->app_regmap_config.val_bits = 32,
	pcie->app_regmap_config.reg_stride = 4,
	pcie->app_regmap_config.fast_io = true,
	pcie->app_regmap_config.max_register = PCIE_APP_IRNICR,
	pcie->app_regmap_config.rd_table = data->app_regmap_rd_table;
	pcie->app_regmap = devm_regmap_init_mmio(dev, app_base,
						 &pcie->app_regmap_config);
	if (IS_ERR(pcie->app_regmap))
		return PTR_ERR(pcie->app_regmap);

	pcie->phy = devm_phy_get(dev, "pcie");
	if (IS_ERR(pcie->phy)) {
		ret = PTR_ERR(pcie->phy);
		if (ret != -EPROBE_DEFER)
			dev_err(dev, "Couldn't get pcie-phy: %d\n", ret);
		return ret;
	}

	pcie->syscon = syscon_regmap_lookup_by_phandle_optional_args(dev->of_node,
								     "intel,syscon",
								     1,
								     &pcie->endian_off);
	if (IS_ERR(pcie->syscon))
		return dev_err_probe(dev, PTR_ERR(pcie->syscon),
				     "Failed to look up \"intel,syscon\"\n");

	if (data->needs_endian_syscon && !pcie->syscon)
		return dev_err_probe(dev, -EINVAL,
				     "\"intel,syscon\" is required on this SoC\n");

	if (pcie->syscon) {
		/*
		 * Which bits of the chiptop register belong to this root
		 * complex is not derivable from anything else the node
		 * carries, and getting it wrong means silently swapping some
		 * other RC's traffic, so refuse to guess. The vendor BSP
		 * defaults both to zero and writes bit 0 twice when the
		 * properties are missing.
		 */
		ret = device_property_read_u32(dev, "intel,inbound-shift",
					       &pcie->inbound_shift);
		if (!ret)
			ret = device_property_read_u32(dev, "intel,outbound-shift",
						       &pcie->outbound_shift);
		if (ret)
			return dev_err_probe(dev, ret,
					     "\"intel,syscon\" needs intel,inbound-shift and intel,outbound-shift\n");

		if (pcie->inbound_shift > 31 || pcie->outbound_shift > 31)
			return dev_err_probe(dev, -ERANGE,
					     "Endian bit %u/%u is outside the chiptop register\n",
					     pcie->inbound_shift,
					     pcie->outbound_shift);

		device_property_read_u32(dev, "intel,inbound-swap",
					 &pcie->inbound_swap);
		device_property_read_u32(dev, "intel,outbound-swap",
					 &pcie->outbound_swap);
	}

	return 0;
}

static int intel_pcie_wait_l2(struct intel_pcie *pcie)
{
	u32 value;
	int ret;
	struct dw_pcie *pci = &pcie->pci;

	if (pci->max_link_speed < 3)
		return 0;

	/* Send PME_TURN_OFF message */
	regmap_update_bits(pcie->app_regmap, PCIE_APP_MSG_CR,
			   PCIE_APP_MSG_XMT_PM_TURNOFF,
			   PCIE_APP_MSG_XMT_PM_TURNOFF);

	/* Read PMC status and wait for falling into L2 link state */
	ret = regmap_read_poll_timeout(pcie->app_regmap, PCIE_APP_PMC,
				       value, value & PCIE_APP_PMC_IN_L2,
				       20, jiffies_to_usecs(5 * HZ));
	if (ret)
		dev_err(pcie->pci.dev, "PCIe link enter L2 timeout!\n");

	return ret;
}

static void intel_pcie_turn_off(struct intel_pcie *pcie)
{
	u32 value;

	if (dw_pcie_link_up(&pcie->pci))
		intel_pcie_wait_l2(pcie);

	/* Put endpoint device in reset state */
	intel_pcie_device_rst_assert(pcie);

	value = dw_pcie_readl_dbi(&pcie->pci, PCI_COMMAND);
	value &= PCI_COMMAND_MEMORY;
	dw_pcie_writel_dbi(&pcie->pci, PCI_COMMAND, value);
}

static int intel_pcie_host_setup(struct intel_pcie *pcie)
{
	int ret, i;
	struct dw_pcie *pci = &pcie->pci;

	/*
	 * Configure the chiptop byte swappers before anything else touches the
	 * controller: they sit in the path the DBI and configuration windows
	 * ride on, and the syscon block they live in is reachable while the
	 * core is still in reset and its clock still gated. The vendor BSP
	 * does this once in probe and never again, so its setting does not
	 * survive a suspend/resume cycle; doing it here covers ->init and
	 * intel_pcie_resume_noirq() alike.
	 */
	intel_pcie_endian_setup(pcie);

	ret = clk_bulk_prepare_enable(ARRAY_SIZE(pcie->clks), pcie->clks);
	if (ret) {
		dev_err(pcie->pci.dev, "Failed to enable the clocks: %d\n",
			ret);
		return ret;
	}

	intel_pcie_core_rst_assert(pcie);
	intel_pcie_device_rst_assert(pcie);
	intel_pcie_core_rst_deassert(pcie);

	pci->atu_base = pci->dbi_base + 0xC0000;

	ret = phy_init(pcie->phy);
	if (ret)
		goto phy_init_err;

	ret = phy_power_on(pcie->phy);
	if (ret)
		goto phy_power_on_err;

	intel_pcie_ltssm_disable(pcie);
	intel_pcie_link_setup(pcie);
	intel_pcie_init_n_fts(pci);

	ret = dw_pcie_setup_rc(&pci->pp);
	if (ret)
		goto err;

	dw_pcie_upconfig_setup(pci);

	/*
	 * On the VR9 a cold boot can leave the first training attempt
	 * stuck in Polling.Compliance. A PERST# cycle recovers it.
	 */
	for (i = 0; ; i++) {
		intel_pcie_device_rst_deassert(pcie);
		intel_pcie_ltssm_enable(pcie);

		ret = dw_pcie_wait_for_link(pci);
		if (!ret || i == 2)
			break;

		dev_info(pci->dev, "link training failed, cycling PERST#\n");
		intel_pcie_ltssm_disable(pcie);
		intel_pcie_device_rst_assert(pcie);
	}
	if (ret)
		goto err;

	/*
	 * Clear any pending status before unmasking, as the vendor driver
	 * does per pin.
	 */
	regmap_write(pcie->app_regmap, PCIE_APP_IRNCR, pcie->irn_mask);

	/* Enable integrated interrupts */
	regmap_update_bits(pcie->app_regmap, PCIE_APP_IRNEN, pcie->irn_mask,
			   pcie->irn_mask);
	/*
	 * A port whose MSIs are terminated by an external PIC (an
	 * "msi-parent" reference) must not use its own MSI capability:
	 * every PIC vector shares one message address, and once portdrv
	 * arms the root port's capability with it, the core consumes the
	 * endpoints' message writes instead of forwarding them to the AHB
	 * where the PIC snoops. Hide the capability so the port services
	 * stay on INTx. This is repeated here rather than done once at
	 * probe because a core reset restores the capability list.
	 */
	if (device_property_present(pci->dev, "msi-parent")) {
		dw_pcie_remove_capability(pci, PCI_CAP_ID_MSI);
		dw_pcie_remove_capability(pci, PCI_CAP_ID_MSIX);
	}


	return 0;

err:
	phy_power_off(pcie->phy);
phy_power_on_err:
	phy_exit(pcie->phy);
phy_init_err:
	clk_bulk_disable_unprepare(ARRAY_SIZE(pcie->clks), pcie->clks);
	intel_pcie_core_rst_assert(pcie);

	return ret;
}

static void __intel_pcie_remove(struct intel_pcie *pcie)
{
	intel_pcie_core_irq_disable(pcie);
	intel_pcie_turn_off(pcie);
	intel_pcie_core_rst_assert(pcie);
	phy_power_off(pcie->phy);
	phy_exit(pcie->phy);
	clk_bulk_disable_unprepare(ARRAY_SIZE(pcie->clks), pcie->clks);
}

static void intel_pcie_remove(struct platform_device *pdev)
{
	struct intel_pcie *pcie = platform_get_drvdata(pdev);
	struct dw_pcie_rp *pp = &pcie->pci.pp;

	dw_pcie_host_deinit(pp);
	__intel_pcie_remove(pcie);
}

static int intel_pcie_suspend_noirq(struct device *dev)
{
	struct intel_pcie *pcie = dev_get_drvdata(dev);
	int ret;

	intel_pcie_core_irq_disable(pcie);
	ret = intel_pcie_wait_l2(pcie);
	if (ret)
		return ret;

	phy_power_off(pcie->phy);
	phy_exit(pcie->phy);
	clk_bulk_disable_unprepare(ARRAY_SIZE(pcie->clks), pcie->clks);
	return ret;
}

static int intel_pcie_resume_noirq(struct device *dev)
{
	struct intel_pcie *pcie = dev_get_drvdata(dev);

	return intel_pcie_host_setup(pcie);
}

static int intel_pcie_rc_init(struct dw_pcie_rp *pp)
{
	struct dw_pcie *pci = to_dw_pcie_from_pp(pp);
	struct intel_pcie *pcie = dev_get_drvdata(pci->dev);

	return intel_pcie_host_setup(pcie);
}

static int lantiq_pcie_rc_init(struct dw_pcie_rp *pp)
{
	pp->bridge->ops = &lantiq_pcie_own_pci_ops;
	pp->bridge->child_ops = &lantiq_pcie_child_pci_ops;

	return intel_pcie_rc_init(pp);
}

static bool lantiq_pcie_link_up(struct dw_pcie *pci)
{
	struct intel_pcie *pcie = dev_get_drvdata(pci->dev);
	u32 val;
	int ret;

	ret = regmap_read_poll_timeout(pcie->app_regmap, PCIE_APP_PHY_SR,
				       val, val & PCIE_APP_PHY_SR_PHY_LINK_UP,
				       100, 300000);
	if (ret)
		return false;

	msleep(100);

	/* Check whether the data link is up */
	regmap_read(pcie->app_regmap, PCIE_APP_RC_DR, &val);
	if (!(val & PCIE_APP_RC_DR_DLL_UP))
		return false;

	val = dw_pcie_readl_dbi(pci, PCIE_PORT_DEBUG1);
	if (val & PCIE_PORT_DEBUG1_LINK_IN_TRAINING ||
	    !(val & PCIE_PORT_DEBUG1_LINK_UP))
		return false;

	return true;
}

static u32 lantiq_pcie_read_dbi(struct dw_pcie *pci, void __iomem *base,
				u32 reg, size_t size)
{
	u32 val = __raw_readl(base + ALIGN_DOWN(reg, 4));

	if (!IS_ALIGNED(reg, 4) || size != 4) {
		val >>= (BITS_PER_BYTE * (reg & 0x3));
		val &= (BIT_ULL(BITS_PER_BYTE * size) - 1);
	}

	return val;
}

static void lantiq_pcie_write_dbi(struct dw_pcie *pci, void __iomem *base,
				  u32 reg, size_t size, u32 val)
{
	u32 tmp;

	if (!IS_ALIGNED(reg, 4) || size != 4) {
		u32 shift = (BITS_PER_BYTE * (reg & 0x3));
		tmp = __raw_readl(base + ALIGN_DOWN(reg, 4));
		tmp &= ~((BIT_ULL(BITS_PER_BYTE * size) - 1) << shift);
		tmp |= val << shift;
	} else {
		tmp = val;
	}

	__raw_writel(tmp, base + ALIGN_DOWN(reg, 4));
}

static const struct intel_pcie_soc pcie_data = {
	.dw_pcie_ops		= {
	},
	.dw_pcie_host_ops	= {
		.init = intel_pcie_rc_init,
	},
	.app_regmap_rd_table	= &intel_pcie_app_regmap_rd_table,
	.irn_mask		= PCIE_APP_IRN_INT,
	.phy_resets_core	= false,
};

static const struct intel_pcie_soc lantiq_pcie_data = {
	.dw_pcie_ops		= {
		.link_up = lantiq_pcie_link_up,
		.read_dbi = lantiq_pcie_read_dbi,
		.write_dbi = lantiq_pcie_write_dbi,
	},
	.dw_pcie_host_ops	= {
		.init = lantiq_pcie_rc_init,
	},
	.app_regmap_rd_table	= &lantiq_pcie_app_regmap_rd_table,
	.irn_mask		= PCIE_APP_IRN_INT,
	.phy_resets_core	= true,
};

/*
 * INTx only: INTA-D reach the GIC over their own lines, and there is no MSI
 * controller behind this root complex. Supplying .msi_init keeps the
 * DesignWare built-in MSI controller out: dw_pcie_host_init() derives
 * pp->has_msi_ctrl from the absence of an .msi_init hook, and the fallback
 * would take over the application block's "ir" line as a chained MSI
 * demultiplexer.
 */
static int intel_pcie_xrx500_msi_init(struct dw_pcie_rp *pp)
{
	return 0;
}

static int intel_pcie_xrx500_rc_init(struct dw_pcie_rp *pp)
{
	pp->bridge->ops = &intel_pcie_xrx500_own_ops;
	pp->bridge->child_ops = &intel_pcie_xrx500_child_ops;

	return intel_pcie_rc_init(pp);
}

static const struct intel_pcie_soc xrx500_pcie_soc = {
	.dw_pcie_ops		= {
		.read_dbi = intel_pcie_xrx500_read_dbi,
		.write_dbi = intel_pcie_xrx500_write_dbi,
	},
	.dw_pcie_host_ops	= {
		.init = intel_pcie_xrx500_rc_init,
		.msi_init = intel_pcie_xrx500_msi_init,
	},
	.app_regmap_rd_table	= &intel_pcie_app_regmap_rd_table,
	/* Unmask the INTx sources and nothing else. */
	.irn_mask		= PCIE_APP_IRN_INTX,
	/*
	 * No core reset line of its own: the controller leaves reset with
	 * the block it sits in, and the vendor devicetree describes no
	 * "resets" here.
	 */
	.phy_resets_core	= true,
	/*
	 * The controller decodes the "config" window itself; it is not
	 * ECAM-shaped, so the bus number is masked to three bits and
	 * bus-range stops at 7.
	 */
	.native_ecam		= true,
	/*
	 * Byte swapping for this SoC is in the chiptop syscon rather than in
	 * the controller, so an absent regmap is not a missing nicety, it is
	 * a datapath left in an unknown endianness. See
	 * intel_pcie_get_resources().
	 */
	.needs_endian_syscon	= true,
};

static int intel_pcie_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct intel_pcie *pcie;
	struct dw_pcie_rp *pp;
	struct dw_pcie *pci;
	const struct intel_pcie_soc *data;
	int ret;

	data = device_get_match_data(dev);
	if (!data)
		return -ENODEV;

	pcie = devm_kzalloc(dev, sizeof(*pcie), GFP_KERNEL);
	if (!pcie)
		return -ENOMEM;

	platform_set_drvdata(pdev, pcie);
	pci = &pcie->pci;
	pci->dev = dev;
	pci->use_parent_dt_ranges = true;
	pp = &pci->pp;
	pcie->irn_mask = data->irn_mask;

	ret = intel_pcie_get_resources(pdev, data);
	if (ret)
		return ret;

	ret = intel_pcie_ep_rst_init(pcie);
	if (ret)
		return ret;

	pci->ops = &data->dw_pcie_ops;
	pp->ops = &data->dw_pcie_host_ops;
	pp->native_ecam = data->native_ecam;

	ret = dw_pcie_host_init(pp);
	if (ret) {
		dev_err(dev, "Cannot initialize host\n");
		return ret;
	}

	return 0;
}

static void lantiq_pcie_fixup_class(struct pci_dev *dev)
{
	dev->class = (PCI_CLASS_BRIDGE_PCI << 8) | (dev->class & 0xff);
}
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_INFINEON, PCI_DEVICE_ID_INFINEON_PCIE,
			lantiq_pcie_fixup_class);
DECLARE_PCI_FIXUP_EARLY(PCI_VENDOR_ID_LANTIQ, PCI_DEVICE_ID_LANTIQ_PCIE,
			lantiq_pcie_fixup_class);

static const struct dev_pm_ops intel_pcie_pm_ops = {
	NOIRQ_SYSTEM_SLEEP_PM_OPS(intel_pcie_suspend_noirq,
				  intel_pcie_resume_noirq)
};

static const struct of_device_id of_intel_pcie_match[] = {
	{ .compatible = "intel,lgm-pcie", .data = &pcie_data },
	{ .compatible = "intel,xrx500-pcie", .data = &xrx500_pcie_soc },
	{ .compatible = "lantiq,xrx200-pcie", .data = &lantiq_pcie_data },
	{ .compatible = "lantiq,xrx300-pcie", .data = &lantiq_pcie_data },
	{}
};

static struct platform_driver intel_pcie_driver = {
	.probe = intel_pcie_probe,
	.remove = intel_pcie_remove,
	.driver = {
		.name = "intel-gw-pcie",
		.of_match_table = of_intel_pcie_match,
		.pm = &intel_pcie_pm_ops,
	},
};
builtin_platform_driver(intel_pcie_driver);
