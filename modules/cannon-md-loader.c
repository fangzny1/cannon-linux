// SPDX-License-Identifier: GPL-2.0
/*
 * Staged modem image loader probe for Xiaomi Redmi Note 9 5G (cannon).
 *
 * Adapted from mt6853-mainline's pecm30-md-loader.c with cannon's decoded
 * ccci_tag_mem / CHECK_HEADER addresses:
 *   - MD_ROM_BASE  = 0x96000000 (CHECK_HEADER rom_load_size = 0x01e50b1c)
 *   - MD_DRDI_BASE = 0x97e50b1c (md1drdi size = 0x00071640)
 *   - MD_DSP_BASE  = 0xb29e0000 (MPU region 11: 0xb29e0000..0xb2ffffff)
 *
 * Safety gates:
 *   - Requires inspect=1, compatible "xiaomi,cannon" + "mediatek,mt6853",
 *     and exact androidboot.serialno match via serial= parameter.
 *   - Verifies via region_intersects() that neither target window overlaps
 *     System RAM before mapping/writing (protects against missing DRDI no-map).
 *   - Reads md1img strictly O_RDONLY; never touches NV/NVRAM/NVDATA/SIM.
 *   - Supports load_only=1 to load and verify images without touching SPM/SMC.
 */
#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/file.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/string.h>
#include <linux/vmalloc.h>
#include <dt-bindings/clock/mt6853-clk.h>

#define MD_ROM_BASE		0x96000000UL
#define MD_ROM_WIN_END		0x97ED0000UL
#define MD_DSP_BASE		0xB29E0000UL
#define MD_DSP_WIN_SIZE		0x00620000UL
#define MD_HEADER_MAGIC		0x58881688U
#define MD_HEADER_SIZE		512U
#define MD_CHECK_HDR_SIZE	512U
#define MD_CHECK_MAGIC		"CHECK_HEADER"
#define MD_IMAGE_SCAN_LIMIT	0x08000000ULL
#define MD_IMAGE_MAX_SIZE	0x04000000U

#define TOPCKGEN_BASE		0x10000000UL
#define INFRA_BASE		0x10001000UL
#define SPM_BASE		0x10006000UL
#define CCIF_AP_BASE		0x10209000UL
#define CCIF_MD_BASE		0x1020A000UL

#define INFRA_CCIF_RESET0	0x150
#define INFRA_CCIF_RESET1	0x154
#define INFRA_MD_PROT_SET	0x2A0
#define INFRA_MD_PROT_CLR	0x2A4
#define INFRA_MD_PROT_STA	0x228
#define INFRA_MD_VDNR_SET	0xB84
#define INFRA_MD_VDNR_CLR	0xB88
#define INFRA_MD_VDNR_STA	0xB90
#define INFRA_MD_PROT_MASK	BIT(7)
#define INFRA_MD_VDNR_MASK	(BIT(2) | BIT(12) | BIT(20))
#define INFRA_CCIF_SPI0_MASK	(BIT(12) | BIT(13) | BIT(23) | BIT(26))
#define INFRA_CCIF_SPI6_MASK	(BIT(10) | BIT(16) | BIT(17) | BIT(26) | BIT(29))
#define INFRA_CLDMA_SPI1_MASK	BIT(3)
#define INFRA_MD_SRCCLKENA	0xF0C
#define SPM_MD1_PWR_CON		0x300
#define SPM_MD_EXT_BUCK_ISO	0x398
#define SPM_PWR_STATUS		0x16C

#define CCCI_SECURE_POWER_CONFIG	6
#define CCCI_SECURE_FLIGHT_MODE		7
#define MD_KERNEL_BOOT_UP		0
#define MD_FLIGHT_MODE_OFF		0

#define CCIF_CON		0x00
#define CCIF_BUSY		0x04
#define CCIF_START		0x08
#define CCIF_TCHNUM		0x0C
#define CCIF_RCHNUM		0x10
#define CCIF_ACK		0x14
#define CCIF_CHDATA		0x100
#define CCIF_SRAM_SIZE		512

static bool inspect;
module_param(inspect, bool, 0444);
static char expect_serial[64];
module_param_string(serial, expect_serial, sizeof(expect_serial), 0444);
static char md_part[128] = "/dev/sdc21";
module_param_string(md_part, md_part, sizeof(md_part), 0444);
static bool load_only = true;
module_param(load_only, bool, 0444);
static bool release_only;
module_param(release_only, bool, 0444);
static bool release;
module_param(release, bool, 0444);
static bool do_flight_off;
module_param(do_flight_off, bool, 0444);
static bool do_ccif_reset;
module_param(do_ccif_reset, bool, 0444);
static bool do_power_cycle;
module_param(do_power_cycle, bool, 0444);
static bool skip_ccif_clear;
module_param(skip_ccif_clear, bool, 0444);
static bool keep_flight = true;
module_param(keep_flight, bool, 0444);
static bool query_boot_status;
module_param(query_boot_status, bool, 0444);
static unsigned int poll_ms = 10000;
module_param(poll_ms, uint, 0444);

static bool ram_guard_ok;
static bool header_ok;
static bool rom_loaded, drdi_loaded, dsp_loaded;
static unsigned int rom_raw_size, rom_load_size, drdi_size, dsp_size, total_img_size;
static unsigned long drdi_base;
static bool power_ok;
static int vrfdig_uv_before, vrfdig_uv_after, vrfdig_ret = -EINVAL;
static bool vrfdig_enabled;
static int md_clks_enabled, md_clks_failed;
static unsigned long smc_ret, smc_s0, smc_s1;
static unsigned long flight_ret;
static unsigned long boot_ret, boot_s0, boot_s1;
static unsigned long rch_seen, rch_changes;
static unsigned long ap_ccif_regs[6], md_ccif_regs[6];
static unsigned long ap_sram[4], md_sram[4];
static unsigned long md1_pwr_con, md_ext_buck_iso, md_pwr_status;
static unsigned long prot_before, prot_after, vdnr_before, vdnr_after;

module_param(ram_guard_ok, bool, 0444);
module_param(header_ok, bool, 0444);
module_param(rom_loaded, bool, 0444);
module_param(drdi_loaded, bool, 0444);
module_param(dsp_loaded, bool, 0444);
module_param(rom_raw_size, uint, 0444);
module_param(rom_load_size, uint, 0444);
module_param(drdi_size, uint, 0444);
module_param(dsp_size, uint, 0444);
module_param(total_img_size, uint, 0444);
module_param(drdi_base, ulong, 0444);
module_param(power_ok, bool, 0444);
module_param(vrfdig_uv_before, int, 0444);
module_param(vrfdig_uv_after, int, 0444);
module_param(vrfdig_ret, int, 0444);
module_param(vrfdig_enabled, bool, 0444);
module_param(md_clks_enabled, int, 0444);
module_param(md_clks_failed, int, 0444);
module_param(smc_ret, ulong, 0444);
module_param(smc_s0, ulong, 0444);
module_param(smc_s1, ulong, 0444);
module_param(flight_ret, ulong, 0444);
module_param(boot_ret, ulong, 0444);
module_param(boot_s0, ulong, 0444);
module_param(boot_s1, ulong, 0444);
module_param(rch_seen, ulong, 0444);
module_param(rch_changes, ulong, 0444);
module_param_array(ap_ccif_regs, ulong, NULL, 0444);
module_param_array(md_ccif_regs, ulong, NULL, 0444);
module_param_array(ap_sram, ulong, NULL, 0444);
module_param_array(md_sram, ulong, NULL, 0444);
module_param(md1_pwr_con, ulong, 0444);
module_param(md_ext_buck_iso, ulong, 0444);
module_param(md_pwr_status, ulong, 0444);
module_param(prot_before, ulong, 0444);
module_param(prot_after, ulong, 0444);
module_param(vdnr_before, ulong, 0444);
module_param(vdnr_after, ulong, 0444);

static const unsigned int md_clk_ids[] = {
	CLK_INFRA_DPMAIF_MAIN,
	CLK_INFRA_CLDMA_BCLK,
	CLK_INFRA_CCIF_AP,
	CLK_INFRA_CCIF_MD,
	CLK_INFRA_CCIF1_AP,
	CLK_INFRA_CCIF1_MD,
	CLK_INFRA_CCIF2_AP,
	CLK_INFRA_CCIF2_MD,
	CLK_INFRA_CCIF4_MD,
	CLK_INFRA_CCIF5_MD,
};

static bool match_target_serial(const char *cmdline)
{
	static const char prefix[] = "androidboot.serialno=";
	size_t expected_len = strlen(expect_serial);
	bool found = false;

	if (!expected_len)
		return false;

	while (*cmdline) {
		size_t len;

		cmdline += strspn(cmdline, " \t\n");
		len = strcspn(cmdline, " \t\n");
		if (len >= sizeof(prefix) - 1 &&
		    !strncmp(cmdline, prefix, sizeof(prefix) - 1)) {
			if (len != (sizeof(prefix) - 1) + expected_len ||
			    memcmp(cmdline + sizeof(prefix) - 1, expect_serial,
				   expected_len))
				return false;
			found = true;
		}
		cmdline += len;
	}
	return found;
}

static bool check_window_disjoint(phys_addr_t base, resource_size_t size,
				  const char *label)
{
	int rc;

	rc = region_intersects(base, size, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE);
	if (rc != REGION_DISJOINT) {
		pr_err("cannon-md-loader: REFUSE %s [%#llx..%#llx]: overlaps System RAM (rc=%d)\n",
		       label, (unsigned long long)base,
		       (unsigned long long)(base + size - 1), rc);
		return false;
	}
	return true;
}

static int copy_to_reserved(struct file *file, loff_t data_pos,
			    unsigned int size, phys_addr_t dest, const char *tag)
{
	void *buf, *mapped;
	ssize_t got;
	u32 w0 = 0, w1 = 0;

	if (!size || size > MD_IMAGE_MAX_SIZE)
		return -EINVAL;

	buf = vmalloc(size);
	if (!buf)
		return -ENOMEM;

	got = kernel_read(file, buf, size, &data_pos);
	if (got != size) {
		vfree(buf);
		return got < 0 ? (int)got : -EIO;
	}

	mapped = memremap(dest, size, MEMREMAP_WC);
	if (!mapped) {
		vfree(buf);
		return -ENOMEM;
	}
	memcpy(mapped, buf, size);
	wmb();
	mb();
	w0 = readl((void __iomem *)mapped);
	w1 = readl((void __iomem *)mapped + 4);
	memunmap(mapped);
	vfree(buf);

	pr_info("cannon-md-loader: loaded %s %#x B -> %#llx (readback %08x %08x)\n",
		tag, size, (unsigned long long)dest, w0, w1);
	return 0;
}

static int load_md_images(void)
{
	struct file *file;
	u8 hdr[MD_HEADER_SIZE], ch[MD_CHECK_HDR_SIZE];
	loff_t pos = 0, hpos, rom_data_pos = 0, drdi_data_pos = 0, dsp_data_pos = 0;
	u32 magic, size;
	char name[33];
	int ret;

	file = filp_open(md_part, O_RDONLY, 0);
	if (IS_ERR(file))
		return PTR_ERR(file);

	while (pos + MD_HEADER_SIZE <= MD_IMAGE_SCAN_LIMIT) {
		hpos = pos;
		ret = kernel_read(file, hdr, sizeof(hdr), &pos);
		if (ret != sizeof(hdr)) {
			ret = ret < 0 ? ret : -EIO;
			goto out;
		}
		magic = *(u32 *)hdr;
		size = *(u32 *)(hdr + 4);
		if (magic != MD_HEADER_MAGIC || !size || size > MD_IMAGE_MAX_SIZE)
			break;
		memcpy(name, hdr + 8, 32);
		name[32] = '\0';

		if (!strcmp(name, "md1rom") && !rom_raw_size) {
			rom_data_pos = hpos + MD_HEADER_SIZE;
			rom_raw_size = size;
		} else if (!strcmp(name, "md1drdi") && !drdi_size) {
			drdi_data_pos = hpos + MD_HEADER_SIZE;
			drdi_size = size;
		} else if (!strcmp(name, "md1dsp") && !dsp_size) {
			dsp_data_pos = hpos + MD_HEADER_SIZE;
			dsp_size = size;
		}
		pos = hpos + MD_HEADER_SIZE + ALIGN(size, 16);
	}

	if (!rom_raw_size || !drdi_size || !dsp_size ||
	    rom_raw_size <= MD_CHECK_HDR_SIZE) {
		ret = -ENOENT;
		goto out;
	}

	pos = rom_data_pos + rom_raw_size - MD_CHECK_HDR_SIZE;
	ret = kernel_read(file, ch, sizeof(ch), &pos);
	if (ret != sizeof(ch) || memcmp(ch, MD_CHECK_MAGIC, 12)) {
		pr_err("cannon-md-loader: CHECK_HEADER missing in md1rom\n");
		ret = -EINVAL;
		goto out;
	}

	total_img_size = *(u32 *)(ch + 176);
	rom_load_size = *(u32 *)(ch + 364);
	if (rom_load_size > rom_raw_size ||
	    *(u32 *)(ch + 368) != drdi_size ||
	    rom_load_size + drdi_size != total_img_size ||
	    MD_ROM_BASE + total_img_size > MD_ROM_WIN_END ||
	    dsp_size > MD_DSP_WIN_SIZE) {
		pr_err("cannon-md-loader: CHECK_HEADER bounds mismatch rom_load=%#x drdi=%#x total=%#x dsp=%#x\n",
		       rom_load_size, drdi_size, total_img_size, dsp_size);
		ret = -ERANGE;
		goto out;
	}
	header_ok = true;
	drdi_base = MD_ROM_BASE + rom_load_size;

	if (!check_window_disjoint(MD_ROM_BASE, total_img_size, "MD_ROM+DRDI") ||
	    !check_window_disjoint(MD_DSP_BASE, dsp_size, "MD_DSP")) {
		ret = -EFAULT;
		goto out;
	}
	ram_guard_ok = true;

	ret = copy_to_reserved(file, rom_data_pos, rom_load_size, MD_ROM_BASE, "md1rom");
	if (ret)
		goto out;
	rom_loaded = true;

	ret = copy_to_reserved(file, drdi_data_pos, drdi_size, drdi_base, "md1drdi");
	if (ret)
		goto out;
	drdi_loaded = true;

	ret = copy_to_reserved(file, dsp_data_pos, dsp_size, MD_DSP_BASE, "md1dsp");
	if (ret)
		goto out;
	dsp_loaded = true;

	ret = 0;
out:
	fput(file);
	return ret;
}

static bool poll_mask(void __iomem *reg, unsigned long mask, bool set, int timeout_ms)
{
	int waited;

	for (waited = 0; waited < timeout_ms; waited++) {
		if (!!(readl(reg) & mask) == set)
			return true;
		usleep_range(1000, 2000);
	}
	return false;
}

static bool md1_power_off(void __iomem *spm, void __iomem *infra)
{
	unsigned int val;

	writel(INFRA_MD_PROT_MASK, infra + INFRA_MD_PROT_SET);
	if (!poll_mask(infra + INFRA_MD_PROT_STA, INFRA_MD_PROT_MASK, true, 1000))
		return false;
	writel(INFRA_MD_VDNR_MASK, infra + INFRA_MD_VDNR_SET);
	if (!poll_mask(infra + INFRA_MD_VDNR_STA, INFRA_MD_VDNR_MASK, true, 1000))
		return false;

	val = readl(spm + SPM_MD1_PWR_CON) & ~BIT(2);
	writel(val, spm + SPM_MD1_PWR_CON);
	if (!poll_mask(spm + SPM_PWR_STATUS, BIT(0), false, 1000))
		return false;

	val = readl(spm + SPM_MD_EXT_BUCK_ISO) | BIT(0);
	writel(val, spm + SPM_MD_EXT_BUCK_ISO);
	val |= BIT(1);
	writel(val, spm + SPM_MD_EXT_BUCK_ISO);

	val = readl(spm + SPM_MD1_PWR_CON) & ~BIT(0);
	writel(val, spm + SPM_MD1_PWR_CON);
	pr_info("cannon-md-loader: MD powered off pwr_con=%08x status=%08x buck=%08x\n",
		readl(spm + SPM_MD1_PWR_CON), readl(spm + SPM_PWR_STATUS),
		readl(spm + SPM_MD_EXT_BUCK_ISO));
	return true;
}

static bool md1_power_on(void __iomem *spm)
{
	unsigned int val;
	int timeout = 1000;

	val = readl(spm + SPM_MD_EXT_BUCK_ISO) & ~0x3U;
	writel(val, spm + SPM_MD_EXT_BUCK_ISO);
	md_ext_buck_iso = readl(spm + SPM_MD_EXT_BUCK_ISO);

	val = readl(spm + SPM_MD1_PWR_CON) | BIT(0);
	writel(val, spm + SPM_MD1_PWR_CON);
	val |= BIT(2);
	writel(val, spm + SPM_MD1_PWR_CON);
	md1_pwr_con = readl(spm + SPM_MD1_PWR_CON);

	while (timeout--) {
		md_pwr_status = readl(spm + SPM_PWR_STATUS);
		if (md_pwr_status & BIT(0))
			return true;
		usleep_range(1000, 2000);
	}
	return false;
}

static int enable_md_clocks(void)
{
	struct device_node *provider;
	struct of_phandle_args args = { };
	struct clk *clk;
	unsigned int i;

	provider = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-infracfg");
	if (!provider) {
		md_clks_failed = ARRAY_SIZE(md_clk_ids);
		return -ENODEV;
	}
	args.np = provider;
	args.args_count = 1;
	for (i = 0; i < ARRAY_SIZE(md_clk_ids); i++) {
		args.args[0] = md_clk_ids[i];
		clk = of_clk_get_from_provider(&args);
		if (IS_ERR(clk) || clk_prepare_enable(clk))
			md_clks_failed++;
		else
			md_clks_enabled++;
	}
	of_node_put(provider);

	provider = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-topckgen");
	if (provider) {
		args.np = provider;
		args.args[0] = CLK_TOP_AXI;
		clk = of_clk_get_from_provider(&args);
		if (!IS_ERR(clk))
			clk_prepare_enable(clk);
		args.args[0] = CLK_TOP_DPMAIF_MAIN;
		clk = of_clk_get_from_provider(&args);
		if (!IS_ERR(clk))
			clk_prepare_enable(clk);
		of_node_put(provider);
	}
	return md_clks_failed ? -EIO : 0;
}

static int ensure_vrfdig(void)
{
	struct regulator *reg;
	int ret;

	reg = regulator_get_optional(NULL, "vpu");
	if (IS_ERR(reg)) {
		vrfdig_ret = PTR_ERR(reg);
		return vrfdig_ret;
	}
	vrfdig_uv_before = regulator_get_voltage(reg);
	ret = regulator_set_voltage(reg, 700000, 700000);
	if (!ret)
		ret = regulator_enable(reg);
	vrfdig_ret = ret;
	vrfdig_uv_after = regulator_get_voltage(reg);
	vrfdig_enabled = regulator_is_enabled(reg) > 0;
	regulator_put(reg);
	usleep_range(300, 500);
	return ret;
}

static void set_flight_mode(unsigned int mode)
{
	struct arm_smccc_res res = { };

	arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL, CCCI_SECURE_FLIGHT_MODE,
		      mode, 0, 0, 0, 0, 0, &res);
	flight_ret = res.a0;
	pr_info("cannon-md-loader: flight mode=%u ret=%lu\n", mode, flight_ret);
}

static void read_ccif(void __iomem *base, unsigned long out[6])
{
	out[0] = readl(base + CCIF_CON);
	out[1] = readl(base + CCIF_BUSY);
	out[2] = readl(base + CCIF_START);
	out[3] = readl(base + CCIF_TCHNUM);
	out[4] = readl(base + CCIF_RCHNUM);
	out[5] = readl(base + CCIF_ACK);
}

static int __init cannon_md_loader_init(void)
{
	const char *cmdline;
	void __iomem *top = NULL, *infra = NULL, *spm = NULL;
	void __iomem *ccif_ap = NULL, *ccif_md = NULL;
	struct arm_smccc_res res = { };
	unsigned int i, waited;
	int ret;

	if (!inspect || !of_machine_is_compatible("xiaomi,cannon") ||
	    !of_machine_is_compatible("mediatek,mt6853"))
		return -EPERM;

	ret = of_property_read_string(of_chosen, "bootargs", &cmdline);
	if (ret || !match_target_serial(cmdline))
		return -ENODEV;

	if (load_only && !release_only) {
		ret = load_md_images();
		pr_info("cannon-md-loader: load_only ret=%d rom=%d drdi=%d dsp=%d drdi_base=%#lx\n",
			ret, rom_loaded, drdi_loaded, dsp_loaded, drdi_base);
		return ret;
	}

	top = ioremap(TOPCKGEN_BASE, 0x1000);
	infra = ioremap(INFRA_BASE, 0x1000);
	spm = ioremap(SPM_BASE, 0x1000);
	ccif_ap = ioremap(CCIF_AP_BASE, 0x1000);
	ccif_md = ioremap(CCIF_MD_BASE, 0x1000);
	if (!top || !infra || !spm || !ccif_ap || !ccif_md) {
		ret = -ENOMEM;
		goto out;
	}

	if (release_only) {
		/*
		 * Use stock Xiaomi LK's already-loaded, EMI-MPU-locked MD1
		 * state directly: verify BROM ready, ensure clocks/bus/vrfdig,
		 * optionally flight-off / CCIF reset / power-cycle (without
		 * reloading md1img), release (cmd=0), and poll CCIF for HS1.
		 */
		arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
			      CCCI_SECURE_POWER_CONFIG, 3,
			      0, 0, 0, 0, 0, &res);
		if (res.a0 != 0) {
			pr_err("cannon-md-loader: release_only refused: CHECK_DONE a0=%lu\n",
			       res.a0);
			ret = -EAGAIN;
			goto out;
		}
		md_pwr_status = readl(spm + SPM_PWR_STATUS);
		md1_pwr_con = readl(spm + SPM_MD1_PWR_CON);
		md_ext_buck_iso = readl(spm + SPM_MD_EXT_BUCK_ISO);
		prot_before = readl(infra + INFRA_MD_PROT_STA);
		vdnr_before = readl(infra + INFRA_MD_VDNR_STA);
		pr_info("cannon-md-loader: release_only pre: pwr_sta=%08lx con=%08lx buck=%08lx prot=%08lx vdnr=%08lx\n",
			md_pwr_status, md1_pwr_con, md_ext_buck_iso,
			prot_before, vdnr_before);
		if (do_power_cycle) {
			set_flight_mode(1);
			if (!md1_power_off(spm, infra)) {
				pr_err("cannon-md-loader: md1_power_off timeout\n");
				ret = -ETIMEDOUT;
				goto out;
			}
			msleep(20);
		} else if (!(md_pwr_status & BIT(0))) {
			pr_err("cannon-md-loader: MD1 MTCMOS is OFF; refusing release_only\n");
			ret = -ENODEV;
			goto out;
		}
		power_ok = true;
	} else {
		set_flight_mode(1);
		if (!md1_power_off(spm, infra)) {
			ret = -ETIMEDOUT;
			goto out;
		}

		ret = load_md_images();
		if (ret) {
			pr_err("cannon-md-loader: load failed ret=%d\n", ret);
			goto out;
		}
	}

	writel(readl(top) & ~(BIT(8) | BIT(9)), top);
	writel((readl(infra + INFRA_MD_SRCCLKENA) & ~0xffU) | 0x21U,
	       infra + INFRA_MD_SRCCLKENA);
	writel(0x0B160001U, spm);
	writel(readl(spm + 8) | BIT(21), spm + 8);

	ret = enable_md_clocks();
	if (ret) {
		pr_warn("cannon-md-loader: clk fallback (enabled=%d failed=%d)\n",
			md_clks_enabled, md_clks_failed);
		writel(INFRA_CCIF_SPI0_MASK, infra + 0x88);
		writel(INFRA_CLDMA_SPI1_MASK, infra + 0xA4);
		writel(INFRA_CCIF_SPI6_MASK, infra + 0xC0);
	}

	prot_before = readl(infra + INFRA_MD_PROT_STA);
	vdnr_before = readl(infra + INFRA_MD_VDNR_STA);
	writel(INFRA_MD_VDNR_MASK, infra + INFRA_MD_VDNR_CLR);
	writel(INFRA_MD_PROT_MASK, infra + INFRA_MD_PROT_CLR);
	prot_after = readl(infra + INFRA_MD_PROT_STA);
	vdnr_after = readl(infra + INFRA_MD_VDNR_STA);

	if (!skip_ccif_clear) {
		if (!release_only || do_ccif_reset) {
			writel(BIT(7) | BIT(8), infra + INFRA_CCIF_RESET0);
			writel(BIT(7) | BIT(8), infra + INFRA_CCIF_RESET1);
			usleep_range(100, 200);
		}
		for (i = 0; i < CCIF_SRAM_SIZE / sizeof(u32); i++) {
			writel(0, ccif_ap + CCIF_CHDATA + i * sizeof(u32));
			writel(0, ccif_md + CCIF_CHDATA + i * sizeof(u32));
		}
	}

	ret = ensure_vrfdig();
	if (ret) {
		pr_err("cannon-md-loader: vrfdig err=%d\n", ret);
		goto out;
	}

	if (release_only) {
		if (do_flight_off)
			set_flight_mode(MD_FLIGHT_MODE_OFF);
		if (do_power_cycle) {
			power_ok = md1_power_on(spm);
			pr_info("cannon-md-loader: power_cycle on=%d con=%08lx buck=%08lx sta=%08lx\n",
				power_ok, md1_pwr_con, md_ext_buck_iso, md_pwr_status);
			if (!power_ok) {
				ret = -ETIMEDOUT;
				goto out;
			}
		}
	} else {
		if (!keep_flight)
			set_flight_mode(MD_FLIGHT_MODE_OFF);

		power_ok = md1_power_on(spm);
		pr_info("cannon-md-loader: power_ok=%d pwr_con=%08lx buck=%08lx sta=%08lx\n",
			power_ok, md1_pwr_con, md_ext_buck_iso, md_pwr_status);
		if (!power_ok) {
			ret = -ETIMEDOUT;
			goto out;
		}
	}

	if (release) {
		arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
			      CCCI_SECURE_POWER_CONFIG, MD_KERNEL_BOOT_UP,
			      0, 0, 0, 0, 0, &res);
		smc_ret = res.a0;
		smc_s0 = res.a1;
		smc_s1 = res.a2;
		pr_info("cannon-md-loader: release ret=%lu s0=%08lx s1=%08lx\n",
			smc_ret, smc_s0, smc_s1);
	}

	rch_seen = readl(ccif_ap + CCIF_RCHNUM) | readl(ccif_md + CCIF_RCHNUM);
	for (waited = 0; waited < poll_ms; waited += 100) {
		unsigned long r = readl(ccif_ap + CCIF_RCHNUM) |
				  readl(ccif_md + CCIF_RCHNUM);

		if (r != rch_seen) {
			rch_changes++;
			pr_info("cannon-md-loader: t=%ums rch=%08lx ap_s0=%08x ap_s1=%08x md_s0=%08x md_s1=%08x\n",
				waited, r,
				readl(ccif_ap + CCIF_CHDATA),
				readl(ccif_ap + CCIF_CHDATA + 4),
				readl(ccif_md + CCIF_CHDATA),
				readl(ccif_md + CCIF_CHDATA + 4));
		}
		rch_seen |= r;
		msleep(100);
	}
	read_ccif(ccif_ap, ap_ccif_regs);
	read_ccif(ccif_md, md_ccif_regs);
	for (i = 0; i < 4; i++) {
		ap_sram[i] = readl(ccif_ap + CCIF_CHDATA + i * sizeof(u32));
		md_sram[i] = readl(ccif_md + CCIF_CHDATA + i * sizeof(u32));
	}
	pr_info("cannon-md-loader: rch=%08lx changes=%lu\n", rch_seen, rch_changes);
	pr_info("cannon-md-loader: ap_sram=%08lx %08lx %08lx %08lx\n",
		ap_sram[0], ap_sram[1], ap_sram[2], ap_sram[3]);
	pr_info("cannon-md-loader: md_sram=%08lx %08lx %08lx %08lx\n",
		md_sram[0], md_sram[1], md_sram[2], md_sram[3]);

	if (query_boot_status) {
		arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
			      CCCI_SECURE_POWER_CONFIG, 4,
			      0, 0, 0, 0, 0, &res);
		boot_ret = res.a0;
		boot_s0 = res.a1;
		boot_s1 = res.a2;
		pr_info("cannon-md-loader: boot_status ret=%lu s0=%08lx s1=%08lx\n",
			boot_ret, boot_s0, boot_s1);
	}

	ret = 0;
out:
	if (top)
		iounmap(top);
	if (infra)
		iounmap(infra);
	if (spm)
		iounmap(spm);
	if (ccif_ap)
		iounmap(ccif_ap);
	if (ccif_md)
		iounmap(ccif_md);
	return ret;
}
module_init(cannon_md_loader_init);

static void __exit cannon_md_loader_exit(void)
{
}
module_exit(cannon_md_loader_exit);

MODULE_DESCRIPTION("Staged md1rom/md1drdi/md1dsp loader probe for Xiaomi cannon");
MODULE_LICENSE("GPL");
