/*
 * DarwinFire Power, Charger, Battery & Clock driver for Redmi 12 "fire" (MT6768 Helio G88).
 * Appended to osfmk/arm64/amcc_rorgn_common.c before df_mali.c by fix-xcode16.sh.
 *
 * All register addresses, bitfields, and formulas are silicon-verified from the stock
 * Redmi 12 kernel (fire_linux_Image), dtb.img, and dtbo.img:
 *   - PWRAP (0x1000d000) -> MT6358 PMIC: WACS2_CMD=0xC20, RDATA=0xC24, VLDCLR=0xC28
 *   - MT6358 bucks/LDOs (500000 + sel * 6250 uV, mask 0x7f):
 *       vproc11 (A55): en=0x1388 vosel=0x13a6 | vsram_proc11: en=0x1b46 vosel=0x1bee
 *       vproc12 (A75): en=0x1408 vosel=0x1426 | vsram_proc12: en=0x1b88 vosel=0x1bf0
 *       vgpu   (Mali): en=0x1508 vosel=0x1526 | vsram_gpu:    en=0x1bc8 vosel=0x1bf4
 *   - APMIXEDSYS (0x1000c000): ARMPLL_LL 0x208/0x20c/0x214, ARMPLL_BL 0x218/0x21c/0x224,
 *       CCIPLL 0x228/0x22c/0x234, MFGPLL 0x248/0x24c/0x254
 *   - I2C6 (0x1100d000, MTK I2C v2, clock gate infracfg_ao 0x100010c4 bit 6, topckgen i2c_sel 0xa0):
 *       SYV690 (BQ25890-compatible) charger @ 7-bit 0x6a
 */

#define DFP_TOPCK_PA     0x10000000ULL
#define DFP_INFRA_PA     0x10001000ULL
#define DFP_GPIO_PA      0x10005000ULL
#define DFP_APMIXED_PA   0x1000C000ULL
#define DFP_PWRAP_PA     0x1000D000ULL
#define DFP_I2C6_PA      0x1100D000ULL

/* MT6768 PWRAP WACS2 offsets (verified from mt6768-pwrap regs @ 0x17aff90) */
#define PWRAP_WACS2_CMD      0xC20u
#define PWRAP_WACS2_RDATA    0xC24u
#define PWRAP_WACS2_VLDCLR   0xC28u
#define PWRAP_FSM_MASK       0x70000u
#define PWRAP_FSM_IDLE       0x00000u
#define PWRAP_FSM_WFVLDCLR   0x60000u

/* MT6358 PMIC registers (verified from stock kernel regulator_info structs) */
#define MT6358_SWCID             0x0008u
#define MT6358_VPROC11_EN        0x1388u
#define MT6358_VPROC11_VOSEL     0x13A6u
#define MT6358_VPROC12_EN        0x1408u
#define MT6358_VPROC12_VOSEL     0x1426u
#define MT6358_VGPU_EN           0x1508u
#define MT6358_VGPU_VOSEL        0x1526u
#define MT6358_VSRAM_P11_EN      0x1B46u
#define MT6358_VSRAM_P11_VOSEL   0x1BEEu
#define MT6358_VSRAM_P12_EN      0x1B88u
#define MT6358_VSRAM_P12_VOSEL   0x1BF0u
#define MT6358_VSRAM_GPU_EN      0x1BC8u
#define MT6358_VSRAM_GPU_VOSEL   0x1BF4u

/* APMIXEDSYS PLL register offsets */
#define PLL_ARMLL_CON0   0x208u
#define PLL_ARMLL_CON1   0x20Cu
#define PLL_ARMLL_PWR    0x214u
#define PLL_ARMBL_CON0   0x218u
#define PLL_ARMBL_CON1   0x21Cu
#define PLL_ARMBL_PWR    0x224u
#define PLL_CCI_CON0     0x228u
#define PLL_CCI_CON1     0x22Cu
#define PLL_CCI_PWR      0x234u
#define PLL_MFG_CON0     0x248u
#define PLL_MFG_CON1     0x24Cu
#define PLL_MFG_PWR      0x254u

/* MT6768 I2C v2 registers (verified from /i2c_common ver=2 & mt_i2c_do_transfer) */
#define I2C_DATA_PORT        0x00u
#define I2C_SLAVE_ADDR       0x04u
#define I2C_INTR_MASK        0x08u
#define I2C_INTR_STAT        0x0Cu
#define I2C_CONTROL          0x10u
#define I2C_TRANSFER_LEN     0x14u
#define I2C_TRANSAC_LEN      0x18u
#define I2C_DELAY_LEN        0x1Cu
#define I2C_TIMING           0x20u
#define I2C_START            0x24u
#define I2C_EXT_CONF         0x28u
#define I2C_HS               0x30u
#define I2C_IO_CONFIG        0x34u
#define I2C_FIFO_ADDR_CLR    0x38u
#define I2C_TRANSFER_LEN_AUX 0x44u
#define I2C_SOFTRESET        0x50u
#define I2C_DEBUGSTAT        0xE4u
#define I2C_FIFO_STAT        0xF4u

#define I2C_CTRL_RS          (1u << 1)
#define I2C_CTRL_CLK_EXT_EN  (1u << 3)
#define I2C_CTRL_DIR_CHANGE  (1u << 4)
#define I2C_CTRL_ACKERR_DET  (1u << 5)
#define I2C_CTRL_LEN_CHANGE  (1u << 6)

#define SYV690_ADDR          0x6Au

static volatile uint32_t *dfp_topck;
static volatile uint32_t *dfp_infra;
static volatile uint32_t *dfp_gpio;
static volatile uint32_t *dfp_apmixed;
static volatile uint32_t *dfp_pwrap;
static volatile uint8_t  *dfp_i2c6;

static int dfp_pmic_ok;
static int dfp_chg_ok;
static uint32_t dfp_gpu_mhz_cur = 364;

/* Live battery & charger state shared with df_mfb.cpp (DFSmartBattery / IOPMPowerSource) */
volatile int df_batt_valid = 0;
volatile uint32_t df_batt_pct = 85;
volatile uint32_t df_batt_mv = 4000;
volatile uint32_t df_vbus_mv = 5000;
volatile int32_t  df_ichg_ma = 0;
volatile int df_batt_charging = 0;
volatile int df_batt_ext_conn = 0;
volatile int df_batt_full = 0;
volatile uint32_t df_chg_reg0b = 0;

static inline uint32_t dfp_r32(volatile uint32_t *b, unsigned off) {
	uint32_t v = b[off >> 2];
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}
static inline void dfp_w32(volatile uint32_t *b, unsigned off, uint32_t v) {
	__asm__ volatile ("dsb sy" ::: "memory");
	b[off >> 2] = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}
static inline uint16_t dfp_i2c_r16(unsigned off) {
	uint16_t v = *(volatile uint16_t *)(dfp_i2c6 + off);
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}
static inline void dfp_i2c_w16(unsigned off, uint16_t v) {
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint16_t *)(dfp_i2c6 + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}
static inline uint8_t dfp_i2c_r8(unsigned off) {
	uint8_t v = *(volatile uint8_t *)(dfp_i2c6 + off);
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}
static inline void dfp_i2c_w8(unsigned off, uint8_t v) {
	__asm__ volatile ("dsb sy" ::: "memory");
	*(volatile uint8_t *)(dfp_i2c6 + off) = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
dfp_udelay(unsigned us)
{
	uint64_t frq = 0, t0 = 0, cur = 0;
	__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(frq));
	__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(t0));
	uint64_t ticks = (frq / 1000000ULL) * (uint64_t)us + 1;
	do {
		__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(cur));
	} while ((cur - t0) < ticks);
}

static void
dfp_map_hw(void)
{
	if (!dfp_topck)   dfp_topck   = (volatile uint32_t *)ml_io_map(DFP_TOPCK_PA, 0x1000);
	if (!dfp_infra)   dfp_infra   = (volatile uint32_t *)ml_io_map(DFP_INFRA_PA, 0x1000);
	if (!dfp_gpio)    dfp_gpio    = (volatile uint32_t *)ml_io_map(DFP_GPIO_PA, 0x1000);
	if (!dfp_apmixed) dfp_apmixed = (volatile uint32_t *)ml_io_map(DFP_APMIXED_PA, 0x1000);
	if (!dfp_pwrap)   dfp_pwrap   = (volatile uint32_t *)ml_io_map(DFP_PWRAP_PA, 0x1000);
	if (!dfp_i2c6)    dfp_i2c6    = (volatile uint8_t  *)ml_io_map(DFP_I2C6_PA, 0x1000);
}

/* ==================== 1. PWRAP -> MT6358 PMIC ==================== */

static int
dfp_pwrap_wait_idle(void)
{
	for (int i = 0; i < 5000; i++) {
		uint32_t r = dfp_r32(dfp_pwrap, PWRAP_WACS2_RDATA);
		uint32_t fsm = r & PWRAP_FSM_MASK;
		if (fsm == PWRAP_FSM_IDLE) {
			return 0;
		}
		if (fsm == PWRAP_FSM_WFVLDCLR) {
			dfp_w32(dfp_pwrap, PWRAP_WACS2_VLDCLR, 1);
		}
		dfp_udelay(2);
	}
	return -1;
}

static int
dfp_pmic_read(uint16_t reg, uint16_t *out)
{
	if (!dfp_pwrap || !out) {
		return -1;
	}
	if (dfp_pwrap_wait_idle() != 0) {
		return -2;
	}
	/* Verified from stock_kernel +0x4fd3a0: (reg << 15) & 0x7fff0000 */
	uint32_t cmd = ((uint32_t)reg << 15) & 0x7fff0000u;
	dfp_w32(dfp_pwrap, PWRAP_WACS2_CMD, cmd);
	for (int i = 0; i < 5000; i++) {
		uint32_t r = dfp_r32(dfp_pwrap, PWRAP_WACS2_RDATA);
		if ((r & PWRAP_FSM_MASK) == PWRAP_FSM_WFVLDCLR) {
			*out = (uint16_t)(r & 0xffffu);
			dfp_w32(dfp_pwrap, PWRAP_WACS2_VLDCLR, 1);
			return 0;
		}
		dfp_udelay(2);
	}
	return -3;
}

static int
dfp_pmic_write(uint16_t reg, uint16_t val)
{
	if (!dfp_pwrap) {
		return -1;
	}
	if (dfp_pwrap_wait_idle() != 0) {
		return -2;
	}
	/* Verified from stock_kernel +0x4fd588: (1<<31) | ((reg << 15) & 0x7fff0000) | val */
	uint32_t cmd = 0x80000000u | (((uint32_t)reg << 15) & 0x7fff0000u) | (uint32_t)val;
	dfp_w32(dfp_pwrap, PWRAP_WACS2_CMD, cmd);
	return dfp_pwrap_wait_idle();
}

static int
dfp_pmic_set_vosel(uint16_t reg, uint8_t sel)
{
	uint16_t cur = 0, rb = 0;
	if (sel > 0x7fu) {
		return -1;
	}
	if (dfp_pmic_read(reg, &cur) != 0) {
		return -2;
	}
	uint16_t next = (uint16_t)((cur & ~0x007fu) | (uint16_t)sel);
	if (dfp_pmic_write(reg, next) != 0) {
		return -3;
	}
	dfp_udelay(200);
	if (dfp_pmic_read(reg, &rb) != 0 || (rb & 0x7fu) != sel) {
		printf("pwr: pmic reg 0x%x verify fail (want 0x%x got 0x%x)\n", reg, sel, rb);
		return -4;
	}
	return 0;
}

static inline uint32_t dfp_sel_to_mv(uint16_t raw) {
	return (500000u + (uint32_t)(raw & 0x7fu) * 6250u) / 1000u;
}

/* ==================== 2. APMIXEDSYS CPU & GPU PLLs ==================== */

/* Verified from __mt_gpufreq_calculate_dds (+0x547148..+0x547170) */
static uint32_t
dfp_pll_read_mhz(unsigned con1_off)
{
	if (!dfp_apmixed) {
		return 0;
	}
	uint32_t con1 = dfp_r32(dfp_apmixed, con1_off);
	uint32_t posdiv = (con1 >> 24) & 7u;
	uint64_t pcw = (uint64_t)(con1 & 0x3fffffu);
	uint64_t khz = (((pcw * 260ULL + 130ULL) >> 14) >> posdiv) * 100ULL;
	return (uint32_t)(khz / 1000ULL);
}

static uint32_t
dfp_pll_calc_pcw(uint32_t target_mhz, uint32_t posdiv)
{
	uint64_t vco_mhz = (uint64_t)target_mhz << posdiv;
	uint64_t pcw = ((vco_mhz << 14) + 13ULL) / 26ULL;
	return (uint32_t)(pcw & 0x3fffffu);
}

/*
 * Safe GPU MFGPLL clock boost to 850 MHz (called from df_mali.c before Mali power-up).
 * Stock Redmi 12 GPU OPP table: 850 MHz requires Vgpu=0.800V (sel=48), Vsram=0.900V (sel=64).
 * We set Vsram_gpu=0.950V (sel=72) and Vgpu=0.850V (sel=56) (+50mV margin) and verify
 * readback via PWRAP before switching mfg_sel -> mfgpll_ck (mux=1).
 * Returns 0 if 850 MHz MFGPLL is active; -1 if caller should stay on syspll_d3 (364 MHz).
 */
int df_power_boost_gpu(void);
int
df_power_boost_gpu(void)
{
	dfp_map_hw();
	if (!dfp_topck || !dfp_apmixed || !dfp_pwrap) {
		return -1;
	}
	if (!dfp_pmic_ok) {
		uint16_t cid = 0;
		if (dfp_pmic_read(MT6358_SWCID, &cid) == 0 && (cid >> 8) == 0x58u) {
			dfp_pmic_ok = 1;
		} else {
			printf("pwr: GPU boost skipped (MT6358 CID=0x%x)\n", cid);
			return -1;
		}
	}

	uint16_t vsram0 = 0, vgpu0 = 0;
	if (dfp_pmic_read(MT6358_VSRAM_GPU_VOSEL, &vsram0) != 0 ||
	    dfp_pmic_read(MT6358_VGPU_VOSEL, &vgpu0) != 0) {
		return -1;
	}

	/* Raise Vsram_gpu FIRST (keep Vsram - Vgpu >= 100 mV) to 0.950V (sel=72) */
	if ((vsram0 & 0x7fu) < 72u) {
		if (dfp_pmic_set_vosel(MT6358_VSRAM_GPU_VOSEL, 72u) != 0) {
			return -1;
		}
	}
	/* Raise Vgpu to 0.850V (sel=56, +50mV above stock 850 MHz OPP 0.800V) */
	if ((vgpu0 & 0x7fu) < 56u) {
		if (dfp_pmic_set_vosel(MT6358_VGPU_VOSEL, 56u) != 0) {
			return -1;
		}
	}

	/* Park mfg_sel on syspll_d3 (mux=2) during MFGPLL reconfiguration */
	dfp_w32(dfp_topck, 0x58, 0x83u);
	dfp_w32(dfp_topck, 0x54, 0x02u);
	dfp_w32(dfp_topck, 0x04, 1u << 4);
	dfp_udelay(10);

	/* Ensure MFGPLL is powered on (PWR_ON=1, ISO_EN=0, PLL_EN=1) */
	uint32_t pwr = dfp_r32(dfp_apmixed, PLL_MFG_PWR);
	if (!(pwr & 1u)) {
		dfp_w32(dfp_apmixed, PLL_MFG_PWR, pwr | 1u);
		dfp_udelay(5);
	}
	pwr = dfp_r32(dfp_apmixed, PLL_MFG_PWR);
	if (pwr & 2u) {
		dfp_w32(dfp_apmixed, PLL_MFG_PWR, pwr & ~2u);
		dfp_udelay(5);
	}
	uint32_t con0 = dfp_r32(dfp_apmixed, PLL_MFG_CON0);
	if (!(con0 & 1u)) {
		dfp_w32(dfp_apmixed, PLL_MFG_CON0, con0 | 1u);
		dfp_udelay(25);
	}

	/* Program MFGPLL = 850 MHz: posdiv=2 (/4, VCO=3400 MHz), pcw=0x20b13b */
	uint32_t target_mhz = 850u;
	uint32_t posdiv = 2u;
	uint32_t pcw = dfp_pll_calc_pcw(target_mhz, posdiv);
	dfp_w32(dfp_apmixed, PLL_MFG_CON1, 0x80000000u | (posdiv << 24) | pcw);
	dfp_udelay(50);

	/* Switch topckgen mfg_sel -> mfgpll_ck (mux=1), PDN=0 */
	dfp_w32(dfp_topck, 0x58, 0x83u);
	dfp_w32(dfp_topck, 0x54, 0x01u);
	dfp_w32(dfp_topck, 0x04, 1u << 4);
	dfp_udelay(10);

	uint32_t got_mhz = dfp_pll_read_mhz(PLL_MFG_CON1);
	dfp_gpu_mhz_cur = got_mhz;
	printf("pwr: GPU MFGPLL boosted -> %u MHz (Vgpu %u->%u mV, Vsram %u->%u mV, cfg1=0x%x)\n",
	    got_mhz, dfp_sel_to_mv(vgpu0), 850u, dfp_sel_to_mv(vsram0), 950u,
	    dfp_r32(dfp_topck, 0x50));
	return (got_mhz >= 700u && got_mhz <= 1000u) ? 0 : -1;
}

uint32_t df_power_get_gpu_mhz(void);
uint32_t
df_power_get_gpu_mhz(void)
{
	return dfp_gpu_mhz_cur;
}

/* Safe same-posdiv CPU cluster step-up (never switches posdiv on a running cluster). */
static void
dfp_boost_cpu_cluster(const char *name, unsigned con1_off,
    uint16_t vproc_reg, uint16_t vsram_reg,
    uint32_t target_mhz, uint8_t target_vproc_sel, uint8_t target_vsram_sel)
{
	uint32_t con1 = dfp_r32(dfp_apmixed, con1_off);
	uint32_t posdiv = (con1 >> 24) & 7u;
	uint32_t cur_mhz = dfp_pll_read_mhz(con1_off);
	uint16_t vp0 = 0, vs0 = 0;
	if (dfp_pmic_read(vproc_reg, &vp0) != 0 || dfp_pmic_read(vsram_reg, &vs0) != 0) {
		return;
	}
	printf("pwr: %s boot %u MHz (posdiv=%u con1=0x%x Vproc=%u mV Vsram=%u mV)\n",
	    name, cur_mhz, posdiv, con1, dfp_sel_to_mv(vp0), dfp_sel_to_mv(vs0));

	if (cur_mhz >= target_mhz - 25u || cur_mhz < 400u) {
		return;
	}
	/* Verify target VCO stays safely inside MT6768 PLL lock window [1500..3750 MHz] */
	uint32_t vco_mhz = target_mhz << posdiv;
	if (vco_mhz < 1500u || vco_mhz > 3750u) {
		if (posdiv == 1u && (target_mhz << 1) > 3750u) {
			target_mhz = 1850u; /* 3700 MHz VCO inside posdiv=1 */
		} else {
			printf("pwr: %s skip boost (vco %u MHz out of posdiv=%u range)\n",
			    name, vco_mhz, posdiv);
			return;
		}
	}
	if ((vs0 & 0x7fu) < target_vsram_sel) {
		if (dfp_pmic_set_vosel(vsram_reg, target_vsram_sel) != 0) {
			return;
		}
	}
	if ((vp0 & 0x7fu) < target_vproc_sel) {
		if (dfp_pmic_set_vosel(vproc_reg, target_vproc_sel) != 0) {
			return;
		}
	}
	/* Ramp smoothly in ~100 MHz steps using PCW_CHG (bit 31) */
	uint32_t step_mhz = cur_mhz;
	while (step_mhz < target_mhz) {
		step_mhz += 100u;
		if (step_mhz > target_mhz) {
			step_mhz = target_mhz;
		}
		uint32_t pcw = dfp_pll_calc_pcw(step_mhz, posdiv);
		dfp_w32(dfp_apmixed, con1_off, 0x80000000u | (posdiv << 24) | pcw);
		dfp_udelay(30);
	}
	printf("pwr: %s boosted -> %u MHz (Vproc=%u mV Vsram=%u mV)\n",
	    name, dfp_pll_read_mhz(con1_off),
	    dfp_sel_to_mv(target_vproc_sel), dfp_sel_to_mv(target_vsram_sel));
}

/* ==================== 3. MT6768 I2C6 v2 PIO -> SYV690 Charger ==================== */

static void
dfp_i2c6_init(void)
{
	/* Ungate topckgen i2c_sel (CLK_CFG_6 @ 0xa0: bit 7 PDN, update bit 24) */
	dfp_w32(dfp_topck, 0xA8, 0x80u);        /* CLK_CFG_6_CLR: clear i2c_sel PDN */
	dfp_w32(dfp_topck, 0x04, 1u << 24);     /* CLK_CFG_UPDATE: i2c_sel */
	/* Ungate infracfg_ao ifr_i2c6 (MODULE_SW_CG_3_CLR @ 0xc4, bit 6) */
	dfp_w32(dfp_infra, 0xC4, 1u << 6);
	dfp_udelay(20);

	/* Preserve LK's I2C6 TIMING / IO_CONFIG / EXT_CONF if already configured */
	uint16_t timing = dfp_i2c_r16(I2C_TIMING);
	uint16_t iocfg  = dfp_i2c_r16(I2C_IO_CONFIG);
	uint16_t extc   = dfp_i2c_r16(I2C_EXT_CONF);
	if (timing == 0) {
		dfp_i2c_w16(I2C_TIMING, 0x1020u);
	}
	if (iocfg == 0) {
		dfp_i2c_w16(I2C_IO_CONFIG, 0x0003u);
	}
	if (extc == 0) {
		dfp_i2c_w16(I2C_EXT_CONF, 0x1800u);
	}
	dfp_i2c_w16(I2C_HS, 0);
	dfp_i2c_w16(I2C_INTR_MASK, 0);
	dfp_i2c_w16(I2C_INTR_STAT, 0x01ffu);
	dfp_i2c_w16(I2C_FIFO_ADDR_CLR, 1u);
	printf("pwr: i2c6 init timing=0x%x iocfg=0x%x ext=0x%x cg3=0x%x gpiom11=0x%x\n",
	    timing, iocfg, extc, dfp_r32(dfp_infra, 0xC0),
	    dfp_gpio ? dfp_r32(dfp_gpio, 0x3B0) : 0);
}

static void
dfp_i2c6_reset(void)
{
	dfp_i2c_w16(I2C_SOFTRESET, 0x0001u);
	dfp_udelay(10);
	dfp_i2c_w16(I2C_SOFTRESET, 0x0000u);
	dfp_i2c_w16(I2C_FIFO_ADDR_CLR, 1u);
	dfp_i2c_w16(I2C_INTR_STAT, 0x01ffu);
}

static int
dfp_i2c6_wait(uint16_t *out_stat)
{
	for (int i = 0; i < 2000; i++) {
		uint16_t st = dfp_i2c_r16(I2C_INTR_STAT);
		if (st & 0x0007u) {
			dfp_i2c_w16(I2C_INTR_STAT, st);
			if (out_stat) *out_stat = st;
			if (st & 0x0006u) {
				return -2; /* ACKERR / HS_NACKERR */
			}
			return 0;
		}
		dfp_udelay(5);
	}
	if (out_stat) *out_stat = dfp_i2c_r16(I2C_INTR_STAT);
	return -1; /* timeout */
}

static int
dfp_i2c6_read_reg(uint8_t addr7, uint8_t reg, uint8_t *val)
{
	if (!dfp_i2c6 || !val) {
		return -1;
	}
	uint16_t st = 0;
	dfp_i2c_w16(I2C_INTR_MASK, 0);
	dfp_i2c_w16(I2C_INTR_STAT, 0x01ffu);
	dfp_i2c_w16(I2C_FIFO_ADDR_CLR, 1u);
	dfp_i2c_w16(I2C_SLAVE_ADDR, (uint16_t)(addr7 << 1));
	dfp_i2c_w16(I2C_CONTROL, I2C_CTRL_RS | I2C_CTRL_CLK_EXT_EN |
	    I2C_CTRL_DIR_CHANGE | I2C_CTRL_ACKERR_DET | I2C_CTRL_LEN_CHANGE);
	dfp_i2c_w16(I2C_TRANSFER_LEN, 1u);
	dfp_i2c_w16(I2C_TRANSFER_LEN_AUX, 1u);
	dfp_i2c_w16(I2C_TRANSAC_LEN, 2u);
	dfp_i2c_w16(I2C_DELAY_LEN, 2u);
	dfp_i2c_w8(I2C_DATA_PORT, reg);
	dfp_i2c_w16(I2C_START, 1u);
	int rc = dfp_i2c6_wait(&st);
	if (rc != 0) {
		dfp_i2c6_reset();
		return rc;
	}
	*val = dfp_i2c_r8(I2C_DATA_PORT);
	return 0;
}

static int
dfp_i2c6_write_reg(uint8_t addr7, uint8_t reg, uint8_t val)
{
	if (!dfp_i2c6) {
		return -1;
	}
	uint16_t st = 0;
	dfp_i2c_w16(I2C_INTR_MASK, 0);
	dfp_i2c_w16(I2C_INTR_STAT, 0x01ffu);
	dfp_i2c_w16(I2C_FIFO_ADDR_CLR, 1u);
	dfp_i2c_w16(I2C_SLAVE_ADDR, (uint16_t)(addr7 << 1));
	dfp_i2c_w16(I2C_CONTROL, I2C_CTRL_CLK_EXT_EN | I2C_CTRL_ACKERR_DET);
	dfp_i2c_w16(I2C_TRANSFER_LEN, 2u);
	dfp_i2c_w16(I2C_TRANSAC_LEN, 1u);
	dfp_i2c_w16(I2C_DELAY_LEN, 2u);
	dfp_i2c_w8(I2C_DATA_PORT, reg);
	dfp_i2c_w8(I2C_DATA_PORT, val);
	dfp_i2c_w16(I2C_START, 1u);
	int rc = dfp_i2c6_wait(&st);
	if (rc != 0) {
		dfp_i2c6_reset();
		return rc;
	}
	return 0;
}

static int
dfp_syv690_update_bits(uint8_t reg, uint8_t mask, uint8_t val)
{
	uint8_t cur = 0;
	int rc = dfp_i2c6_read_reg(SYV690_ADDR, reg, &cur);
	if (rc != 0) {
		return rc;
	}
	uint8_t next = (uint8_t)((cur & ~mask) | (val & mask));
	if (next == cur) {
		return 0;
	}
	return dfp_i2c6_write_reg(SYV690_ADDR, reg, next);
}

/* Piecewise Li-ion OCV/load curve for Redmi 12 5000 mAh 4.40V cell (3400..4340 mV) */
static uint32_t
dfp_mv_to_pct(uint32_t mv, int charging)
{
	/* Compensate slight IR drop when charging (~80 mV) so % doesn't jump wildly */
	uint32_t eff = (charging && mv > 3600u) ? (mv - 70u) : mv;
	static const uint16_t tbl_mv[11] = {
		3400, 3620, 3710, 3760, 3800, 3840, 3900, 3980, 4080, 4190, 4320
	};
	if (eff <= tbl_mv[0]) return 1u;
	if (eff >= tbl_mv[10]) return 100u;
	for (int i = 0; i < 10; i++) {
		if (eff >= tbl_mv[i] && eff <= tbl_mv[i + 1]) {
			uint32_t span = (uint32_t)(tbl_mv[i + 1] - tbl_mv[i]);
			uint32_t frac = ((eff - tbl_mv[i]) * 10u) / (span ? span : 1u);
			uint32_t pct = (uint32_t)i * 10u + frac;
			return pct < 1u ? 1u : (pct > 100u ? 100u : pct);
		}
	}
	return 50u;
}

static int dfp_prev_pg = -1;
static uint32_t dfp_no_usb_ticks = 0;

static uint8_t
dfp_pick_iinlim(uint8_t r0b, uint8_t *out_ichg)
{
	uint32_t vbus_stat = (r0b >> 5) & 7u;
	uint8_t iinlim = 0x08u; /* 100 + 8*50 = 500 mA (USB 2.0 SDP spec max) */
	uint8_t ichg   = 0x08u; /* 8 * 64 = 512 mA */
	if (dfu_configured) {
		/* Connected to PC USB host: ALWAYS hard-cap at 500 mA to prevent Windows USB power surge */
	} else if (vbus_stat == 3u || vbus_stat == 4u) {
		/* Hardware BC1.2 D+/D- shorted = wall charger DCP / HVDCP */
		iinlim = 0x26u; /* 100 + 38*50 = 2000 mA */
		ichg   = 0x1Cu; /* 28 * 64 = 1792 mA */
	} else if (vbus_stat == 2u || vbus_stat == 6u ||
	           ((r0b & 0x04u) && dfp_no_usb_ticks >= 4u)) {
		/* Wall adapter / CDP / dumb 5V USB-C brick (no PC USB enumeration for >= 20s) */
		iinlim = 0x1Cu; /* 100 + 28*50 = 1500 mA */
		ichg   = 0x18u; /* 24 * 64 = 1536 mA */
	}
	if (out_ichg) *out_ichg = ichg;
	return iinlim;
}

static int
dfp_syv690_configure(uint8_t r0b)
{
	uint8_t ichg = 0x08u;
	uint8_t iinlim = dfp_pick_iinlim(r0b, &ichg);
	/* REG00: EN_HIZ=0, EN_ILIM=0 (use SW IINLIM), IINLIM = 500 / 1500 / 2000 mA */
	if (dfp_i2c6_write_reg(SYV690_ADDR, 0x00, iinlim) != 0) {
		return -1;
	}
	/* REG02: CONV_START=1, CONV_RATE=1 when VBUS good; one-shot CONV_START=1 on battery */
	(void)dfp_syv690_update_bits(0x02, 0xC0u, (r0b & 0x04u) ? 0xC0u : 0x80u);
	/* REG03: WD_RST=1 (bit 6), OTG_CONFIG=0 (bit 5), CHG_CONFIG=1 (bit 4) */
	(void)dfp_syv690_update_bits(0x03, 0x70u, 0x50u);
	/* REG04: ICHG (512 mA on PC USB, 1536-1792 mA on wall charger) */
	(void)dfp_syv690_update_bits(0x04, 0x7Fu, ichg);
	/* REG06 (VREG): NEVER write above LK's stock battery ceiling! Leave untouched. */
	/* REG07: WATCHDOG[5:4] = 01 (40s safety watchdog; kicked every 5s by dfp_thread) */
	(void)dfp_syv690_update_bits(0x07, 0x30u, 0x10u);
	/* REG0D: FORCE_VINDPM=1 (bit 7), VINDPM=0x12 (2600 + 18*100 = 4400 mV, tolerant of PC USB droop) */
	(void)dfp_i2c6_write_reg(SYV690_ADDR, 0x0D, 0x92u);
	return 0;
}

static void
dfp_syv690_poll(int log_now)
{
	uint8_t r00 = 0, r03 = 0, r0b = 0, r0c = 0, r0e = 0, r11 = 0, r12 = 0;

	if (dfp_i2c6_read_reg(SYV690_ADDR, 0x0B, &r0b) != 0) return;
	if (dfp_i2c6_read_reg(SYV690_ADDR, 0x00, &r00) != 0) return;

	int pg = (r0b & 0x04u) ? 1 : 0;
	/* If cable was unplugged (PG_STAT == 0), clear stale dfu_configured flag & timer */
	if (!pg) {
		dfu_configured = 0;
		dfp_no_usb_ticks = 0;
	} else {
		if (dfp_prev_pg == 0) {
			/* Fresh cable plug-in: trigger BC1.2 D+/D- charger detection (REG02 bit 0) */
			dfp_no_usb_ticks = 0;
			(void)dfp_syv690_update_bits(0x02, 0x01u, 0x01u);
			IOSleep(400);
			(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x0B, &r0b);
			pg = (r0b & 0x04u) ? 1 : 0;
			log_now = 1;
		}
		if (dfu_configured) {
			dfp_no_usb_ticks = 0;
		} else if (dfp_no_usb_ticks < 100u) {
			dfp_no_usb_ticks++;
		}
	}
	dfp_prev_pg = pg;

	/* Re-apply dynamic PC USB (500 mA) vs Wall Charger (1500-2000 mA) current limit & kick WDT */
	uint8_t want_ichg = 0x08u;
	uint8_t want_iinlim = dfp_pick_iinlim(r0b, &want_ichg);
	if ((r00 & 0x80u) || (r00 & 0x3fu) != want_iinlim) {
		(void)dfp_syv690_configure(r0b);
		(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x00, &r00);
		log_now = 1;
	} else {
		/* Kick WD_RST (bit 6) and keep CHG_CONFIG=1 (bit 4) */
		(void)dfp_syv690_update_bits(0x03, 0x70u, 0x50u);
		/* Trigger ADC: continuous 1s when VBUS present; one-shot CONV_START on battery! */
		(void)dfp_syv690_update_bits(0x02, 0xC0u, pg ? 0xC0u : 0x80u);
	}

	(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x0C, &r0c);
	(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x0E, &r0e);
	if ((r0e & 0x7fu) == 0u) {
		/* ADC conversion not latched yet: pulse one-shot CONV_START and wait 120ms */
		(void)dfp_syv690_update_bits(0x02, 0xC0u, 0x80u);
		IOSleep(120);
		(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x0E, &r0e);
	}
	(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x11, &r11);
	(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x12, &r12);
	(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x03, &r03);

	uint32_t vbat_raw = (uint32_t)(r0e & 0x7fu);
	uint32_t vbat_mv = vbat_raw ? (2304u + vbat_raw * 20u) : (df_batt_valid ? df_batt_mv : 3700u);
	uint32_t vbus_mv = (r11 & 0x80u) ? (2600u + (uint32_t)(r11 & 0x7fu) * 100u) : 0u;
	int32_t  ichg_ma = (int32_t)(r12 & 0x7fu) * 50;
	uint32_t chrg_stat = (r0b >> 3) & 3u; /* 0=not, 1=pre, 2=fast, 3=done */
	int charging = (chrg_stat == 1u || chrg_stat == 2u) ? 1 : 0;
	int full = (chrg_stat == 3u) ? 1 : 0;
	uint32_t pct = full ? 100u : (vbat_raw ? dfp_mv_to_pct(vbat_mv, charging) : (df_batt_valid ? df_batt_pct : 50u));

	/* Simple EMA smoothing on battery % after first valid reading */
	if (df_batt_valid && !full) {
		int32_t diff = (int32_t)pct - (int32_t)df_batt_pct;
		if (diff > 2) pct = df_batt_pct + 2;
		else if (diff < -2) pct = df_batt_pct - 2;
	}

	df_chg_reg0b = r0b;
	df_batt_mv = vbat_mv;
	df_vbus_mv = vbus_mv;
	df_ichg_ma = charging ? ichg_ma : -350;
	df_batt_charging = charging;
	df_batt_ext_conn = pg || (vbus_mv >= 4200u);
	df_batt_full = full;
	df_batt_pct = pct;
	df_batt_valid = 1;

	if (log_now) {
		static const char *const st_names[4] = { "idle", "prechg", "fastchg", "done" };
		printf("chg: %u%% vbat=%u mV vbus=%u mV ichg=%d mA stat=%s pg=%d r0b=0x%02x r0c=0x%02x r00=0x%02x r03=0x%02x\n",
		    pct, vbat_mv, vbus_mv, ichg_ma, st_names[chrg_stat], pg, r0b, r0c, r00, r03);
	}
}

static void
dfp_thread(void *arg __unused, int wait __unused)
{
	IOSleep(1500);
	dfp_map_hw();

	/* 1. Probe MT6358 PMIC via PWRAP */
	uint16_t cid = 0;
	if (dfp_pmic_read(MT6358_SWCID, &cid) == 0 && (cid >> 8) == 0x58u) {
		dfp_pmic_ok = 1;
		printf("pwr: MT6358 PMIC UP (SWCID=0x%04x)\n", cid);
		/* Safely step A55 -> 1700 MHz (0.975V/1.075V) and A75 -> 2000 MHz (1.087V/1.150V)
		 * ONLY within their current posdiv band (zero PLL glitch risk). */
		dfp_boost_cpu_cluster("A55", PLL_ARMLL_CON1,
		    MT6358_VPROC11_VOSEL, MT6358_VSRAM_P11_VOSEL, 1700u, 76u, 92u);
		dfp_boost_cpu_cluster("A75", PLL_ARMBL_CON1,
		    MT6358_VPROC12_VOSEL, MT6358_VSRAM_P12_VOSEL, 2000u, 94u, 104u);
	} else {
		printf("pwr: MT6358 PMIC probe failed (SWCID=0x%04x)\n", cid);
	}
	printf("pwr: clocks A55=%u MHz A75=%u MHz CCI=%u MHz MFG=%u MHz\n",
	    dfp_pll_read_mhz(PLL_ARMLL_CON1), dfp_pll_read_mhz(PLL_ARMBL_CON1),
	    dfp_pll_read_mhz(PLL_CCI_CON1), dfp_pll_read_mhz(PLL_MFG_CON1));

	/* Auto-arm Mali-G52 GPU immediately after PMIC boost so it is live before backboardd starts */
	{
		extern volatile int df_mali_auto_arm;
		if (df_mali_auto_arm == 0) {
			df_mali_auto_arm = 1;
		}
	}

	/* 2. Probe SYV690 charger on I2C6 @ 0x6a */
	dfp_i2c6_init();
	uint8_t r14 = 0, r06 = 0, r0b = 0;
	if (dfp_i2c6_read_reg(SYV690_ADDR, 0x14, &r14) == 0) {
		(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x06, &r06);
		(void)dfp_i2c6_read_reg(SYV690_ADDR, 0x0B, &r0b);
		dfp_chg_ok = 1;
		printf("chg: SYV690 detected @ i2c6 0x6a (REG14=0x%02x PN=%u REV=%u VREG=%u mV r0b=0x%02x usb=%d)\n",
		    r14, (r14 >> 3) & 7u, r14 & 3u, 3840u + (uint32_t)(r06 >> 2) * 16u, r0b, dfu_configured);
		(void)dfp_syv690_configure(r0b);
		IOSleep(1200); /* allow first 1s ADC conversion to finish */
		dfp_syv690_poll(1);
	} else {
		printf("chg: SYV690 @ i2c6 0x6a did not ACK (dbg=0x%x fifo=0x%x)\n",
		    dfp_i2c_r16(I2C_DEBUGSTAT), dfp_i2c_r16(I2C_FIFO_STAT));
	}

	/* 3. Periodic watchdog kick + live PC/wall current adaptation (every 5s) */
	uint32_t ticks = 0;
	for (;;) {
		IOSleep(5000);
		ticks++;
		if (dfp_chg_ok) {
			/* Log every 60s (or first 3 ticks) to keep COM6 clean */
			dfp_syv690_poll((ticks <= 3) || ((ticks % 12) == 0));
		}
	}
}

void df_power_start(void);
void
df_power_start(void)
{
	void *th = 0;
	if (kernel_thread_start(dfp_thread, 0, &th) == 0 && th) {
		thread_deallocate(th);
	}
}
