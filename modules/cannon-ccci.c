// SPDX-License-Identifier: GPL-2.0
/*
 * Minimal CCCI HS1/HS2 + CCIF0 ring transport for Xiaomi Redmi Note 9 5G (cannon).
 *
 * Reuses Xiaomi LK's EMI-MPU-locked md1img at 0x96000000 without touching NV
 * partitions or enabling RF. Handles:
 *   - Safe MD1 power cycle + flight_mode off + SMC release
 *   - HS1 SRAM parsing + ap_query_md_feature_v2_1 reply (156 B, stops before +0x1b8)
 *   - Noncacheable SMEM layout at 0x8ea00000..0x8eafb7ff (zero overlap with nc_ext)
 *   - 9-queue 8-byte-aligned CCIF0 ring buffers in CCISM_MCU (721 KiB)
 *   - Polling kthread exposing framed packet char devices:
 *       /dev/ccci_ctl (q0), /dev/ccci_rpc (q1), /dev/ccci_fs (q4), /dev/ccci_at (q5)
 *
 * Does NOT send CCISM_SHM_INIT_DONE (0x11b) because SCP CCCI is not running.
 */
#include <linux/arm-smccc.h>
#include <linux/clk.h>
#include <linux/delay.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/ioport.h>
#include <linux/kfifo.h>
#include <linux/kthread.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/random.h>
#include <linux/regmap.h>
#include <linux/regulator/consumer.h>
#include <linux/slab.h>
#include <linux/soc/mediatek/mtk_sip_svc.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/timekeeping.h>
#include <linux/uaccess.h>
#include <linux/wait.h>
#include <dt-bindings/clock/mt6853-clk.h>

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

#define CCCI_SECURE_CLOCK_REQUEST	5
#define CCCI_SECURE_POWER_CONFIG	6
#define CCCI_SECURE_FLIGHT_MODE		7
#define MD_REG_AP_MDSRC_REQ		0
#define MD_REG_AP_MDSRC_ACK		1
#define MD_REG_AP_MDSRC_SETTLE		2
#define MD_KERNEL_BOOT_UP		0
#define MD_FLIGHT_MODE_OFF		0
#define MD_FLIGHT_MODE_ON		1

#define CCIF_CON		0x00
#define CCIF_BUSY		0x04
#define CCIF_START		0x08
#define CCIF_TCHNUM		0x0C
#define CCIF_RCHNUM		0x10
#define CCIF_ACK		0x14
#define CCIF_CHDATA		0x100
#define CCIF_SRAM_SIZE		512U

#define H2D_SRAM		15U
#define D2H_SRAM		15U
#define D2H_EXCEPTION_INIT	16U
#define CCIF_QUEUE_NUM		16U
#define CCIF_POLL_QUEUES	9U

#define CCCI_RBF_HEADER		0xEE0000EEU
#define CCCI_RBF_FOOTER		0xFF0000FFU
#define CCIF_PKG_HEADER		0xAABBAABBU
#define CCIF_PKG_FOOTER		0xCCDDEEFFU
#define CCIF_HDR_LEN		8U
#define CCIF_FTR_LEN		8U
#define CCCI_HDR_LEN		16U
#define CCCI_PKT_MAX		4096U

#define MD_INIT_CHK_ID		0x5555FFFFU
#define MD_FEATURE_PATTERN	0x49434343U
#define AP_FEATURE_PATTERN	0x43434349U
#define MULTI_MD_MPU_SUPPORT	2U

#define CCCI_CONTROL_RX		0U
#define CCCI_CONTROL_TX		1U
#define CCCI_UART2_TX		12U
#define CCCI_FS_TX		15U
#define CCCI_RPC_TX		33U
#define CCCI_FS_REQ_SEND_AGAIN	0x80000000U

#define CCCI_FEATURE_NOT_EXIST		0U
#define CCCI_FEATURE_NOT_SUPPORT	1U
#define CCCI_FEATURE_MUST_SUPPORT	2U
#define CCCI_FEATURE_OPTIONAL_SUPPORT	3U
#define CCCI_FEATURE_BACKWARD_COMPAT	4U
#define FEATURE_COUNT			64U

/* Runtime feature IDs (MD6297) */
#define F_BOOT_INFO			0
#define F_EXCEPTION_SMEM		1
#define F_CCIF_SMEM			2
#define F_SMART_LOGGING_SMEM		3
#define F_MD1MD3_SMEM			4
#define F_MISC_DMA_REMAP		5
#define F_MISC_RTC_32K_LESS		6
#define F_MISC_RANDOM_SEED		7
#define F_MISC_GPS_COCLOCK		8
#define F_MISC_SBP_ID			9
#define F_MISC_CCCI			10
#define F_MISC_CLIB_TIME		11
#define F_MISC_C2K			12
#define F_MD_IMAGE_START_MEM		13
#define F_CCISM_SMEM			14
#define F_CCB_SMEM			15
#define F_DHL_RAW_SMEM			16
#define F_DT_NETD_SMEM			17
#define F_DT_USB_SMEM			18
#define F_EE_AFTER_EPOF			19
#define F_AP_CCMNI_MTU			20
#define F_MISC_CUSTOMER_VAL		21
#define F_CCCI_FAST_HEADER		22
#define F_MISC_C2K_MEID			24
#define F_LWA_SMEM			25
#define F_AUDIO_RAW_SMEM		26
#define F_MULTI_MD_MPU			27
#define F_CCISM_SMEM_EXP		28
#define F_MD_PHY_CAPTURE		29
#define F_MD_CONSYS_SMEM		30
#define F_MD_USIP_SMEM			31
#define F_MD_MTEE_ENABLE		32
#define F_MD_POS_SMEM			33
#define F_UDC_RAW_SMEM			34
#define F_MD_WIFI_PROXY_SMEM		35
#define F_NVRAM_CACHE_SMEM		36
#define F_SECURITY_SMEM			37
#define F_MD_MEM_AP_VIEW_INF		38

/* cannon reserved memory windows verified from ccci_tag_mem */
#define MD_ROM_BASE		0x96000000UL
#define MD_ROM_BANK_SIZE	0x1D300000U
#define MD_IMG_TOTAL_SIZE	0x01EC215CU
#define NC_SMEM_BASE		0x8E000000UL
#define NC_SMEM_SIZE		0x00B00000U
#define NC_MD_BASE		0x40000000U
#define C_SMEM_BASE		0x88000000UL
#define C_SMEM_SIZE		0x04960000U
#define C_MD_BASE		0x48000000U
#define CCB_DATA_MD_BASE	0x48900000U
#define CCB_DATA_SIZE		0x04000000U
#define MD_CONSYS_MD_BASE	0x48000000U
#define MD_CONSYS_SIZE		0x00180000U
#define NVRAM_CACHE_AP_BASE	0x88180000UL
#define NVRAM_CACHE_MD_BASE	0x48180000U
#define NVRAM_CACHE_SIZE	0x00700000U
#define WIFI_PROXY_MD_BASE	0x40800000U
#define WIFI_PROXY_SIZE		0x00010000U

/* Safe noncacheable sub-block after RAW_DFD / WIFI_PROXY / SECURITY_SMEM */
#define DEFAULT_SMEM_BLOCK_BASE	0x8EA00000UL
#define OFF_MDCCCI_DBG		0x000000U
#define OFF_EX_SMEM_SIZE	0x010000U
#define OFF_RUNTIME_DATA	0x00E800U
#define RT_AP_SIZE		0x000800U
#define RT_MD_SIZE		0x000800U
#define OFF_DBM			0x00FE00U
#define DBM_DATA_WORDS		40U
#define OFF_CCISM_SCP		0x010000U
#define SIZE_CCISM_SCP		0x008000U
#define OFF_CCB_CTRL		0x018000U
#define SIZE_CCB_CTRL		0x001000U
#define OFF_NETD		0x019000U
#define SIZE_NETD		0x002000U
#define OFF_USB			0x01B000U
#define SIZE_USB		0x001000U
#define OFF_AUDIO		0x01C000U
#define SIZE_AUDIO		0x00D000U
#define OFF_CCISM_MCU		0x029000U
#define SIZE_CCISM_MCU		(721U * 1024U)
#define OFF_CCISM_MCU_EXP	0x0DD400U
#define SIZE_CCISM_MCU_EXP	(121U * 1024U)
#define SMEM_BLOCK_SIZE		(OFF_CCISM_MCU_EXP + SIZE_CCISM_MCU_EXP) /* 0xfb800 */
#define SMEM_BLOCK_MAP_SIZE	0x100000U

struct ccci_header {
	u32 data[2];
	u32 channel_word; /* ch:16 | seq:15 | assert:1 */
	u32 reserved;
} __packed;

struct ccci_feature_support {
	u8 support_mask:4;
	u8 version:4;
} __packed;

struct md_query_ap_feature {
	u32 head_pattern;
	struct ccci_feature_support feature_set[FEATURE_COUNT];
	u32 tail_pattern;
	u8 reserved[152];
} __packed;

struct ap_query_md_feature_v2_1 {
	u32 head_pattern;
	struct ccci_feature_support feature_set[FEATURE_COUNT];
	u32 share_memory_support;
	u32 ap_runtime_data_addr;
	u32 ap_runtime_data_size;
	u32 md_runtime_data_addr;
	u32 md_runtime_data_size;
	u32 noncached_mpu_start_addr;
	u32 noncached_mpu_total_size;
	u32 cached_mpu_start_addr;
	u32 cached_mpu_total_size;
	u32 reserve_addr[12];
	u32 tail_pattern;
} __packed;

struct ccci_runtime_feature {
	u8 feature_id;
	struct ccci_feature_support support_info;
	u8 reserved[2];
	u32 data_len;
} __packed;

struct ccci_runtime_boot_info {
	u32 boot_channel;
	u32 booting_start_id;
	u32 boot_attributes;
	u32 boot_ready_id;
} __packed;

struct ccci_runtime_share_memory {
	u32 addr;
	u32 size;
} __packed;

struct ccci_misc_info_element {
	u32 feature[4];
} __packed;

struct ccci_runtime_md_mem_ap_addr {
	u32 md_view_phy;
	u32 size;
	u32 ap_view_phy_lo32;
	u32 ap_view_phy_hi32;
} __packed;

struct ccci_ring_ctl {
	u32 read;
	u32 write;
	u32 length;
};

struct ccci_ring_desc {
	u8 __iomem *base;
	u8 __iomem *rx_buf;
	u8 __iomem *tx_buf;
	u32 rx_len;
	u32 tx_len;
	u32 total_size;
};

enum ccci_port_idx {
	PORT_CTL = 0,
	PORT_RPC = 1,
	PORT_FS = 2,
	PORT_AT = 3,
	PORT_NUM = 4,
};

struct cannon_ccci_port {
	const char *name;
	u32 queue;
	u32 default_tx_ch;
	struct miscdevice misc;
	bool registered;
	DECLARE_KFIFO(rx_fifo, u8, 65536);
	spinlock_t rx_lock;
	wait_queue_head_t rx_wq;
	struct mutex rd_lock;
	u8 rd_buf[CCCI_PKT_MAX];
	struct mutex tx_lock;
	u8 tx_buf[CCCI_PKT_MAX];
};

static const u32 rx_q_sz[CCIF_QUEUE_NUM] = {
	80 * 1024, 80 * 1024, 40 * 1024, 80 * 1024,
	20 * 1024, 20 * 1024, 64 * 1024, 0,
	8 * 1024, 0, 0, 0, 0, 0, 0, 0,
};

static const u32 tx_q_sz[CCIF_QUEUE_NUM] = {
	128 * 1024, 40 * 1024, 8 * 1024, 40 * 1024,
	20 * 1024, 20 * 1024, 64 * 1024, 0,
	8 * 1024, 0, 0, 0, 0, 0, 0, 0,
};

static const u32 rx_exp_sz[CCIF_QUEUE_NUM] = {
	12 * 1024, 32 * 1024, 8 * 1024, 0,
	0, 0, 8 * 1024, 0,
	0, 0, 0, 0, 0, 0, 0, 0,
};

static const u32 tx_exp_sz[CCIF_QUEUE_NUM] = {
	12 * 1024, 32 * 1024, 8 * 1024, 0,
	0, 0, 8 * 1024, 0,
	0, 0, 0, 0, 0, 0, 0, 0,
};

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

/* Module parameters */
static bool inspect;
module_param(inspect, bool, 0444);
static char expect_serial[64];
module_param_string(serial, expect_serial, sizeof(expect_serial), 0444);
static unsigned long smem_block_base = DEFAULT_SMEM_BLOCK_BASE;
module_param(smem_block_base, ulong, 0444);
static bool do_power_cycle = true;
module_param(do_power_cycle, bool, 0444);
static bool do_flight_off = true;
module_param(do_flight_off, bool, 0444);
static bool do_ccif_reset = true;
module_param(do_ccif_reset, bool, 0444);
static bool do_release = true;
module_param(do_release, bool, 0444);
static bool send_hs1_ack = true;
module_param(send_hs1_ack, bool, 0444);
static bool auto_seq = true;
module_param(auto_seq, bool, 0644);
static bool log_packets = true;
module_param(log_packets, bool, 0644);
static bool poweroff_on_exit;
module_param(poweroff_on_exit, bool, 0644);
static unsigned int hs1_timeout_ms = 6000;
module_param(hs1_timeout_ms, uint, 0444);
static unsigned int misc_ccci_flags = 0x3;
module_param(misc_ccci_flags, uint, 0444);
static unsigned int ccmni_mtu = 3440;
module_param(ccmni_mtu, uint, 0444);
static unsigned int rtc_32k_less;
module_param(rtc_32k_less, uint, 0444);
static bool fast_header;
module_param(fast_header, bool, 0444);
static bool restore_boot_rails = true;
module_param(restore_boot_rails, bool, 0444);
static unsigned int sbp_code;
module_param(sbp_code, uint, 0444);
static unsigned int rt_rat_wmid;
module_param(rt_rat_wmid, uint, 0444);
static unsigned int c2k_flags;
module_param(c2k_flags, uint, 0444);
static bool enable_vsim1;
module_param(enable_vsim1, bool, 0444);
static bool enable_vsim2;
module_param(enable_vsim2, bool, 0444);
static unsigned int vsim_uv = 1800000;
module_param(vsim_uv, uint, 0444);
static bool enable_vpa;
module_param(enable_vpa, bool, 0444);
static unsigned int vpa_uv = 3300000;
module_param(vpa_uv, uint, 0444);
static bool enable_rf_fe;
module_param(enable_rf_fe, bool, 0444);
static bool enable_vmodem;
module_param(enable_vmodem, bool, 0444);
static bool srclken_rf_fpm;
module_param(srclken_rf_fpm, bool, 0444);
static bool lock_md_clk_src;
static int lock_md_clk_src_set(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops lock_md_clk_src_ops = {
	.set = lock_md_clk_src_set,
	.get = param_get_bool,
};
module_param_cb(lock_md_clk_src, &lock_md_clk_src_ops, &lock_md_clk_src, 0644);
static bool pmic_lp_init;
module_param(pmic_lp_init, bool, 0444);
static bool force_dcxo_rf_sw;
module_param(force_dcxo_rf_sw, bool, 0444);
static bool va09_900mv;
module_param(va09_900mv, bool, 0444);
static bool md_clk_src_locked;
static bool dcxo_rf_sw_forced;
static struct regulator *vpa_reg;
static bool vpa_on;
static int vpa_on_set(const char *val, const struct kernel_param *kp);
static const struct kernel_param_ops vpa_on_ops = {
	.set = vpa_on_set,
	.get = param_get_bool,
};
module_param_cb(vpa_on, &vpa_on_ops, &vpa_on, 0644);
static struct regulator *rf_fe_regs[7];
static const char * const rf_fe_names[7] = {
	"vfe28", "vrf18", "vrfck_1", "vbbck", "va09", "vrf12", "vmodem"
};
static struct regulator *vmodem_reg;

/* Status parameters */
static bool hs1_seen;
static bool hs1_acked;
static bool hs2_seen;
static bool ex_seen;
static unsigned long last_rch;
static unsigned int rt_len;
static unsigned long rx_pkts[CCIF_POLL_QUEUES];
static unsigned long tx_pkts[CCIF_POLL_QUEUES];
static unsigned long dropped_pkts[PORT_NUM];
module_param(hs1_seen, bool, 0444);
module_param(hs1_acked, bool, 0444);
module_param(hs2_seen, bool, 0444);
module_param(ex_seen, bool, 0444);
module_param(last_rch, ulong, 0444);
module_param(rt_len, uint, 0444);
module_param_array(rx_pkts, ulong, NULL, 0444);
module_param_array(tx_pkts, ulong, NULL, 0444);
module_param_array(dropped_pkts, ulong, NULL, 0444);

/* Global state */
static void __iomem *top_va;
static void __iomem *infra_va;
static void __iomem *spm_va;
static void __iomem *ccif_ap_va;
static void __iomem *ccif_md_va;
static void *smem_va;
static struct ccci_ring_desc rings[CCIF_QUEUE_NUM];
static struct task_struct *poll_task;
static u16 tx_seq[64];
static unsigned int logged_pkt_count;
static u8 rx_scratch[CCCI_PKT_MAX];
static struct regulator *vsim1_reg;
static struct regulator *vsim2_reg;
static struct regulator *vpu_reg;
static struct regulator *vrf12_reg;
static struct cannon_ccci_port ports[PORT_NUM];

static int queue_to_port(u32 q)
{
	switch (q) {
	case 0:
		return PORT_CTL;
	case 1:
		return PORT_RPC;
	case 4:
		return PORT_FS;
	case 5:
		return PORT_AT;
	default:
		return -1;
	}
}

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

static bool check_disjoint(phys_addr_t base, resource_size_t size, const char *label)
{
	int rc = region_intersects(base, size, IORESOURCE_SYSTEM_RAM, IORES_DESC_NONE);

	if (rc != REGION_DISJOINT) {
		pr_err("cannon-ccci: REFUSE %s [%#llx..%#llx] overlaps RAM (rc=%d)\n",
		       label, (unsigned long long)base,
		       (unsigned long long)(base + size - 1), rc);
		return false;
	}
	return true;
}

static void smem_zero_words(void *va, size_t bytes)
{
	u32 *p = (u32 *)va;
	size_t i, n = bytes / 4;

	for (i = 0; i < n; i++)
		WRITE_ONCE(p[i], 0);
}

static void rbf_copy_from(void *dst, const u8 *buf, u32 len, u32 pos, u32 size)
{
	u8 *d = dst;
	u32 i;

	for (i = 0; i < len; i++) {
		d[i] = READ_ONCE(buf[pos]);
		pos++;
		if (pos >= size)
			pos = 0;
	}
}

static void rbf_copy_to(u8 *buf, u32 len, u32 pos, u32 size, const void *src)
{
	const u8 *s = src;
	u32 i;

	for (i = 0; i < len; i++) {
		WRITE_ONCE(buf[pos], s[i]);
		pos++;
		if (pos >= size)
			pos = 0;
	}
}

static void dump_hex_short(const char *tag, const u8 *buf, u32 len)
{
	u32 show = min_t(u32, len, 64U);
	char hex[64 * 3 + 1];
	char asc[65];
	u32 i;

	for (i = 0; i < show; i++) {
		scnprintf(hex + i * 3, 4, "%02x ", buf[i]);
		asc[i] = (buf[i] >= 32 && buf[i] < 127) ? (char)buf[i] : '.';
	}
	hex[show * 3] = '\0';
	asc[show] = '\0';
	pr_info("cannon-ccci: %s len=%u: %s |%s|\n", tag, len, hex, asc);
}

static void ring_init_region(u8 *base, const u32 *rx_tab, const u32 *tx_tab,
			     bool save_descs)
{
	u32 i, off = 0;

	for (i = 0; i < CCIF_QUEUE_NUM; i++) {
		u32 rsz = rx_tab[i];
		u32 tsz = tx_tab[i];
		u32 total = 40U + rsz + tsz;
		u8 *q = base + off;
		u32 *hdr = (u32 *)q;
		u32 *ftr = (u32 *)(q + 32U + rsz + tsz);

		WRITE_ONCE(hdr[0], CCCI_RBF_HEADER);
		WRITE_ONCE(hdr[1], CCCI_RBF_HEADER);
		WRITE_ONCE(hdr[2], 0);
		WRITE_ONCE(hdr[3], 0);
		WRITE_ONCE(hdr[4], rsz);
		WRITE_ONCE(hdr[5], 0);
		WRITE_ONCE(hdr[6], 0);
		WRITE_ONCE(hdr[7], tsz);
		WRITE_ONCE(ftr[0], CCCI_RBF_FOOTER);
		WRITE_ONCE(ftr[1], CCCI_RBF_FOOTER);

		if (save_descs) {
			rings[i].base = q;
			rings[i].rx_buf = q + 32U;
			rings[i].tx_buf = q + 32U + rsz;
			rings[i].rx_len = rsz;
			rings[i].tx_len = tsz;
			rings[i].total_size = total;
		}
		off += total;
	}
}

static u32 ring_tx_free(const struct ccci_ring_desc *r)
{
	u32 *hdr = (u32 *)r->base;
	u32 rd = READ_ONCE(hdr[5]);
	u32 wr = READ_ONCE(hdr[6]);
	u32 len = r->tx_len;

	if (!len || rd >= len || wr >= len)
		return 0;
	if (rd == wr)
		return len - 1U;
	if (rd < wr)
		return (len - wr - 1U) + rd;
	return rd - wr - 1U;
}

static int ring_tx_write(struct ccci_ring_desc *r, const u8 *pkt, u32 pkt_len)
{
	u32 *hdr = (u32 *)r->base;
	u32 wr, len, aligned, need, free_sz;
	u32 phdr[2] = { CCIF_PKG_HEADER, pkt_len };
	u32 pftr[2] = { CCIF_PKG_FOOTER, CCIF_PKG_FOOTER };

	len = r->tx_len;
	if (!len || !pkt_len || pkt_len > CCCI_PKT_MAX)
		return -EINVAL;
	aligned = ALIGN(pkt_len, 8U);
	need = CCIF_HDR_LEN + aligned + CCIF_FTR_LEN;
	free_sz = ring_tx_free(r);
	if (need >= free_sz)
		return -ENOSPC;

	wr = READ_ONCE(hdr[6]);
	rbf_copy_to(r->tx_buf, CCIF_HDR_LEN, wr, len, phdr);
	wr = (wr + CCIF_HDR_LEN) % len;
	rbf_copy_to(r->tx_buf, pkt_len, wr, len, pkt);
	if (aligned > pkt_len) {
		u8 z[8] = { 0 };

		rbf_copy_to(r->tx_buf, aligned - pkt_len,
			    (wr + pkt_len) % len, len, z);
	}
	wr = (wr + aligned) % len;
	rbf_copy_to(r->tx_buf, CCIF_FTR_LEN, wr, len, pftr);
	wr = (wr + CCIF_FTR_LEN) % len;

	wmb();
	WRITE_ONCE(hdr[6], wr);
	wmb();
	return 0;
}

static void ccif_ring_doorbell(u32 q)
{
	u32 i;

	mb();
	for (i = 0; i < 1000; i++) {
		if (!(readl(ccif_ap_va + CCIF_BUSY) & BIT(q)))
			break;
		udelay(50);
	}
	if (readl(ccif_ap_va + CCIF_BUSY) & BIT(q))
		pr_warn("cannon-ccci: CCIF q%u still busy before doorbell\n", q);
	writel(BIT(q), ccif_ap_va + CCIF_BUSY);
	writel(q, ccif_ap_va + CCIF_TCHNUM);
}

static int ring_rx_pop(u32 q, u8 *out, u32 *out_len)
{
	struct ccci_ring_desc *r = &rings[q];
	u32 *hdr = (u32 *)r->base;
	u32 rd, wr, len, avail, pkg_len, aligned, total, fpos;
	u32 phdr[2], pftr[2];

	len = r->rx_len;
	if (!len)
		return 0;
	rmb();
	rd = READ_ONCE(hdr[2]);
	wr = READ_ONCE(hdr[3]);
	if (rd == wr)
		return 0;
	if (rd >= len || wr >= len) {
		pr_warn_ratelimited("cannon-ccci: q%u bad rx ptrs rd=%u wr=%u len=%u\n",
				    q, rd, wr, len);
		return -EIO;
	}
	avail = (wr >= rd) ? (wr - rd) : (len - rd + wr);
	if (avail < CCIF_HDR_LEN + CCCI_HDR_LEN + CCIF_FTR_LEN)
		return 0;

	rbf_copy_from(phdr, r->rx_buf, CCIF_HDR_LEN, rd, len);
	if (phdr[0] != CCIF_PKG_HEADER) {
		pr_warn_ratelimited("cannon-ccci: q%u bad hdr magic %08x at rd=%u wr=%u\n",
				    q, phdr[0], rd, wr);
		return -EPROTO;
	}
	pkg_len = phdr[1];
	aligned = ALIGN(pkg_len, 8U);
	total = CCIF_HDR_LEN + aligned + CCIF_FTR_LEN;
	if (pkg_len < CCCI_HDR_LEN || pkg_len > CCCI_PKT_MAX) {
		pr_warn_ratelimited("cannon-ccci: q%u bad pkg_len %u\n", q, pkg_len);
		return -EMSGSIZE;
	}
	if (total > avail)
		return 0;

	fpos = (rd + CCIF_HDR_LEN + aligned) % len;
	rbf_copy_from(pftr, r->rx_buf, CCIF_FTR_LEN, fpos, len);
	if (pftr[0] != CCIF_PKG_FOOTER || pftr[1] != CCIF_PKG_FOOTER) {
		pr_warn_ratelimited("cannon-ccci: q%u bad ftr %08x %08x at %u\n",
				    q, pftr[0], pftr[1], fpos);
		return -EPROTO;
	}

	rbf_copy_from(out, r->rx_buf, pkg_len, (rd + CCIF_HDR_LEN) % len, len);
	*out_len = pkg_len;

	mb();
	WRITE_ONCE(hdr[2], (rd + total) % len);
	wmb();
	return 1;
}

static void push_port_packet(int pidx, const u8 *pkt, u32 len)
{
	struct cannon_ccci_port *p = &ports[pidx];
	unsigned long flags;
	u32 need = sizeof(u32) + len;

	spin_lock_irqsave(&p->rx_lock, flags);
	if (kfifo_avail(&p->rx_fifo) >= need) {
		unsigned int n1, n2;

		n1 = kfifo_in(&p->rx_fifo, (const u8 *)&len, sizeof(u32));
		n2 = kfifo_in(&p->rx_fifo, pkt, len);
		(void)n1;
		(void)n2;
		spin_unlock_irqrestore(&p->rx_lock, flags);
		wake_up_interruptible(&p->rx_wq);
	} else {
		dropped_pkts[pidx]++;
		spin_unlock_irqrestore(&p->rx_lock, flags);
		pr_warn_ratelimited("cannon-ccci: port %s fifo full, dropped len=%u\n",
				    p->name, len);
	}
}

static void handle_rx_packet(u32 q, const u8 *pkt, u32 len)
{
	const struct ccci_header *h = (const struct ccci_header *)pkt;
	u32 ch = h->channel_word & 0xFFFFU;
	u32 seq = (h->channel_word >> 16) & 0x7FFFU;
	u32 asrt = h->channel_word >> 31;
	int pidx = queue_to_port(q);

	if (q < CCIF_POLL_QUEUES)
		rx_pkts[q]++;

	if (q == 0 && ch == CCCI_CONTROL_RX && h->data[1] == 0 &&
	    h->reserved == 0 && !hs2_seen) {
		hs2_seen = true;
		pr_info("cannon-ccci: *** REAL HS2 DETECTED *** d0=%08x d1=%08x w2=%08x rsv=%08x\n",
			h->data[0], h->data[1], h->channel_word, h->reserved);
	}

	if (log_packets && (q == 0 || logged_pkt_count < 48U)) {
		char tag[96];

		logged_pkt_count++;
		scnprintf(tag, sizeof(tag),
			  "RX q%u ch=%u seq=%u a=%u d0=%08x d1=%08x rsv=%08x",
			  q, ch, seq, asrt, h->data[0], h->data[1], h->reserved);
		dump_hex_short(tag, pkt + CCCI_HDR_LEN, len - CCCI_HDR_LEN);
	}

	if (pidx >= 0)
		push_port_packet(pidx, pkt, len);
}

static int ccif_poll_fn(void *data)
{
	u32 q, rch;

	while (!kthread_should_stop()) {
		rch = readl(ccif_ap_va + CCIF_RCHNUM);
		if (rch) {
			if (rch != last_rch) {
				pr_info("cannon-ccci: RCHNUM=%08x\n", rch);
				if (rch & BIT(D2H_EXCEPTION_INIT)) {
					ex_seen = true;
					pr_warn("cannon-ccci: D2H_EXCEPTION_INIT seen (rch=%08x)\n",
						rch);
				}
			}
			last_rch = rch;
			writel(rch & 0xFFFFU, ccif_ap_va + CCIF_ACK);
		}

		for (q = 0; q < CCIF_POLL_QUEUES; q++) {
			u32 len = 0;
			int rc, guard = 0;

			if (!rings[q].rx_len)
				continue;
			while (guard++ < 32 &&
			       (rc = ring_rx_pop(q, rx_scratch, &len)) == 1)
				handle_rx_packet(q, rx_scratch, len);
		}

		usleep_range(1000, 2000);
	}
	return 0;
}

static ssize_t port_read(struct file *filp, char __user *ubuf,
			 size_t count, loff_t *ppos)
{
	struct cannon_ccci_port *p = filp->private_data;
	unsigned long flags;
	u32 pkt_len = 0;
	int ret;

	for (;;) {
		mutex_lock(&p->rd_lock);
		spin_lock_irqsave(&p->rx_lock, flags);
		if (kfifo_len(&p->rx_fifo) >= sizeof(u32)) {
			ret = kfifo_out_peek(&p->rx_fifo, (u8 *)&pkt_len, sizeof(u32));
			if (ret == sizeof(u32)) {
				if (pkt_len > count) {
					spin_unlock_irqrestore(&p->rx_lock, flags);
					mutex_unlock(&p->rd_lock);
					return -EMSGSIZE;
				}
				if (kfifo_len(&p->rx_fifo) >= sizeof(u32) + pkt_len) {
					u32 discard;
					unsigned int got;

					got = kfifo_out(&p->rx_fifo, (u8 *)&discard, sizeof(u32));
					(void)got;
					got = kfifo_out(&p->rx_fifo, p->rd_buf, pkt_len);
					spin_unlock_irqrestore(&p->rx_lock, flags);
					if (got != pkt_len ||
					    copy_to_user(ubuf, p->rd_buf, pkt_len)) {
						mutex_unlock(&p->rd_lock);
						return -EFAULT;
					}
					mutex_unlock(&p->rd_lock);
					return pkt_len;
				}
			}
		}
		spin_unlock_irqrestore(&p->rx_lock, flags);
		mutex_unlock(&p->rd_lock);

		if (filp->f_flags & O_NONBLOCK)
			return -EAGAIN;
		ret = wait_event_interruptible(p->rx_wq,
					       kfifo_len(&p->rx_fifo) >= sizeof(u32));
		if (ret)
			return ret;
	}
}

static ssize_t port_write(struct file *filp, const char __user *ubuf,
			  size_t count, loff_t *ppos)
{
	struct cannon_ccci_port *p = filp->private_data;
	struct ccci_header *h;
	u32 ch, batch_hold = 0;
	int ret;

	if (count < CCCI_HDR_LEN || count > CCCI_PKT_MAX)
		return -EINVAL;

	mutex_lock(&p->tx_lock);
	if (copy_from_user(p->tx_buf, ubuf, count)) {
		mutex_unlock(&p->tx_lock);
		return -EFAULT;
	}
	h = (struct ccci_header *)p->tx_buf;
	ch = h->channel_word & 0xFFFFU;
	if (!ch)
		ch = p->default_tx_ch;
	if (!h->data[1])
		h->data[1] = (u32)count;
	if (auto_seq && ch < ARRAY_SIZE(tx_seq)) {
		u32 seq = tx_seq[ch]++ & 0x7FFFU;

		h->channel_word = (h->channel_word & 0x80000000U) |
				  (seq << 16) | ch;
	} else {
		h->channel_word = (h->channel_word & 0xFFFF0000U) | ch;
	}

	if (ch == CCCI_FS_TX && (h->data[0] & CCCI_FS_REQ_SEND_AGAIN))
		batch_hold = 1;

	ret = ring_tx_write(&rings[p->queue], p->tx_buf, (u32)count);
	if (ret) {
		mutex_unlock(&p->tx_lock);
		return ret;
	}
	tx_pkts[p->queue]++;

	if (log_packets && (p->queue == 0 || tx_pkts[p->queue] <= 12)) {
		char tag[96];

		scnprintf(tag, sizeof(tag),
			  "TX q%u ch=%u w2=%08x d0=%08x rsv=%08x hold=%u",
			  p->queue, ch, h->channel_word, h->data[0],
			  h->reserved, batch_hold);
		dump_hex_short(tag, p->tx_buf + CCCI_HDR_LEN,
			       (u32)count - CCCI_HDR_LEN);
	}

	if (!batch_hold)
		ccif_ring_doorbell(p->queue);
	mutex_unlock(&p->tx_lock);
	return count;
}

static __poll_t port_poll(struct file *filp, poll_table *wait)
{
	struct cannon_ccci_port *p = filp->private_data;
	__poll_t mask = EPOLLOUT | EPOLLWRNORM;

	poll_wait(filp, &p->rx_wq, wait);
	if (kfifo_len(&p->rx_fifo) >= sizeof(u32))
		mask |= EPOLLIN | EPOLLRDNORM;
	return mask;
}

static int port_open(struct inode *inode, struct file *filp)
{
	struct miscdevice *mdev = filp->private_data;
	struct cannon_ccci_port *p = container_of(mdev, struct cannon_ccci_port, misc);

	filp->private_data = p;
	return 0;
}

static const struct file_operations ccci_port_fops = {
	.owner = THIS_MODULE,
	.open = port_open,
	.read = port_read,
	.write = port_write,
	.poll = port_poll,
};

static int init_ports(void)
{
	static const struct {
		const char *name;
		u32 queue;
		u32 tx_ch;
	} cfg[PORT_NUM] = {
		{ "ccci_ctl", 0, CCCI_CONTROL_TX },
		{ "ccci_rpc", 1, CCCI_RPC_TX },
		{ "ccci_fs",  4, CCCI_FS_TX },
		{ "ccci_at",  5, CCCI_UART2_TX },
	};
	int i, ret;

	for (i = 0; i < PORT_NUM; i++) {
		ports[i].name = cfg[i].name;
		ports[i].queue = cfg[i].queue;
		ports[i].default_tx_ch = cfg[i].tx_ch;
		INIT_KFIFO(ports[i].rx_fifo);
		spin_lock_init(&ports[i].rx_lock);
		init_waitqueue_head(&ports[i].rx_wq);
		mutex_init(&ports[i].rd_lock);
		mutex_init(&ports[i].tx_lock);
		ports[i].misc.minor = MISC_DYNAMIC_MINOR;
		ports[i].misc.name = cfg[i].name;
		ports[i].misc.fops = &ccci_port_fops;
		ret = misc_register(&ports[i].misc);
		if (ret)
			return ret;
		ports[i].registered = true;
	}
	return 0;
}

static void destroy_ports(void)
{
	int i;

	for (i = 0; i < PORT_NUM; i++) {
		if (ports[i].registered) {
			misc_deregister(&ports[i].misc);
			ports[i].registered = false;
		}
	}
}

static void set_flight_mode(u32 mode)
{
	struct arm_smccc_res res = {};

	arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
		      CCCI_SECURE_FLIGHT_MODE, mode,
		      0, 0, 0, 0, 0, &res);
	pr_info("cannon-ccci: flight mode=%u ret=%lu\n", mode, res.a0);
}

static void apply_md_clk_src_lock(bool locked)
{
	struct arm_smccc_res res = {};

	arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
		      CCCI_SECURE_CLOCK_REQUEST, MD_REG_AP_MDSRC_REQ,
		      locked ? 1 : 0, 0, 0, 0, 0, &res);
	md_clk_src_locked = locked;
	if (locked) {
		struct arm_smccc_res sres = {}, ares = {};
		unsigned long settle;

		arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
			      CCCI_SECURE_CLOCK_REQUEST, MD_REG_AP_MDSRC_SETTLE,
			      0, 0, 0, 0, 0, &sres);
		settle = (sres.a0 > 0 && sres.a0 < 10) ? sres.a0 : 3;
		mdelay(settle);
		arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
			      CCCI_SECURE_CLOCK_REQUEST, MD_REG_AP_MDSRC_ACK,
			      0, 0, 0, 0, 0, &ares);
		pr_info("cannon-ccci: AP_MDSRC_REQ=1 req_ret=%lu settle=%lu(raw=%lu) ack=%lu\n",
			res.a0, settle, sres.a0, ares.a0);
	} else {
		pr_info("cannon-ccci: AP_MDSRC_REQ=0 req_ret=%lu\n", res.a0);
	}
}

static int lock_md_clk_src_set(const char *val, const struct kernel_param *kp)
{
	bool want;
	int ret = kstrtobool(val, &want);

	if (ret)
		return ret;
	lock_md_clk_src = want;
	if (spm_va)
		apply_md_clk_src_lock(want);
	return 0;
}

static struct regmap *get_pwrap_regmap(struct platform_device **out_pdev)
{
	struct device_node *np;
	struct platform_device *pdev;
	struct regmap *rm;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-pwrap");
	if (!np)
		return NULL;
	pdev = of_find_device_by_node(np);
	of_node_put(np);
	if (!pdev)
		return NULL;
	rm = dev_get_regmap(&pdev->dev, NULL);
	if (!rm) {
		put_device(&pdev->dev);
		return NULL;
	}
	*out_pdev = pdev;
	return rm;
}

static void apply_pmic_pwrap_tweaks(void)
{
	struct platform_device *pdev = NULL;
	struct regmap *rm;
	unsigned int v1 = 0, v2 = 0;

	if (!pmic_lp_init && !force_dcxo_rf_sw)
		return;
	rm = get_pwrap_regmap(&pdev);
	if (!rm) {
		pr_warn("cannon-ccci: pwrap regmap not found\n");
		return;
	}
	if (pmic_lp_init) {
		regmap_read(rm, 0x149a, &v1);
		regmap_write(rm, 0x149c, BIT(1)); /* VPU SRCLKEN1 HW_LP */
		regmap_read(rm, 0x149a, &v2);
		pr_info("cannon-ccci: pmic_lp VPU_OP_CFG 0x%04x -> 0x%04x\n", v1, v2);

		regmap_read(rm, 0x1c46, &v1);
		regmap_write(rm, 0x1c48, BIT(1)); /* VA09 SRCLKEN1 OP_EN */
		regmap_write(rm, 0x1c4e, BIT(1)); /* VA09 SRCLKEN1 HW_LP */
		regmap_read(rm, 0x1c4c, &v2);
		pr_info("cannon-ccci: pmic_lp VA09 OP_EN=0x%04x OP_CFG=0x%04x\n", v1, v2);
	}
	if (force_dcxo_rf_sw) {
		regmap_read(rm, 0x0788, &v1);
		regmap_write(rm, 0x078c, 0x3U << 9); /* XO_EXTBUF4_MODE = 0 (SW) */
		regmap_write(rm, 0x078a, BIT(11));   /* XO_EXTBUF4_EN_M = 1 (ON) */
		regmap_read(rm, 0x0788, &v2);
		dcxo_rf_sw_forced = true;
		pr_info("cannon-ccci: DCXO_CW00 0x%04x -> 0x%04x (XO_EXTBUF4 SW ON)\n", v1, v2);
	}
	put_device(&pdev->dev);
}

static bool poll_reg_mask(void __iomem *reg, u32 mask, bool want_set, int timeout_ms)
{
	int i;

	for (i = 0; i < timeout_ms; i++) {
		if (!!(readl(reg) & mask) == want_set)
			return true;
		usleep_range(1000, 1500);
	}
	return false;
}

static void md1_power_off(void __iomem *spm, void __iomem *infra)
{
	u32 con, iso;

	/* Block MD bus masters before removing MTCMOS (matches stock MT6853). */
	if (infra) {
		writel(INFRA_MD_PROT_MASK, infra + INFRA_MD_PROT_SET);
		if (!poll_reg_mask(infra + INFRA_MD_PROT_STA, INFRA_MD_PROT_MASK, true, 1000))
			pr_warn("cannon-ccci: MD top bus protect ack timeout\n");
		writel(INFRA_MD_VDNR_MASK, infra + INFRA_MD_VDNR_SET);
		if (!poll_reg_mask(infra + INFRA_MD_VDNR_STA, INFRA_MD_VDNR_MASK, true, 1000))
			pr_warn("cannon-ccci: MD VDNR bus protect ack timeout\n");
	}

	con = readl(spm + SPM_MD1_PWR_CON);
	con &= ~BIT(2);
	writel(con, spm + SPM_MD1_PWR_CON);
	if (!poll_reg_mask(spm + SPM_PWR_STATUS, BIT(0), false, 1000))
		pr_warn("cannon-ccci: MD power-off ack timeout\n");

	iso = readl(spm + SPM_MD_EXT_BUCK_ISO);
	iso |= BIT(0);
	writel(iso, spm + SPM_MD_EXT_BUCK_ISO);
	iso |= BIT(1);
	writel(iso, spm + SPM_MD_EXT_BUCK_ISO);

	con = readl(spm + SPM_MD1_PWR_CON);
	con &= ~BIT(0);
	writel(con, spm + SPM_MD1_PWR_CON);

	pr_info("cannon-ccci: MD powered off con=%08x sta=%08x buck=%08x\n",
		readl(spm + SPM_MD1_PWR_CON), readl(spm + SPM_PWR_STATUS),
		readl(spm + SPM_MD_EXT_BUCK_ISO));
}

static bool md1_power_on(void __iomem *spm, void __iomem *infra)
{
	u32 con, iso;

	/* MD_EXT_BUCK_ISO[1:0] = 0 */
	iso = readl(spm + SPM_MD_EXT_BUCK_ISO);
	writel(iso & ~(BIT(0) | BIT(1)), spm + SPM_MD_EXT_BUCK_ISO);

	/* PWR_RST_B = 1, then PWR_ON = 1 (do NOT touch PWR_ON_2ND BIT(3)) */
	con = readl(spm + SPM_MD1_PWR_CON);
	con |= BIT(0);
	writel(con, spm + SPM_MD1_PWR_CON);
	con |= BIT(2);
	writel(con, spm + SPM_MD1_PWR_CON);

	if (!poll_reg_mask(spm + SPM_PWR_STATUS, BIT(0), true, 1000)) {
		pr_err("cannon-ccci: MD power-on timeout con=%08x sta=%08x\n",
		       readl(spm + SPM_MD1_PWR_CON), readl(spm + SPM_PWR_STATUS));
		return false;
	}

	if (infra) {
		writel(INFRA_MD_VDNR_MASK, infra + INFRA_MD_VDNR_CLR);
		writel(INFRA_MD_PROT_MASK, infra + INFRA_MD_PROT_CLR);
	}
	pr_info("cannon-ccci: MD powered on con=%08x sta=%08x buck=%08x\n",
		readl(spm + SPM_MD1_PWR_CON), readl(spm + SPM_PWR_STATUS),
		readl(spm + SPM_MD_EXT_BUCK_ISO));
	return true;
}

static void enable_top_clock(unsigned int id, const char *name)
{
	struct device_node *np;
	struct clk *clk;
	struct of_phandle_args args = { };

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-topckgen");
	if (!np)
		return;
	args.np = np;
	args.args_count = 1;
	args.args[0] = id;
	clk = of_clk_get_from_provider(&args);
	of_node_put(np);
	if (IS_ERR(clk)) {
		pr_warn("cannon-ccci: top clk %s lookup failed: %ld\n",
			name, PTR_ERR(clk));
		return;
	}
	if (clk_prepare_enable(clk))
		pr_warn("cannon-ccci: top clk %s enable failed\n", name);
	else
		pr_info("cannon-ccci: top clk %s enabled at %lu Hz\n",
			name, clk_get_rate(clk));
}

static int enable_md_clocks(void)
{
	struct device_node *np;
	struct clk *clk;
	int i, ok = 0, fail = 0;

	np = of_find_compatible_node(NULL, NULL, "mediatek,mt6853-infracfg");
	if (!np)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(md_clk_ids); i++) {
		struct of_phandle_args args = {
			.np = np,
			.args_count = 1,
			.args = { md_clk_ids[i] },
		};

		clk = of_clk_get_from_provider(&args);
		if (IS_ERR(clk)) {
			fail++;
			continue;
		}
		if (clk_prepare_enable(clk))
			fail++;
		else
			ok++;
	}
	of_node_put(np);
	pr_info("cannon-ccci: clocks ok=%d fail=%d\n", ok, fail);
	return fail ? -EIO : 0;
}

static void restore_buck_uv(const char *name, int target_uv)
{
	struct regulator *reg;
	int before, after, ret = 0;

	reg = regulator_get_optional(NULL, name);
	if (IS_ERR(reg)) {
		pr_warn("cannon-ccci: %s get failed: %ld\n", name, PTR_ERR(reg));
		return;
	}
	before = regulator_get_voltage(reg);
	if (before != target_uv)
		ret = regulator_set_voltage(reg, target_uv, target_uv);
	after = regulator_get_voltage(reg);
	pr_info("cannon-ccci: rail %s uv=%d->%d en=%d ret=%d\n",
		name, before, after, regulator_is_enabled(reg), ret);
	regulator_put(reg);
}

static int ensure_vrfdig(void)
{
	struct regulator *reg;
	int uv, ret = 0;

	if (restore_boot_rails) {
		/* Match stock MT6853 mt6315_S3_default_vosel: vbuck4 (VSRAM_MD) then vbuck1 (VMODEM) */
		restore_buck_uv("mt6315_3_vbuck4", 825000);
		restore_buck_uv("mt6315_3_vbuck1", 825000);

		reg = regulator_get_optional(NULL, "vrf12");
		if (!IS_ERR(reg)) {
			if (!regulator_is_enabled(reg)) {
				if (!regulator_enable(reg))
					vrf12_reg = reg;
				else
					regulator_put(reg);
			} else {
				regulator_put(reg);
			}
			pr_info("cannon-ccci: vrf12 checked (held=%d)\n", !!vrf12_reg);
		}
	}

	reg = regulator_get(NULL, "vpu");
	if (IS_ERR(reg))
		return PTR_ERR(reg);
	uv = regulator_get_voltage(reg);
	if (uv != 700000)
		ret = regulator_set_voltage(reg, 700000, 700000);
	if (!ret && !regulator_is_enabled(reg)) {
		ret = regulator_enable(reg);
		if (!ret)
			vpu_reg = reg;
	}
	pr_info("cannon-ccci: vrfdig(vpu) uv=%d->%d en=%d held=%d ret=%d\n",
		uv, regulator_get_voltage(reg), regulator_is_enabled(reg),
		!!vpu_reg, ret);
	if (!vpu_reg)
		regulator_put(reg);
	usleep_range(300, 500);
	return ret;
}

static struct regulator *enable_vsim_rail(const char *name)
{
	struct regulator *reg;
	int ret = 0;

	reg = regulator_get(NULL, name);
	if (IS_ERR(reg)) {
		pr_warn("cannon-ccci: %s get failed: %ld\n", name, PTR_ERR(reg));
		return NULL;
	}
	if (vsim_uv)
		ret = regulator_set_voltage(reg, vsim_uv, vsim_uv);
	if (!ret && !regulator_is_enabled(reg))
		ret = regulator_enable(reg);
	pr_info("cannon-ccci: %s uv=%d en=%d ret=%d\n",
		name, regulator_get_voltage(reg), regulator_is_enabled(reg), ret);
	if (ret) {
		regulator_put(reg);
		return NULL;
	}
	return reg;
}

static struct regulator *enable_rail_uv(const char *name, unsigned int uv)
{
	struct regulator *reg;
	int ret = 0;

	reg = regulator_get(NULL, name);
	if (IS_ERR(reg)) {
		pr_warn("cannon-ccci: %s get failed: %ld\n", name, PTR_ERR(reg));
		return NULL;
	}
	if (uv)
		ret = regulator_set_voltage(reg, uv, uv);
	if (!ret)
		ret = regulator_enable(reg);
	pr_info("cannon-ccci: rail %s uv=%d en=%d ret=%d\n",
		name, regulator_get_voltage(reg), regulator_is_enabled(reg), ret);
	if (ret) {
		regulator_put(reg);
		return NULL;
	}
	return reg;
}

static int vpa_on_set(const char *val, const struct kernel_param *kp)
{
	bool old = vpa_on;
	int ret = param_set_bool(val, kp);

	if (ret)
		return ret;
	if (vpa_on == old)
		return 0;
	if (vpa_on) {
		if (!vpa_reg)
			vpa_reg = enable_rail_uv("vpa", vpa_uv);
		if (!vpa_reg)
			return -EIO;
	} else if (vpa_reg) {
		regulator_disable(vpa_reg);
		regulator_put(vpa_reg);
		vpa_reg = NULL;
	}
	return 0;
}

static void append_rt(u8 **cur, struct ccci_runtime_feature *rf, const void *data)
{
	u32 i;
	u8 *d = *cur;

	for (i = 0; i < sizeof(*rf); i++)
		WRITE_ONCE(d[i], ((const u8 *)rf)[i]);
	d += sizeof(*rf);
	if (data && rf->data_len) {
		for (i = 0; i < rf->data_len; i++)
			WRITE_ONCE(d[i], ((const u8 *)data)[i]);
		d += rf->data_len;
	}
	*cur = d;
}

static u32 build_runtime_data(const struct md_query_ap_feature *md_f)
{
	u32 md_blk_base = NC_MD_BASE + (u32)(smem_block_base - NC_SMEM_BASE);
	u8 *rt_start = (u8 *)smem_va + OFF_RUNTIME_DATA;
	u8 *cur = rt_start;
	u32 i;

	smem_zero_words(rt_start, RT_AP_SIZE + RT_MD_SIZE);

	for (i = 0; i < FEATURE_COUNT; i++) {
		struct ccci_runtime_feature rf = {};
		struct ccci_runtime_boot_info bi = {};
		struct ccci_runtime_share_memory shm = {};
		struct ccci_misc_info_element me = {};
		struct ccci_runtime_md_mem_ap_addr mv[3] = {};
		struct ccci_feature_support ap = {};
		u32 u32_val = 0;
		const void *payload = NULL;
		u64 secs;

		rf.feature_id = (u8)i;

		/* Match MT6853 (MD6297) AP capability table */
		switch (i) {
		case F_BOOT_INFO:
		case F_EXCEPTION_SMEM:
		case F_CCIF_SMEM:
		case F_MISC_DMA_REMAP:
		case F_MISC_RANDOM_SEED:
		case F_MISC_GPS_COCLOCK:
		case F_MISC_SBP_ID:
		case F_MISC_CCCI:
		case F_MISC_CLIB_TIME:
		case F_MISC_C2K:
		case F_CCB_SMEM:
		case F_DHL_RAW_SMEM:
		case F_DT_NETD_SMEM:
		case F_DT_USB_SMEM:
		case F_EE_AFTER_EPOF:
		case F_AP_CCMNI_MTU:
		case F_LWA_SMEM:
		case F_AUDIO_RAW_SMEM:
		case F_MULTI_MD_MPU:
		case F_CCISM_SMEM_EXP:
		case F_MD_CONSYS_SMEM:
		case F_NVRAM_CACHE_SMEM:
			ap.support_mask = CCCI_FEATURE_MUST_SUPPORT;
			break;
		case F_CCCI_FAST_HEADER:
			ap.support_mask = fast_header ?
				CCCI_FEATURE_MUST_SUPPORT : CCCI_FEATURE_NOT_SUPPORT;
			break;
		case F_MISC_RTC_32K_LESS:
			ap.support_mask = rtc_32k_less ?
				CCCI_FEATURE_MUST_SUPPORT : CCCI_FEATURE_NOT_SUPPORT;
			break;
		case F_MD_IMAGE_START_MEM:
		case F_MD_WIFI_PROXY_SMEM:
		case F_MD_MEM_AP_VIEW_INF:
			ap.support_mask = CCCI_FEATURE_OPTIONAL_SUPPORT;
			break;
		default:
			ap.support_mask = CCCI_FEATURE_NOT_SUPPORT;
			break;
		}

		if (md_f->feature_set[i].support_mask == CCCI_FEATURE_NOT_EXIST ||
		    md_f->feature_set[i].support_mask == CCCI_FEATURE_MUST_SUPPORT) {
			rf.support_info = md_f->feature_set[i];
		} else if (md_f->feature_set[i].support_mask == CCCI_FEATURE_OPTIONAL_SUPPORT) {
			if (md_f->feature_set[i].version == ap.version &&
			    ap.support_mask >= CCCI_FEATURE_MUST_SUPPORT) {
				rf.support_info.support_mask = CCCI_FEATURE_MUST_SUPPORT;
				rf.support_info.version = ap.version;
			} else {
				rf.support_info.support_mask = CCCI_FEATURE_NOT_SUPPORT;
				rf.support_info.version = ap.version;
			}
		} else if (md_f->feature_set[i].support_mask == CCCI_FEATURE_BACKWARD_COMPAT) {
			if (md_f->feature_set[i].version >= ap.version) {
				rf.support_info.support_mask = CCCI_FEATURE_MUST_SUPPORT;
				rf.support_info.version = ap.version;
			} else {
				rf.support_info.support_mask = CCCI_FEATURE_NOT_SUPPORT;
				rf.support_info.version = ap.version;
			}
		} else {
			rf.support_info = md_f->feature_set[i];
		}

		if (rf.support_info.support_mask == CCCI_FEATURE_MUST_SUPPORT) {
			switch (i) {
			case F_BOOT_INFO:
				bi.boot_channel = CCCI_CONTROL_RX;
				bi.booting_start_id = 0; /* NORMAL_BOOT_ID | MODE_IDLE<<8 */
				rf.data_len = sizeof(bi);
				payload = &bi;
				break;
			case F_EXCEPTION_SMEM:
				shm.addr = md_blk_base + OFF_MDCCCI_DBG;
				shm.size = OFF_EX_SMEM_SIZE;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_CCIF_SMEM:
				shm.addr = md_blk_base + OFF_CCISM_MCU;
				shm.size = SIZE_CCISM_MCU;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_CCISM_SMEM_EXP:
				shm.addr = md_blk_base + OFF_CCISM_MCU_EXP;
				shm.size = SIZE_CCISM_MCU_EXP;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_CCB_SMEM:
				me.feature[0] = md_blk_base + OFF_CCB_CTRL;
				me.feature[1] = SIZE_CCB_CTRL;
				me.feature[2] = CCB_DATA_MD_BASE;
				me.feature[3] = CCB_DATA_SIZE;
				rf.data_len = sizeof(me);
				payload = &me;
				break;
			case F_DT_NETD_SMEM:
				shm.addr = md_blk_base + OFF_NETD;
				shm.size = SIZE_NETD;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_DT_USB_SMEM:
				shm.addr = md_blk_base + OFF_USB;
				shm.size = SIZE_USB;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_AUDIO_RAW_SMEM:
				shm.addr = md_blk_base + OFF_AUDIO;
				shm.size = SIZE_AUDIO;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_MD_WIFI_PROXY_SMEM:
				shm.addr = WIFI_PROXY_MD_BASE;
				shm.size = WIFI_PROXY_SIZE;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_MD_IMAGE_START_MEM:
				shm.addr = (u32)MD_ROM_BASE;
				shm.size = MD_IMG_TOTAL_SIZE;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_MISC_RANDOM_SEED:
				me.feature[0] = get_random_u32();
				rf.data_len = sizeof(me);
				payload = &me;
				break;
			case F_MISC_CCCI:
				me.feature[0] = misc_ccci_flags;
				rf.data_len = sizeof(me);
				payload = &me;
				break;
			case F_MISC_CLIB_TIME:
				secs = (u64)ktime_get_real_seconds();
				me.feature[0] = (u32)(secs & 0xFFFFFFFFULL);
				me.feature[1] = (u32)(secs >> 32);
				rf.data_len = sizeof(me);
				payload = &me;
				break;
			case F_MISC_SBP_ID:
				me.feature[0] = sbp_code;
				me.feature[1] = rt_rat_wmid;
				rf.data_len = sizeof(me);
				payload = &me;
				pr_info("cannon-ccci: MISC_INFO_SBP_ID sbp=0x%x wmid=0x%x\n",
					sbp_code, rt_rat_wmid);
				break;
			case F_MISC_C2K:
				me.feature[0] = c2k_flags;
				rf.data_len = sizeof(me);
				payload = &me;
				pr_info("cannon-ccci: MISC_INFO_C2K flags=0x%x\n",
					c2k_flags);
				break;
			case F_MISC_DMA_REMAP:
			case F_MISC_RTC_32K_LESS:
			case F_MISC_GPS_COCLOCK:
			case F_EE_AFTER_EPOF:
				rf.data_len = sizeof(me);
				payload = &me;
				break;
			case F_MD_CONSYS_SMEM:
				shm.addr = MD_CONSYS_MD_BASE;
				shm.size = MD_CONSYS_SIZE;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_NVRAM_CACHE_SMEM:
				shm.addr = NVRAM_CACHE_MD_BASE;
				shm.size = NVRAM_CACHE_SIZE;
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_DHL_RAW_SMEM:
			case F_LWA_SMEM:
				rf.data_len = sizeof(shm);
				payload = &shm;
				break;
			case F_AP_CCMNI_MTU:
				u32_val = ccmni_mtu;
				rf.data_len = sizeof(u32_val);
				payload = &u32_val;
				break;
			case F_CCCI_FAST_HEADER:
				u32_val = 1;
				rf.data_len = sizeof(u32_val);
				payload = &u32_val;
				break;
			case F_MULTI_MD_MPU:
				rf.data_len = 0;
				break;
			case F_MD_MEM_AP_VIEW_INF:
				mv[0].md_view_phy = 0;
				mv[0].size = MD_ROM_BANK_SIZE;
				mv[0].ap_view_phy_lo32 = (u32)MD_ROM_BASE;
				mv[1].md_view_phy = NC_MD_BASE;
				mv[1].size = NC_SMEM_SIZE;
				mv[1].ap_view_phy_lo32 = (u32)NC_SMEM_BASE;
				mv[2].md_view_phy = C_MD_BASE;
				mv[2].size = C_SMEM_SIZE;
				mv[2].ap_view_phy_lo32 = (u32)C_SMEM_BASE;
				rf.data_len = sizeof(mv);
				payload = mv;
				break;
			default:
				rf.data_len = 0;
				break;
			}
		}

		append_rt(&cur, &rf, payload);
	}
	wmb();
	return (u32)(cur - rt_start);
}

static void init_dbm_guards(void)
{
	u32 *dbm = (u32 *)((u8 *)smem_va + OFF_DBM);
	u32 i;

	WRITE_ONCE(dbm[0], 0x44444444U);
	WRITE_ONCE(dbm[1], 0x44444444U);
	for (i = 2; i < DBM_DATA_WORDS + 2; i++)
		WRITE_ONCE(dbm[i], 0);
	WRITE_ONCE(dbm[i++], 0x44444444U);
	WRITE_ONCE(dbm[i++], 0x44444444U);
}

static void write_sram_words(u32 off, const void *src, u32 bytes)
{
	const u32 *p = src;
	u32 i, n = bytes / 4;

	for (i = 0; i < n; i++)
		writel(p[i], ccif_ap_va + CCIF_CHDATA + off + i * 4U);
}

static void send_hs1_reply(u32 rch_hs1)
{
	struct ccci_header up_hdr = {};
	struct ap_query_md_feature_v2_1 ap_f = {};
	u32 md_blk_base = NC_MD_BASE + (u32)(smem_block_base - NC_SMEM_BASE);

	up_hdr.data[0] = 0;
	up_hdr.data[1] = sizeof(up_hdr) + sizeof(ap_f);
	up_hdr.channel_word = CCCI_CONTROL_TX;
	up_hdr.reserved = MD_INIT_CHK_ID;

	ap_f.head_pattern = AP_FEATURE_PATTERN;
	ap_f.feature_set[1].support_mask = 0;
	ap_f.feature_set[1].version = 1;
	ap_f.share_memory_support = MULTI_MD_MPU_SUPPORT;
	ap_f.ap_runtime_data_addr = md_blk_base + OFF_RUNTIME_DATA;
	ap_f.ap_runtime_data_size = RT_AP_SIZE;
	ap_f.md_runtime_data_addr = md_blk_base + OFF_RUNTIME_DATA + RT_AP_SIZE;
	ap_f.md_runtime_data_size = RT_MD_SIZE;
	ap_f.noncached_mpu_start_addr = NC_MD_BASE;
	ap_f.noncached_mpu_total_size = NC_SMEM_SIZE;
	ap_f.cached_mpu_start_addr = C_MD_BASE;
	ap_f.cached_mpu_total_size = C_SMEM_SIZE;
	ap_f.tail_pattern = AP_FEATURE_PATTERN;

	write_sram_words(0x0F0U, &up_hdr, sizeof(up_hdr));
	write_sram_words(0x100U, &ap_f, sizeof(ap_f));
	wmb();

	writel(rch_hs1 & 0xFFFFU, ccif_ap_va + CCIF_ACK);
	usleep_range(1000, 1500);
	ccif_ring_doorbell(H2D_SRAM);
	hs1_acked = true;
	pr_info("cannon-ccci: HS1 ACK sent (rt_len=%u ap_rt=%08x mcu=%08x exp=%08x)\n",
		rt_len, ap_f.ap_runtime_data_addr,
		md_blk_base + OFF_CCISM_MCU, md_blk_base + OFF_CCISM_MCU_EXP);
}

static void cleanup_all(void)
{
	if (poll_task) {
		kthread_stop(poll_task);
		poll_task = NULL;
	}
	destroy_ports();
	if (poweroff_on_exit && spm_va) {
		set_flight_mode(MD_FLIGHT_MODE_ON);
		md1_power_off(spm_va, infra_va);
	}
	if (md_clk_src_locked)
		apply_md_clk_src_lock(false);
	if (dcxo_rf_sw_forced) {
		struct platform_device *pdev = NULL;
		struct regmap *rm = get_pwrap_regmap(&pdev);

		if (rm) {
			regmap_write(rm, 0x078a, BIT(9)); /* restore XO_EXTBUF4_MODE=1 */
			put_device(&pdev->dev);
		}
		dcxo_rf_sw_forced = false;
	}
	if (vpu_reg) {
		regulator_disable(vpu_reg);
		regulator_put(vpu_reg);
		vpu_reg = NULL;
	}
	if (vrf12_reg) {
		regulator_disable(vrf12_reg);
		regulator_put(vrf12_reg);
		vrf12_reg = NULL;
	}
	if (vsim1_reg) {
		regulator_disable(vsim1_reg);
		regulator_put(vsim1_reg);
		vsim1_reg = NULL;
	}
	if (vsim2_reg) {
		regulator_disable(vsim2_reg);
		regulator_put(vsim2_reg);
		vsim2_reg = NULL;
	}
	if (vpa_reg) {
		regulator_disable(vpa_reg);
		regulator_put(vpa_reg);
		vpa_reg = NULL;
	}
	if (vmodem_reg) {
		regulator_disable(vmodem_reg);
		regulator_put(vmodem_reg);
		vmodem_reg = NULL;
	}
	{
		int k;

		for (k = 0; k < ARRAY_SIZE(rf_fe_regs); k++) {
			if (rf_fe_regs[k]) {
				regulator_disable(rf_fe_regs[k]);
				regulator_put(rf_fe_regs[k]);
				rf_fe_regs[k] = NULL;
			}
		}
	}
	if (smem_va) {
		memunmap(smem_va);
		smem_va = NULL;
	}
	if (top_va) {
		iounmap(top_va);
		top_va = NULL;
	}
	if (infra_va) {
		iounmap(infra_va);
		infra_va = NULL;
	}
	if (spm_va) {
		iounmap(spm_va);
		spm_va = NULL;
	}
	if (ccif_ap_va) {
		iounmap(ccif_ap_va);
		ccif_ap_va = NULL;
	}
	if (ccif_md_va) {
		iounmap(ccif_md_va);
		ccif_md_va = NULL;
	}
}

static int __init cannon_ccci_init(void)
{
	const char *cmdline;
	struct ccci_header dl_hdr = {};
	struct md_query_ap_feature md_f = {};
	struct arm_smccc_res res = {};
	u32 i, waited, rch = 0;
	u32 *p;
	char fstr[FEATURE_COUNT * 3 + 1];
	int ret;

	BUILD_BUG_ON(sizeof(struct ccci_header) != 16);
	BUILD_BUG_ON(sizeof(struct md_query_ap_feature) != 224);
	BUILD_BUG_ON(sizeof(struct ap_query_md_feature_v2_1) != 156);
	BUILD_BUG_ON(sizeof(struct ccci_runtime_feature) != 8);
	BUILD_BUG_ON(sizeof(struct ccci_runtime_md_mem_ap_addr) != 16);
	BUILD_BUG_ON(0x100U + sizeof(struct ap_query_md_feature_v2_1) > 0x1B8U);

	if (!inspect)
		return -EINVAL;
	if (!of_machine_is_compatible("xiaomi,cannon") ||
	    !of_machine_is_compatible("mediatek,mt6853"))
		return -ENODEV;
	if (!of_chosen || of_property_read_string(of_chosen, "bootargs", &cmdline) ||
	    !match_target_serial(cmdline))
		return -EPERM;
	if (smem_block_base < NC_SMEM_BASE ||
	    smem_block_base + SMEM_BLOCK_MAP_SIZE > NC_SMEM_BASE + NC_SMEM_SIZE)
		return -ERANGE;

	if (!check_disjoint(NC_SMEM_BASE, NC_SMEM_SIZE, "NC_SMEM") ||
	    !check_disjoint(C_SMEM_BASE, C_SMEM_SIZE, "C_SMEM"))
		return -EFAULT;

	top_va = ioremap(TOPCKGEN_BASE, 0x1000);
	infra_va = ioremap(INFRA_BASE, 0x1000);
	spm_va = ioremap(SPM_BASE, 0x1000);
	ccif_ap_va = ioremap(CCIF_AP_BASE, 0x1000);
	ccif_md_va = ioremap(CCIF_MD_BASE, 0x1000);
	if (!top_va || !infra_va || !spm_va || !ccif_ap_va || !ccif_md_va) {
		ret = -ENOMEM;
		goto fail;
	}

	smem_va = memremap(smem_block_base, SMEM_BLOCK_MAP_SIZE, MEMREMAP_WC);
	if (!smem_va) {
		ret = -ENOMEM;
		goto fail;
	}

	smem_zero_words(smem_va, SMEM_BLOCK_SIZE);
	{
		void *nvc = memremap(NVRAM_CACHE_AP_BASE, NVRAM_CACHE_SIZE, MEMREMAP_WC);

		if (nvc) {
			smem_zero_words(nvc, NVRAM_CACHE_SIZE);
			memunmap(nvc);
		}
	}
	init_dbm_guards();
	ring_init_region((u8 *)smem_va + OFF_CCISM_MCU, rx_q_sz, tx_q_sz, true);
	ring_init_region((u8 *)smem_va + OFF_CCISM_MCU_EXP, rx_exp_sz, tx_exp_sz, false);
	wmb();

	if (do_power_cycle) {
		set_flight_mode(MD_FLIGHT_MODE_ON);
		md1_power_off(spm_va, infra_va);
		msleep(200);
	}

	writel(readl(top_va) & ~(BIT(8) | BIT(9)), top_va);
	writel((readl(infra_va + INFRA_MD_SRCCLKENA) & ~0xFFU) | 0x21U,
	       infra_va + INFRA_MD_SRCCLKENA);
	writel(0x0B160001U, spm_va);
	writel(readl(spm_va + 8) | BIT(21), spm_va + 8);

	if (enable_md_clocks()) {
		writel(INFRA_CCIF_SPI0_MASK, infra_va + 0x88);
		writel(INFRA_CLDMA_SPI1_MASK, infra_va + 0xA4);
		writel(INFRA_CCIF_SPI6_MASK, infra_va + 0xC0);
	}
	enable_top_clock(CLK_TOP_AXI, "top_axi");
	enable_top_clock(CLK_TOP_DPMAIF_MAIN, "top_dpmaif_main");

	if (!do_power_cycle) {
		writel(INFRA_MD_VDNR_MASK, infra_va + INFRA_MD_VDNR_CLR);
		writel(INFRA_MD_PROT_MASK, infra_va + INFRA_MD_PROT_CLR);
	}

	if (do_ccif_reset) {
		writel(BIT(7) | BIT(8), infra_va + INFRA_CCIF_RESET0);
		writel(BIT(7) | BIT(8), infra_va + INFRA_CCIF_RESET1);
		usleep_range(100, 200);
	}
	writel(0xFFFFFFFFU, ccif_ap_va + CCIF_ACK);
	writel(0xFFFFFFFFU, ccif_md_va + CCIF_ACK);
	for (i = 0; i < CCIF_SRAM_SIZE / 4U; i++) {
		writel(0, ccif_ap_va + CCIF_CHDATA + i * 4U);
		writel(0, ccif_md_va + CCIF_CHDATA + i * 4U);
	}

	ret = ensure_vrfdig();
	if (ret)
		goto fail;
	if (enable_vsim1)
		vsim1_reg = enable_vsim_rail("vsim1");
	if (enable_vsim2)
		vsim2_reg = enable_vsim_rail("vsim2");
	if (enable_vpa)
		vpa_reg = enable_rail_uv("vpa", vpa_uv);
	if (enable_vmodem)
		vmodem_reg = enable_rail_uv("vmodem", 0);
	if (enable_rf_fe) {
		for (i = 0; i < ARRAY_SIZE(rf_fe_names); i++)
			rf_fe_regs[i] = enable_rail_uv(rf_fe_names[i],
				(va09_900mv && !strcmp(rf_fe_names[i], "va09")) ? 900000 : 0);
	}
	apply_pmic_pwrap_tweaks();
	if (srclken_rf_fpm) {
		void __iomem *rc = ioremap(0x1000F000UL, 0x1000);

		if (rc) {
			u32 before = readl(rc + 0x824);
			u32 after = (before & ~(0x7U << 3)) | (1U << 3) | (1U << 4);

			writel(after, rc + 0x824);
			pr_info("cannon-ccci: SRCLKEN_RC SYS_RF 0x%08x -> 0x%08x (rb=0x%08x)\n",
				before, after, readl(rc + 0x824));
			iounmap(rc);
		}
	}

	if (do_flight_off)
		set_flight_mode(MD_FLIGHT_MODE_OFF);

	if (do_power_cycle && !md1_power_on(spm_va, infra_va)) {
		ret = -ETIMEDOUT;
		goto fail;
	}
	if (lock_md_clk_src)
		apply_md_clk_src_lock(true);

	ret = init_ports();
	if (ret)
		goto fail;

	if (do_release) {
		arm_smccc_smc(MTK_SIP_KERNEL_CCCI_CONTROL,
			      CCCI_SECURE_POWER_CONFIG, MD_KERNEL_BOOT_UP,
			      0, 0, 0, 0, 0, &res);
		pr_info("cannon-ccci: release ret=%lu s0=%08lx s1=%08lx\n",
			res.a0, res.a1, res.a2);
	}

	for (waited = 0; waited < hs1_timeout_ms; waited += 10) {
		rch = readl(ccif_ap_va + CCIF_RCHNUM);
		if (rch & BIT(D2H_SRAM))
			break;
		msleep(10);
	}
	last_rch = rch;
	if (!(rch & BIT(D2H_SRAM))) {
		pr_err("cannon-ccci: HS1 timeout after %ums (rch=%08x)\n",
		       hs1_timeout_ms, rch);
		ret = -ETIMEDOUT;
		goto fail;
	}

	p = (u32 *)&dl_hdr;
	for (i = 0; i < sizeof(dl_hdr) / 4U; i++)
		p[i] = readl(ccif_ap_va + CCIF_CHDATA + i * 4U);
	p = (u32 *)&md_f;
	for (i = 0; i < sizeof(md_f) / 4U; i++)
		p[i] = readl(ccif_ap_va + CCIF_CHDATA + 0x10U + i * 4U);

	for (i = 0; i < FEATURE_COUNT; i++)
		scnprintf(fstr + i * 3, 4, "%02x ",
			  ((const u8 *)md_f.feature_set)[i]);
	fstr[FEATURE_COUNT * 3] = '\0';
	pr_info("cannon-ccci: HS1 at t=%ums rch=%08x hdr=%08x %08x %08x %08x head=%08x tail=%08x\n",
		waited, rch, dl_hdr.data[0], dl_hdr.data[1],
		dl_hdr.channel_word, dl_hdr.reserved,
		md_f.head_pattern, md_f.tail_pattern);
	pr_info("cannon-ccci: HS1 features: %s\n", fstr);

	if (dl_hdr.reserved != MD_INIT_CHK_ID ||
	    md_f.head_pattern != MD_FEATURE_PATTERN ||
	    md_f.tail_pattern != MD_FEATURE_PATTERN) {
		pr_err("cannon-ccci: HS1 magic mismatch\n");
		ret = -EPROTO;
		goto fail;
	}
	hs1_seen = true;

	rt_len = build_runtime_data(&md_f);
	if (send_hs1_ack)
		send_hs1_reply(rch);

	poll_task = kthread_run(ccif_poll_fn, NULL, "cannon-ccci-poll");
	if (IS_ERR(poll_task)) {
		ret = PTR_ERR(poll_task);
		poll_task = NULL;
		goto fail;
	}
	return 0;

fail:
	cleanup_all();
	return ret;
}
module_init(cannon_ccci_init);

static void __exit cannon_ccci_exit(void)
{
	cleanup_all();
}
module_exit(cannon_ccci_exit);

MODULE_DESCRIPTION("Minimal CCCI HS1/HS2 and CCIF0 ring transport for Xiaomi cannon");
MODULE_LICENSE("GPL");
