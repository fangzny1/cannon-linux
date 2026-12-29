// SPDX-License-Identifier: GPL-2.0-only
/*
 * Strictly read-only modem preflight probe for Xiaomi Redmi Note 9 5G (cannon).
 *
 * Queries only the audited read-only ATF CCCI queries:
 *   - MTK_SIP_KERNEL_CCCI_CONTROL (0xc2000505), req=6, cmd=2 (CHECK_FLAG)
 *   - MTK_SIP_KERNEL_CCCI_CONTROL (0xc2000505), req=6, cmd=3 (CHECK_DONE)
 *
 * Reads non-secure AP status registers (TOPCKGEN, INFRACFG, SPM) without
 * writing any hardware register, changing regulators/clocks, touching NV/SIM,
 * or releasing modem reset.  CCIF is only read if MD1 MTCMOS is on and bus
 * protection is clear.  AP remap window (0x10043000) is gated behind
 * read_remap=1.
 */
#include <linux/arm-smccc.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/string.h>

#define CCCI_SECURE_POWER_CONFIG	6
#define CCCI_CMD_CHECK_FLAG		2
#define CCCI_CMD_CHECK_DONE		3

#define TOPCKGEN_BASE		0x10000000UL
#define INFRA_BASE		0x10001000UL
#define SPM_BASE		0x10006000UL
#define AP_REMAP_BASE		0x10043000UL
#define AP_REMAP_LEN		0x24UL
#define CCIF_AP_BASE		0x10209000UL
#define CCIF_MD_BASE		0x1020A000UL

#define INFRA_SPI0_GATES	0x094
#define INFRA_SPI1_GATES	0x0AC
#define INFRA_SPI6_GATES	0x0C8
#define INFRA_MD_PROT_STA	0x228
#define INFRA_MD_VDNR_STA	0xB90
#define INFRA_MD_SRCCLKENA	0xF0C
#define INFRA_MD_PROT_MASK	BIT(7)

#define SPM_PWR_CON_KEY_REG	0x000
#define SPM_SRC_CLK_REG		0x008
#define SPM_PWR_STATUS		0x16C
#define SPM_MD1_PWR_CON		0x300
#define SPM_MD_EXT_BUCK_ISO	0x398

#define CCIF_CON		0x00
#define CCIF_BUSY		0x04
#define CCIF_START		0x08
#define CCIF_TCHNUM		0x0C
#define CCIF_RCHNUM		0x10
#define CCIF_ACK		0x14

static bool inspect;
module_param(inspect, bool, 0444);
static bool read_remap;
module_param(read_remap, bool, 0444);
static char expect_serial[64];
module_param_string(serial, expect_serial, sizeof(expect_serial), 0444);

static bool snapshot_valid;
static bool brom_ready;
static unsigned long flag_a[4];
static unsigned long done_res[4];
static unsigned long flag_b[4];
static unsigned long topckgen_0;
static unsigned long infra_spi0, infra_spi1, infra_spi6;
static unsigned long infra_prot_sta, infra_vdnr_sta, infra_srcclkena;
static unsigned long spm_0, spm_8, spm_pwr_status, spm_md1_pwr_con, spm_buck_iso;
static bool ccif_read;
static unsigned long ap_ccif[6], md_ccif[6];
static bool remap_valid;
static unsigned int remap_words[9];

module_param(snapshot_valid, bool, 0444);
module_param(brom_ready, bool, 0444);
module_param_array(flag_a, ulong, NULL, 0444);
module_param_array(done_res, ulong, NULL, 0444);
module_param_array(flag_b, ulong, NULL, 0444);
module_param(topckgen_0, ulong, 0444);
module_param(infra_spi0, ulong, 0444);
module_param(infra_spi1, ulong, 0444);
module_param(infra_spi6, ulong, 0444);
module_param(infra_prot_sta, ulong, 0444);
module_param(infra_vdnr_sta, ulong, 0444);
module_param(infra_srcclkena, ulong, 0444);
module_param(spm_0, ulong, 0444);
module_param(spm_8, ulong, 0444);
module_param(spm_pwr_status, ulong, 0444);
module_param(spm_md1_pwr_con, ulong, 0444);
module_param(spm_buck_iso, ulong, 0444);
module_param(ccif_read, bool, 0444);
module_param_array(ap_ccif, ulong, NULL, 0444);
module_param_array(md_ccif, ulong, NULL, 0444);
module_param(remap_valid, bool, 0444);
module_param_array(remap_words, uint, NULL, 0444);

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

static void smc_ccci_ro(unsigned long cmd, unsigned long out[4])
{
	struct arm_smccc_res res = { };

	arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL, CCCI_SECURE_POWER_CONFIG,
		      cmd, 0, 0, 0, 0, 0, &res);
	out[0] = res.a0;
	out[1] = res.a1;
	out[2] = res.a2;
	out[3] = res.a3;
}

static int __init cannon_md_probe_init(void)
{
	const char *cmdline;
	void __iomem *top, *infra, *spm, *ccif_ap_va, *ccif_md_va, *remap;
	bool have_infra = false, have_spm = false;
	bool stable, all_one;
	int ret;

	if (!inspect || !of_machine_is_compatible("xiaomi,cannon") ||
	    !of_machine_is_compatible("mediatek,mt6853"))
		return -EPERM;

	ret = of_property_read_string(of_chosen, "bootargs", &cmdline);
	if (ret || !match_target_serial(cmdline))
		return -ENODEV;

	/* Strictly read-only: CHECK_FLAG -> CHECK_DONE -> CHECK_FLAG */
	smc_ccci_ro(CCCI_CMD_CHECK_FLAG, flag_a);
	smc_ccci_ro(CCCI_CMD_CHECK_DONE, done_res);
	smc_ccci_ro(CCCI_CMD_CHECK_FLAG, flag_b);

	stable = !memcmp(flag_a, flag_b, sizeof(flag_a));
	all_one = (flag_a[0] == 1 && flag_a[1] == 1 &&
		   flag_a[2] == 1 && flag_a[3] == 1);
	snapshot_valid = stable &&
		((done_res[0] == 0 && all_one) || (done_res[0] == 1 && !all_one));
	brom_ready = snapshot_valid && done_res[0] == 0 && all_one;

	pr_info("cannon-md-probe: CHECK_FLAG_A = [%lx, %lx, %lx, %lx]\n",
		flag_a[0], flag_a[1], flag_a[2], flag_a[3]);
	pr_info("cannon-md-probe: CHECK_DONE   = [%lx, %lx, %lx, %lx]\n",
		done_res[0], done_res[1], done_res[2], done_res[3]);
	pr_info("cannon-md-probe: CHECK_FLAG_B = [%lx, %lx, %lx, %lx]\n",
		flag_b[0], flag_b[1], flag_b[2], flag_b[3]);
	pr_info("cannon-md-probe: snapshot_valid=%d brom_ready=%d\n",
		snapshot_valid, brom_ready);

	top = ioremap(TOPCKGEN_BASE, 0x1000);
	infra = ioremap(INFRA_BASE, 0x1000);
	spm = ioremap(SPM_BASE, 0x1000);
	if (top) {
		topckgen_0 = readl(top);
		iounmap(top);
	}
	if (infra) {
		infra_spi0 = readl(infra + INFRA_SPI0_GATES);
		infra_spi1 = readl(infra + INFRA_SPI1_GATES);
		infra_spi6 = readl(infra + INFRA_SPI6_GATES);
		infra_prot_sta = readl(infra + INFRA_MD_PROT_STA);
		infra_vdnr_sta = readl(infra + INFRA_MD_VDNR_STA);
		infra_srcclkena = readl(infra + INFRA_MD_SRCCLKENA);
		iounmap(infra);
		have_infra = true;
	}
	if (spm) {
		spm_0 = readl(spm + SPM_PWR_CON_KEY_REG);
		spm_8 = readl(spm + SPM_SRC_CLK_REG);
		spm_pwr_status = readl(spm + SPM_PWR_STATUS);
		spm_md1_pwr_con = readl(spm + SPM_MD1_PWR_CON);
		spm_buck_iso = readl(spm + SPM_MD_EXT_BUCK_ISO);
		iounmap(spm);
		have_spm = true;
	}

	pr_info("cannon-md-probe: top0=%08lx infra spi=%08lx/%08lx/%08lx prot=%08lx vdnr=%08lx src=%08lx\n",
		topckgen_0, infra_spi0, infra_spi1, infra_spi6,
		infra_prot_sta, infra_vdnr_sta, infra_srcclkena);
	pr_info("cannon-md-probe: spm0=%08lx spm8=%08lx pwr_sta=%08lx md1_con=%08lx buck_iso=%08lx\n",
		spm_0, spm_8, spm_pwr_status, spm_md1_pwr_con, spm_buck_iso);

	if (have_spm && have_infra && (spm_pwr_status & BIT(0)) &&
	    !(infra_prot_sta & INFRA_MD_PROT_MASK)) {
		ccif_ap_va = ioremap(CCIF_AP_BASE, 0x1000);
		ccif_md_va = ioremap(CCIF_MD_BASE, 0x1000);
		if (ccif_ap_va && ccif_md_va) {
			ap_ccif[0] = readl(ccif_ap_va + CCIF_CON);
			ap_ccif[1] = readl(ccif_ap_va + CCIF_BUSY);
			ap_ccif[2] = readl(ccif_ap_va + CCIF_START);
			ap_ccif[3] = readl(ccif_ap_va + CCIF_TCHNUM);
			ap_ccif[4] = readl(ccif_ap_va + CCIF_RCHNUM);
			ap_ccif[5] = readl(ccif_ap_va + CCIF_ACK);
			md_ccif[0] = readl(ccif_md_va + CCIF_CON);
			md_ccif[1] = readl(ccif_md_va + CCIF_BUSY);
			md_ccif[2] = readl(ccif_md_va + CCIF_START);
			md_ccif[3] = readl(ccif_md_va + CCIF_TCHNUM);
			md_ccif[4] = readl(ccif_md_va + CCIF_RCHNUM);
			md_ccif[5] = readl(ccif_md_va + CCIF_ACK);
			ccif_read = true;
			pr_info("cannon-md-probe: ap_ccif=%08lx/%08lx/%08lx/%08lx/%08lx/%08lx\n",
				ap_ccif[0], ap_ccif[1], ap_ccif[2],
				ap_ccif[3], ap_ccif[4], ap_ccif[5]);
			pr_info("cannon-md-probe: md_ccif=%08lx/%08lx/%08lx/%08lx/%08lx/%08lx\n",
				md_ccif[0], md_ccif[1], md_ccif[2],
				md_ccif[3], md_ccif[4], md_ccif[5]);
		}
		if (ccif_ap_va)
			iounmap(ccif_ap_va);
		if (ccif_md_va)
			iounmap(ccif_md_va);
	} else {
		pr_info("cannon-md-probe: CCIF read skipped (md1_on=%d prot=%d)\n",
			!!(spm_pwr_status & BIT(0)),
			!!(infra_prot_sta & INFRA_MD_PROT_MASK));
	}

	if (read_remap && request_mem_region(AP_REMAP_BASE, AP_REMAP_LEN,
					     "cannon-md-probe")) {
		remap = ioremap(AP_REMAP_BASE, AP_REMAP_LEN);
		if (remap) {
			unsigned int b[9];
			unsigned int i;

			for (i = 0; i < 9; i++)
				remap_words[i] = readl(remap + i * 4);
			for (i = 0; i < 9; i++)
				b[i] = readl(remap + i * 4);
			remap_valid = !memcmp(remap_words, b, sizeof(b));
			iounmap(remap);
			pr_info("cannon-md-probe: remap valid=%d %08x %08x %08x %08x %08x %08x %08x %08x %08x\n",
				remap_valid,
				remap_words[0], remap_words[1], remap_words[2],
				remap_words[3], remap_words[4], remap_words[5],
				remap_words[6], remap_words[7], remap_words[8]);
		}
		release_mem_region(AP_REMAP_BASE, AP_REMAP_LEN);
	}

	return 0;
}
module_init(cannon_md_probe_init);

static void __exit cannon_md_probe_exit(void)
{
}
module_exit(cannon_md_probe_exit);

MODULE_DESCRIPTION("Read-only modem BROM/status probe for Xiaomi cannon");
MODULE_LICENSE("GPL");
