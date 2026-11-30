/*
 * DarwinFire: Mali GPU bring-up, phase 1 (power on + probe) for the Redmi 12 "fire" (MT6768).
 * Appended to osfmk/arm64/amcc_rorgn_common.c by fix-xcode16.sh, after df_touch.c.
 * Run on demand only (COM6 Ctrl-P -> df_touch thread -> df_mali_probe()) so a bus hang while the
 * GPU is unclocked can never break the normal boot.
 *
 * Sequence from the MT6768 vendor kernel (drivers/clk/mediatek/clk-mt6768-pg.c / clk-mt6768.c):
 *   topckgen mfg_sel = syspll_d3 (CLK_CFG_1[1:0] = 2, PDN bit 7 clear, update bit 4)
 *   SPM POWERON_CONFIG_EN = 0xB16 << 16 | 1
 *   MFG_ASYNC (0x334) on -> MFG (0x338) on -> MFG SRAM_PDN off -> bus protect release
 *   -> MFG_CORE0 (0x34C) on + SRAM -> MFG_CORE1 (0x310) on + SRAM -> mfgcfg MFG_CG_CLR = 1
 * then Mali registers (kbase map): GPU_ID, features, soft reset, L2/tiler/shader power-up.
 */

#define DFM_TOPCK_PA    0x10000000ULL
#define DFM_INFRA_PA    0x10001000ULL
#define DFM_SPM_PA      0x10006000ULL
#define DFM_SYSIRQ_PA   0x0C53A000ULL   /* mtk-sysirq INT_POL_CTL @ +0x650 (dtb.img) */
#define DFM_MFGCFG_PA   0x13000000ULL
#define DFM_GPU_PA      0x13040000ULL

#define DFM_JOB_SPI     276u            /* /mali@13040000 JOB IRQ (active-low level) */
#define DFM_JOB_INTID   (32u + DFM_JOB_SPI)

extern int df_power_boost_gpu(void);
extern uint32_t df_power_get_gpu_mhz(void);
extern void df_gicd_enable_spi(uint32_t intid);
extern void df_gicd_disable_spi(uint32_t intid);
extern int thread_wakeup_prim(void *event, int one_thread, int result);
extern int assert_wait_timeout(void *event, int interruptible, uint32_t interval, uint32_t scale_factor);
extern int thread_block(void *continuation);

#define SPM_PWR_STATUS      0x180
#define SPM_PWR_STATUS_2ND  0x184
#define SPM_MFG_CORE1_CON   0x310
#define SPM_MFG_ASYNC_CON   0x334
#define SPM_MFG_CON         0x338
#define SPM_MFG_CORE0_CON   0x34C

#define PWR_RST_B    (1u << 0)
#define PWR_ISO      (1u << 1)
#define PWR_ON       (1u << 2)
#define PWR_ON_2ND   (1u << 3)
#define PWR_CLK_DIS  (1u << 4)
#define SRAM_PDN     (1u << 8)
#define SRAM_ACK     (1u << 12)

#define GPU_ID            0x000
#define GPU_L2_FEATURES   0x004
#define GPU_CORE_FEATURES 0x008
#define GPU_TILER_FEAT    0x00C
#define GPU_MEM_FEATURES  0x010
#define GPU_MMU_FEATURES  0x014
#define GPU_AS_PRESENT    0x018
#define GPU_JS_PRESENT    0x01C
#define GPU_IRQ_RAWSTAT   0x020
#define GPU_IRQ_CLEAR     0x024
#define GPU_IRQ_MASK      0x028
#define GPU_COMMAND       0x030
#define GPU_STATUS        0x034
#define SHADER_PRESENT_LO 0x100
#define TILER_PRESENT_LO  0x110
#define L2_PRESENT_LO     0x120
#define SHADER_READY_LO   0x140
#define TILER_READY_LO    0x150
#define L2_READY_LO       0x160
#define SHADER_PWRON_LO   0x180
#define TILER_PWRON_LO    0x190
#define L2_PWRON_LO       0x1A0
#define RESET_COMPLETED   (1u << 8)

static volatile uint32_t *dfm_topck, *dfm_infra, *dfm_spm, *dfm_sysirq, *dfm_mfgcfg, *dfm_gpu;
static int dfm_powered;
static int dfm_as0_inited;          /* 1 once AS0 + static G2/MMIO/FB/wallpaper page tables are built */
static uint32_t dfm_gpu_id;
static int dfm_irq_enabled;
static volatile uint32_t dfm_irq_raw;
static volatile uint32_t dfm_irq_cnt;
static volatile uint32_t dfm_irq_spurious;

static inline uint32_t dfm_r(volatile uint32_t *b, unsigned off) {
	uint32_t v = b[off >> 2];
	__asm__ volatile ("dsb sy" ::: "memory");
	return v;
}
static inline void dfm_w(volatile uint32_t *b, unsigned off, uint32_t v) {
	__asm__ volatile ("dsb sy" ::: "memory");
	b[off >> 2] = v;
	__asm__ volatile ("dsb sy" ::: "memory");
}

static void
dfm_udelay(unsigned us)
{
	uint64_t frq = 0, t0 = 0, cur = 0;
	__asm__ volatile ("mrs %0, CNTFRQ_EL0" : "=r"(frq));
	__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(t0));
	uint64_t ticks = (frq / 1000000ULL) * (uint64_t)us + 1;
	do {
		__asm__ volatile ("mrs %0, CNTVCT_EL0" : "=r"(cur));
	} while ((cur - t0) < ticks);
}

/* wait until (reg & mask) == want, up to ~timeout_us; returns 0 on success */
static int
dfm_wait(volatile uint32_t *b, unsigned off, uint32_t mask, uint32_t want, unsigned timeout_us)
{
	for (unsigned i = 0; i < timeout_us; i += 10) {
		if ((dfm_r(b, off) & mask) == want) {
			return 0;
		}
		dfm_udelay(10);
	}
	return -1;
}

static int
dfm_mtcmos_on(const char *name, unsigned con, uint32_t sta, int sram)
{
	if ((dfm_r(dfm_spm, SPM_PWR_STATUS) & sta) && (dfm_r(dfm_spm, SPM_PWR_STATUS_2ND) & sta) &&
	    (dfm_r(dfm_spm, con) & PWR_RST_B)) {
		printf("mali: %s already on (con=0x%x)\n", name, dfm_r(dfm_spm, con));
		return 0;
	}
	dfm_w(dfm_spm, con, dfm_r(dfm_spm, con) | PWR_ON);
	dfm_w(dfm_spm, con, dfm_r(dfm_spm, con) | PWR_ON_2ND);
	int e1 = dfm_wait(dfm_spm, SPM_PWR_STATUS, sta, sta, 20000);
	int e2 = dfm_wait(dfm_spm, SPM_PWR_STATUS_2ND, sta, sta, 20000);
	dfm_w(dfm_spm, con, dfm_r(dfm_spm, con) & ~PWR_CLK_DIS);
	dfm_w(dfm_spm, con, dfm_r(dfm_spm, con) & ~PWR_ISO);
	dfm_w(dfm_spm, con, dfm_r(dfm_spm, con) | PWR_RST_B);
	int e3 = 0;
	if (sram) {
		dfm_w(dfm_spm, con, dfm_r(dfm_spm, con) & ~SRAM_PDN);
		e3 = dfm_wait(dfm_spm, con, SRAM_ACK, 0, 20000);
	}
	printf("mali: %s on con=0x%x sta=%d sta2=%d sram=%d\n", name, dfm_r(dfm_spm, con), e1, e2, e3);
	return (e1 || e2 || e3) ? -1 : 0;
}

static int
dfm_power_on(void)
{
	if (!dfm_topck) {
		dfm_topck = (volatile uint32_t *)ml_io_map(DFM_TOPCK_PA, 0x1000);
		dfm_infra = (volatile uint32_t *)ml_io_map(DFM_INFRA_PA, 0x1000);
		dfm_spm = (volatile uint32_t *)ml_io_map(DFM_SPM_PA, 0x1000);
		dfm_sysirq = (volatile uint32_t *)ml_io_map(DFM_SYSIRQ_PA, 0x1000);
		dfm_mfgcfg = (volatile uint32_t *)ml_io_map(DFM_MFGCFG_PA, 0x1000);
		dfm_gpu = (volatile uint32_t *)ml_io_map(DFM_GPU_PA, 0x4000);
	}
	if (!dfm_topck || !dfm_infra || !dfm_spm || !dfm_mfgcfg || !dfm_gpu) {
		printf("mali: io map failed\n");
		return -1;
	}
	/* GPU clock: try full 850 MHz MFGPLL (with MT6358 Vgpu/Vsram verification);
	 * fall back to syspll_d3 (~364 MHz) if PMIC/PLL boost was unavailable. */
	uint32_t cfg1 = dfm_r(dfm_topck, 0x50);
	if (df_power_boost_gpu() != 0) {
		dfm_w(dfm_topck, 0x58, 0x83);           /* CLK_CFG_1_CLR: mux[1:0] + PDN bit 7 */
		dfm_w(dfm_topck, 0x54, 0x02);           /* CLK_CFG_1_SET: syspll_d3 */
		dfm_w(dfm_topck, 0x04, 1u << 4);        /* CLK_CFG_UPDATE: mfg_sel */
	}
	printf("mali: mfg_sel cfg1 0x%x -> 0x%x (%u MHz)\n", cfg1, dfm_r(dfm_topck, 0x50),
	    df_power_get_gpu_mhz());

	dfm_w(dfm_spm, 0x000, (0xB16u << 16) | 1u);   /* POWERON_CONFIG_EN */
	printf("mali: spm pwr_status 0x%x/0x%x\n", dfm_r(dfm_spm, SPM_PWR_STATUS),
	    dfm_r(dfm_spm, SPM_PWR_STATUS_2ND));

	int err = 0;
	err |= dfm_mtcmos_on("MFG_ASYNC", SPM_MFG_ASYNC_CON, 1u << 14, 0);
	err |= dfm_mtcmos_on("MFG", SPM_MFG_CON, 1u << 11, 1);
	/* release MFG bus protect (step2 then step1), INFRA_TOPAXI_PROTECTEN_CLR */
	dfm_w(dfm_infra, 0x2A4, (1u << 21) | (1u << 22));
	dfm_w(dfm_infra, 0x2A4, (1u << 25));
	printf("mali: bus protect sta1 0x%x\n", dfm_r(dfm_infra, 0x228));
	err |= dfm_mtcmos_on("MFG_CORE0", SPM_MFG_CORE0_CON, 1u << 12, 1);
	err |= dfm_mtcmos_on("MFG_CORE1", SPM_MFG_CORE1_CON, 1u << 13, 1);

	dfm_w(dfm_mfgcfg, 0x008, 0x1);          /* MFG_CG_CLR: bg3d clock on */
	printf("mali: mfg_cg_con 0x%x\n", dfm_r(dfm_mfgcfg, 0x000));
	return err;
}

/* Called from the df_touch thread on COM6 Ctrl-P. */
void df_mali_probe(void);
void
df_mali_probe(void)
{
	printf("mali: === probe start ===\n");
	if (!dfm_powered) {
		int e = dfm_power_on();
		dfm_powered = 1;
		if (e) {
			printf("mali: power sequence reported errors, probing GPU anyway\n");
		}
	}
	uint32_t id = dfm_r(dfm_gpu, GPU_ID);
	dfm_gpu_id = id;
	printf("mali: GPU_ID 0x%08x (arch %u.%u prod 0x%x rev r%up%u)\n", id,
	    id >> 28, (id >> 24) & 0xf, id >> 16, (id >> 12) & 0xf, (id >> 4) & 0xf);
	printf("mali: L2_FEAT 0x%x CORE_FEAT 0x%x TILER_FEAT 0x%x MEM_FEAT 0x%x MMU_FEAT 0x%x\n",
	    dfm_r(dfm_gpu, GPU_L2_FEATURES), dfm_r(dfm_gpu, GPU_CORE_FEATURES),
	    dfm_r(dfm_gpu, GPU_TILER_FEAT), dfm_r(dfm_gpu, GPU_MEM_FEATURES),
	    dfm_r(dfm_gpu, GPU_MMU_FEATURES));
	uint32_t shaders = dfm_r(dfm_gpu, SHADER_PRESENT_LO);
	uint32_t tilers = dfm_r(dfm_gpu, TILER_PRESENT_LO);
	uint32_t l2 = dfm_r(dfm_gpu, L2_PRESENT_LO);
	printf("mali: AS_PRESENT 0x%x JS_PRESENT 0x%x SHADER 0x%x TILER 0x%x L2 0x%x\n",
	    dfm_r(dfm_gpu, GPU_AS_PRESENT), dfm_r(dfm_gpu, GPU_JS_PRESENT), shaders, tilers, l2);
	if (id == 0 || id == 0xffffffffu) {
		printf("mali: GPU not responding, stop\n");
		return;
	}

	/* soft reset */
	dfm_as0_inited = 0;
	dfm_w(dfm_gpu, GPU_IRQ_MASK, 0);
	dfm_w(dfm_gpu, GPU_IRQ_CLEAR, 0xffffffffu);
	dfm_w(dfm_gpu, GPU_COMMAND, 1);         /* SOFT_RESET */
	int r = dfm_wait(dfm_gpu, GPU_IRQ_RAWSTAT, RESET_COMPLETED, RESET_COMPLETED, 100000);
	printf("mali: soft reset %s rawstat 0x%x status 0x%x\n", r ? "TIMEOUT" : "ok",
	    dfm_r(dfm_gpu, GPU_IRQ_RAWSTAT), dfm_r(dfm_gpu, GPU_STATUS));
	dfm_w(dfm_gpu, GPU_IRQ_CLEAR, 0xffffffffu);

	/* power up L2 -> tiler -> shader cores */
	dfm_w(dfm_gpu, L2_PWRON_LO, l2);
	int e1 = dfm_wait(dfm_gpu, L2_READY_LO, l2, l2, 100000);
	dfm_w(dfm_gpu, TILER_PWRON_LO, tilers);
	int e2 = dfm_wait(dfm_gpu, TILER_READY_LO, tilers, tilers, 100000);
	dfm_w(dfm_gpu, SHADER_PWRON_LO, shaders);
	int e3 = dfm_wait(dfm_gpu, SHADER_READY_LO, shaders, shaders, 100000);
	printf("mali: READY L2 0x%x(%s) TILER 0x%x(%s) SHADER 0x%x(%s)\n",
	    dfm_r(dfm_gpu, L2_READY_LO), e1 ? "timeout" : "ok",
	    dfm_r(dfm_gpu, TILER_READY_LO), e2 ? "timeout" : "ok",
	    dfm_r(dfm_gpu, SHADER_READY_LO), e3 ? "timeout" : "ok");
	printf("mali: === probe done (%s) ===\n", (e1 || e2 || e3) ? "partial" : "GPU UP");
	if (!(e1 || e2 || e3)) {
		extern void df_mali_hello(void);
		df_mali_hello();
	}
}

/* ---------------- Phase 2: MMU AS0 + job manager hello world ---------------- */
/*
 * Mali-G52 has the AArch64 MMU (HW_FEATURE_AARCH64_MMU): standard ARMv8 stage-1 4K tables,
 * as Mesa panfrost_mmu.c uses (io-pgtable ARM_64_LPAE_S1). VA 35 bits -> walk starts at L1.
 * Identity map (GPU VA == PA) with 2 MB L2 blocks. All GPU memory attributes non-cacheable
 * (AS_MEMATTR 0x4C), so the CPU cleans its caches before a job and invalidates after.
 */
#define MMU_IRQ_RAWSTAT   0x2000
#define MMU_IRQ_CLEAR     0x2004
#define AS0               0x2400
#define AS_TRANSTAB_LO    0x00
#define AS_TRANSTAB_HI    0x04
#define AS_MEMATTR_LO     0x08
#define AS_MEMATTR_HI     0x0C
#define AS_COMMAND        0x18
#define AS_FAULTSTATUS    0x1C
#define AS_FAULTADDR_LO   0x20
#define AS_FAULTADDR_HI   0x24
#define AS_STATUS         0x28
#define AS_TRANSCFG_LO    0x30
#define AS_TRANSCFG_HI    0x34
#define JOB_IRQ_RAWSTAT   0x1000
#define JOB_IRQ_CLEAR     0x1004
#define JOB_IRQ_MASK      0x1008
#define JS1               (0x1800 + 1 * 0x80)
#define JS_HEAD_LO        0x00
#define JS_HEAD_HI        0x04
#define JS_STATUS         0x24
#define JS_HEAD_NEXT_LO   0x40
#define JS_HEAD_NEXT_HI   0x44
#define JS_AFFINITY_NEXT_LO 0x50
#define JS_AFFINITY_NEXT_HI 0x54
#define JS_CONFIG_NEXT    0x58
#define JS_COMMAND_NEXT   0x60

extern vm_offset_t ml_vtophys(vm_offset_t);
extern uint64_t mach_absolute_time(void);

/* one 16 KB kernel page, physically contiguous: L1 | L2 A | L2 B | jobs + results */
static uint8_t dfm_mem[0x8000] __attribute__((aligned(0x4000)));
static uint8_t dfm_heap[0x40000] __attribute__((aligned(0x1000)));   /* tiler heap */

static void
dfm_clean(const void *p, uint64_t len)
{
	uintptr_t a = (uintptr_t)p & ~63UL, e = (uintptr_t)p + len;
	for (; a < e; a += 64) {
		__asm__ volatile ("dc civac, %0" :: "r"(a) : "memory");
	}
	__asm__ volatile ("dsb sy" ::: "memory");
}

static int
dfm_as_cmd(uint32_t cmd)
{
	dfm_w(dfm_gpu, AS0 + AS_COMMAND, cmd);
	return dfm_wait(dfm_gpu, AS0 + AS_STATUS, 1, 0, 100000);   /* AS_ACTIVE clear */
}

static void
dfm_map_gb(uint64_t *l1, uint64_t *l2, uint64_t l2_pa, uint64_t pa_any)
{
	uint64_t gb = pa_any >> 30;
	l1[gb] = l2_pa | 3;                              /* table descriptor */
	for (uint64_t i = 0; i < 512; i++) {
		uint64_t pa = (gb << 30) | (i << 21);
		/* block: valid, AttrIdx 0, AP[1]=1 (EL0 RW), AF, nG */
		l2[i] = pa | 1 | (1ULL << 6) | (1ULL << 10) | (1ULL << 11);
	}
}

void df_mali_hello(void);
void
df_mali_hello(void)
{
	uint64_t base_pa = ml_vtophys((vm_offset_t)dfm_mem);
	uint64_t *l1 = (uint64_t *)(dfm_mem + 0x0000);
	uint64_t *l2a = (uint64_t *)(dfm_mem + 0x1000);
	uint64_t *l2b = (uint64_t *)(dfm_mem + 0x2000);
	uint8_t *jobs = dfm_mem + 0x3000;
	volatile uint64_t *result = (volatile uint64_t *)(dfm_mem + 0x3800);
	printf("mali: hello: page va %p pa 0x%llx\n", dfm_mem, base_pa);
	if (!base_pa) {
		return;
	}
	for (unsigned i = 0; i < sizeof(dfm_mem); i++) {
		dfm_mem[i] = 0;
	}
	dfm_map_gb(l1, l2a, base_pa + 0x1000, base_pa);                 /* our page's GB */
	if ((0x7ce6a000ULL >> 30) != (base_pa >> 30)) {
		dfm_map_gb(l1, l2b, base_pa + 0x2000, 0x7ce6a000ULL);   /* framebuffer GB */
	}
	*result = 0x1111111111111111ULL;

	/* WRITE_VALUE job: 32 B header + payload (address, type=Immediate 64, value) */
	uint32_t *h = (uint32_t *)jobs;
	h[4] = (1u << 0) | (2u << 1);       /* +0x10: 64-bit descriptor, job_type WRITE_VALUE=2 */
	h[4] |= (1u << 16);                 /* +0x12: job_index = 1 */
	uint64_t *pl = (uint64_t *)(jobs + 0x20);
	pl[0] = base_pa + 0x3800;           /* address (GPU VA == PA) */
	pl[1] = 7;                          /* type: Immediate 64 */
	pl[2] = 0xCAFEBABE12345678ULL;      /* value */
	dfm_clean(dfm_mem, sizeof(dfm_mem));

	/* AS0: tables, memattr (all non-cacheable), AArch64 4K, 35-bit input addresses */
	uint64_t transcfg = 6ULL /* ADRMODE_AARCH64_4K */ | ((uint64_t)(55 - 35) << 6) /* INA_BITS */ |
	    (1ULL << 24) /* PTW non-cacheable */;
	dfm_w(dfm_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
	dfm_w(dfm_gpu, AS0 + AS_TRANSTAB_LO, (uint32_t)base_pa);
	dfm_w(dfm_gpu, AS0 + AS_TRANSTAB_HI, (uint32_t)(base_pa >> 32));
	dfm_w(dfm_gpu, AS0 + AS_MEMATTR_LO, 0x4C4C4C4Cu);
	dfm_w(dfm_gpu, AS0 + AS_MEMATTR_HI, 0x4C4C4C4Cu);
	dfm_w(dfm_gpu, AS0 + AS_TRANSCFG_LO, (uint32_t)transcfg);
	dfm_w(dfm_gpu, AS0 + AS_TRANSCFG_HI, (uint32_t)(transcfg >> 32));
	int ea = dfm_as_cmd(1 /* UPDATE */);
	printf("mali: AS0 update %s transcfg 0x%llx status 0x%x\n", ea ? "TIMEOUT" : "ok",
	    transcfg, dfm_r(dfm_gpu, AS0 + AS_STATUS));

	/* submit on job slot 1, AS0, flush clean+invalidate at start and end */
	uint64_t t0 = mach_absolute_time();
	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	uint64_t job_va = base_pa + 0x3000;
	dfm_w(dfm_gpu, JS1 + JS_HEAD_NEXT_LO, (uint32_t)job_va);
	dfm_w(dfm_gpu, JS1 + JS_HEAD_NEXT_HI, (uint32_t)(job_va >> 32));
	dfm_w(dfm_gpu, JS1 + JS_AFFINITY_NEXT_LO, 0x3);
	dfm_w(dfm_gpu, JS1 + JS_AFFINITY_NEXT_HI, 0);
	dfm_w(dfm_gpu, JS1 + JS_CONFIG_NEXT, 0u /* AS0 */ | (3u << 8) | (3u << 12) | (8u << 16));
	dfm_w(dfm_gpu, JS1 + JS_COMMAND_NEXT, 1 /* START */);
	uint32_t raw = 0;
	for (int i = 0; i < 20000; i++) {          /* ~200 ms: slot 1 DONE (bit 1) or FAIL (bit 17) */
		raw = dfm_r(dfm_gpu, JOB_IRQ_RAWSTAT);
		if (raw & ((1u << 1) | (1u << 17))) {
			break;
		}
		dfm_udelay(10);
	}
	uint64_t t1 = mach_absolute_time();
	dfm_clean((const void *)result, 64);
	dfm_clean(jobs, 64);
	printf("mali: job raw 0x%x js1 status 0x%x head 0x%x exc 0x%x | result 0x%llx (%s) in %llu ticks\n",
	    raw, dfm_r(dfm_gpu, JS1 + JS_STATUS), dfm_r(dfm_gpu, JS1 + JS_HEAD_LO), h[0],
	    *result, *result == 0xCAFEBABE12345678ULL ? "GPU WROTE IT" : "no write", t1 - t0);
	printf("mali: mmu raw 0x%x fault 0x%x addr 0x%x%08x\n", dfm_r(dfm_gpu, MMU_IRQ_RAWSTAT),
	    dfm_r(dfm_gpu, AS0 + AS_FAULTSTATUS), dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_HI),
	    dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_LO));
	if (*result == 0xCAFEBABE12345678ULL) {
		extern void df_mali_frag(void);
		df_mali_frag();
	}
}

/* ---------------- Phase 2b: fragment job clears the whole 1080x2400 framebuffer ---------------- */
/* Descriptor layouts: Mesa src/panfrost/lib/genxml/v7.xml (Bifrost v7 = Mali-G52). */
#define JS0               (0x1800 + 0 * 0x80)
#define DFM_FB_PA         0x7ce6a000ULL
#define DFM_FB_W          1080
#define DFM_FB_H          2400
#define DFM_SW_W          1080
#define DFM_SW_H          2400
#define DFM_SW_STRIDE     (1088 * 4)       /* 4352 B = 68 * 64 B, natively 64B-aligned */

static uint64_t dfm_l2_gb[3];
static int dfm_l2_n;

static void
dfm_map_gb2(uint64_t base_pa, uint64_t pa_any)
{
	uint64_t gb = pa_any >> 30;
	for (int i = 0; i < dfm_l2_n; i++) {
		if (dfm_l2_gb[i] == gb) {
			return;
		}
	}
	if (dfm_l2_n >= 3) {
		printf("mali: out of L2 tables for GB %llu\n", gb);
		return;
	}
	int n = dfm_l2_n++;
	dfm_l2_gb[n] = gb;
	dfm_map_gb((uint64_t *)dfm_mem, (uint64_t *)(dfm_mem + 0x1000 * (n + 1)),
	    base_pa + 0x1000 * (uint64_t)(n + 1), pa_any);
}

void df_mali_frag(void);
void
df_mali_frag(void)
{
	uint64_t base = ml_vtophys((vm_offset_t)dfm_mem);
	uint64_t heap = ml_vtophys((vm_offset_t)dfm_heap);
	printf("mali: frag: mem pa 0x%llx heap pa 0x%llx fb pa 0x%llx\n", base, heap, DFM_FB_PA);
	for (unsigned i = 0; i < sizeof(dfm_mem); i++) {
		dfm_mem[i] = 0;
	}
	dfm_l2_n = 0;
	dfm_map_gb2(base, base);
	dfm_map_gb2(base, heap);
	dfm_map_gb2(base, DFM_FB_PA);

	uint32_t *job = (uint32_t *)(dfm_mem + 0x4000);   /* fragment job: header 32 B + payload */
	uint32_t *fbd = (uint32_t *)(dfm_mem + 0x4100);   /* params 64 B + padding 64 B + RT 64 B */
	uint32_t *rt = fbd + 32;
	uint32_t *tctx = (uint32_t *)(dfm_mem + 0x4400); /* tiler context, 192 B */
	uint32_t *theap = (uint32_t *)(dfm_mem + 0x4600); /* tiler heap descriptor, 32 B */
	uint16_t *sloc = (uint16_t *)(dfm_mem + 0x4700); /* sample locations */
	uint64_t fbd_pa = base + 0x4100, tctx_pa = base + 0x4400, theap_pa = base + 0x4600;
	uint64_t sloc_pa = base + 0x4700;

	for (int i = 0; i < 64; i++) {
		sloc[i] = 128;                      /* every sample at the pixel centre */
	}

	/* Tiler heap + context (empty polygon list: no draws, the fragment job only clears) */
	theap[1] = sizeof(dfm_heap);
	theap[2] = (uint32_t)heap;
	theap[3] = (uint32_t)(heap >> 32);
	theap[4] = (uint32_t)heap;
	theap[5] = (uint32_t)(heap >> 32);
	theap[6] = (uint32_t)(heap + sizeof(dfm_heap));
	theap[7] = (uint32_t)((heap + sizeof(dfm_heap)) >> 32);
	tctx[2] = 0x28;                         /* hierarchy mask */
	tctx[3] = (DFM_FB_W - 1) | ((uint32_t)(DFM_FB_H - 1) << 16);
	tctx[6] = (uint32_t)theap_pa;
	tctx[7] = (uint32_t)(theap_pa >> 32);

	/* Framebuffer Parameters */
	fbd[4] = (uint32_t)sloc_pa;
	fbd[5] = (uint32_t)(sloc_pa >> 32);
	fbd[8] = (DFM_FB_W - 1) | ((uint32_t)(DFM_FB_H - 1) << 16);
	fbd[9] = 0;                                                   /* bound min x/y */
	fbd[10] = (DFM_FB_W - 1) | ((uint32_t)(DFM_FB_H - 1) << 16);  /* bound max x/y */
	fbd[11] = (0u << 0)  /* 1 sample */ | (8u << 9) /* tile 256 px = 16x16 */ |
	    (0u << 19) /* 1 RT */ | (1u << 24) /* 1 KB colour buffer per tile */;
	fbd[12] = (1u << 29);   /* Empty Tile Write Enable: no draws, every tile is "empty" */
	fbd[14] = (uint32_t)tctx_pa;
	fbd[15] = (uint32_t)(tctx_pa >> 32);

	/* Render Target 0: RGBA8 tile buffer -> linear BGRA writeback straight into the LCD buffer */
	rt[0] = (1u << 26);                                           /* internal format R8G8B8A8 */
	rt[1] = (1u << 0) /* write enable */ | (19u << 3) /* R8G8B8A8 */ | (2u << 8) /* linear */ |
	    ((2u | (1u << 3) | (0u << 6) | (3u << 9)) << 16) |        /* swizzle B,G,R,A */
	    (1u << 31);                                               /* clean pixel write enable */
	rt[8] = (uint32_t)DFM_FB_PA;
	rt[9] = (uint32_t)(DFM_FB_PA >> 32);
	rt[10] = DFM_FB_W * 4;                                         /* row stride */
	rt[11] = DFM_FB_W * DFM_FB_H * 4;                              /* surface stride */
	rt[12] = 0x20u | (0x80u << 8) | (0xFFu << 16) | (0xFFu << 24); /* clear R,G,B,A */

	/* Fragment job */
	job[4] = 1u | (9u << 1) | (1u << 16);                          /* 64b, FRAGMENT, index 1 */
	job[8] = 0;                                                   /* bound min tile x/y */
	job[9] = ((DFM_FB_W - 1) >> 4) | (((uint32_t)(DFM_FB_H - 1) >> 4) << 16);
	uint64_t fbptr = fbd_pa | 1u;                                  /* MFBD, 1 RT, no ZS ext */
	job[10] = (uint32_t)fbptr;
	job[11] = (uint32_t)(fbptr >> 32);
	dfm_clean(dfm_mem, sizeof(dfm_mem));

	dfm_as_cmd(1 /* UPDATE: reload AS0 config, drop stale TLB entries */);
	dfm_w(dfm_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	uint64_t job_pa = base + 0x4000;
	uint64_t t0 = mach_absolute_time();
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_LO, (uint32_t)job_pa);
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_HI, (uint32_t)(job_pa >> 32));
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_LO, 0x3);
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_HI, 0);
	dfm_w(dfm_gpu, JS0 + JS_CONFIG_NEXT, 0u | (3u << 8) | (3u << 12) | (8u << 16));
	dfm_w(dfm_gpu, JS0 + JS_COMMAND_NEXT, 1);
	uint32_t raw = 0;
	for (int i = 0; i < 50000; i++) {                             /* ~500 ms: JS0 DONE / FAIL */
		raw = dfm_r(dfm_gpu, JOB_IRQ_RAWSTAT);
		if (raw & ((1u << 0) | (1u << 16))) {
			break;
		}
		dfm_udelay(10);
	}
	uint64_t t1 = mach_absolute_time();
	dfm_clean(job, 64);
	volatile uint32_t *fbv = (volatile uint32_t *)ml_io_map(DFM_FB_PA, 0x1000);
	printf("mali: frag raw 0x%x js0 status 0x%x exc 0x%x fault 0x%x%08x | %llu ticks (%llu us) | fb[0]=0x%x\n",
	    raw, dfm_r(dfm_gpu, JS0 + JS_STATUS), job[0], job[3], job[2], t1 - t0, (t1 - t0) / 13,
	    fbv ? fbv[0] : 0);
	printf("mali: frag mmu raw 0x%x fault 0x%x addr 0x%x%08x\n", dfm_r(dfm_gpu, MMU_IRQ_RAWSTAT),
	    dfm_r(dfm_gpu, AS0 + AS_FAULTSTATUS), dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_HI),
	    dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_LO));
	if ((raw & 1u) && job[0] == 1) {
		extern void df_mali_comp_arm(void);
		df_mali_comp_arm();             /* SwapEnd now composites on the GPU */
	}
}

/* ---------------- Phase 3 & G1: GPU compositor + dynamic MMU + IRQ + G1 submit ---------------- */
/*
 * df_mali_blob.h (tools/mali_gen, Mesa panfrost v7) holds a pre-frame Draw + RSD + blend + 2 textures +
 * sampler + compiled fragment shader, built for fixed GPU VAs: blob @ DF_MALI_BLOB_VA, iOS SW frame @
 * DF_MALI_SWFB_VA, wallpaper @ DF_MALI_WALL_VA. Here: 4K page tables for those VAs (+ 2 MB identity
 * blocks for the LCD buffer, job memory and tiler heap), plus a 512 KB page-table pool for dynamic
 * IOSurface/texture mappings (window 0x100000000+, 32 MB/slot), SPI 276 JOB IRQ + fence wakeup, and
 * G1 hardware rect/raw-job submission from DFIOAcceleratorUC.
 */
extern const uint32_t df_wall_px[];
#define DFM_PT_BYTES      0x100000u                     /* 1 MB = 256 x 4 KB page tables */
#define DFM_MAX_SURFS     64u
#define DFM_DYN_VA_BASE   0x100000000ULL                /* 4 GB mark: IOSurface slots 1..63 (32 MB/slot) */
#define DFM_DYN_SLOT_SH   25u                           /* 32 MB VA stride per IOSurface slot */
#define DFM_USER_MAX_SLOTS 64u
#define DFM_USER_VA_BASE  0x200000000ULL                /* 8 GB mark: scratch user-VA slots 0..63 (16 MB/slot) */
#define DFM_USER_SLOT_SH  24u                           /* 16 MB VA stride per user-VA slot */
#define DFM_STAGE_VA      0x180000000ULL                /* 6 GB mark: permanent G4.4 staging buffer (up to 16 MB) */

static const void *dfm_stage_kva;
static uint32_t dfm_stage_sz;

static uint8_t dfm_pt[DFM_PT_BYTES] __attribute__((aligned(0x4000)));
static uint8_t dfm_g2_blob_k[0x4000] __attribute__((aligned(0x4000)));
static uint8_t dfm_g2_work[0x20000] __attribute__((aligned(0x4000)));   /* 128 KB: up to 128 TILER_JOBs + frame */
static uint8_t dfm_g2_heap[0x80000] __attribute__((aligned(0x4000)));   /* 512 KB: 64 KB poly list + 448 KB heap */
#define DFM_G2_WORK_VA    0x10200000ULL
#define DFM_G2_HEAP_VA    0x10300000ULL
#define DFM_G2_MAX_QUADS  128u
static unsigned dfm_pt_used;
static uint64_t dfm_pt_pa;
static int dfm_comp_state;          /* 0 off, 1 armed (after Ctrl-P), 2 tables built, -1 failed */
static const uint32_t *dfm_comp_swfb;
static uint32_t dfm_comp_frames;
static uint32_t dfm_g1_jobs;
static uint32_t dfm_g2_batches;
static int dfm_comp_solid;          /* bisect variant: 0 main, 1 fc, 2 tex64, 3 solid */
static uint32_t dfm_var_frames;
static const char *const dfm_var_name[4] = { "main", "fc (frag coord only)", "tex64 (64B strides)", "solid magenta" };

static struct {
	int mapped;
	const void *kva;
	uint32_t size;
	uint64_t gpu_va;
} dfm_surfs[DFM_MAX_SURFS];

/* Called from sleh_irq (fix-xcode16.sh) when GIC INTID 308 (Mali JOB SPI 276) fires. */
void df_mali_job_irq(void);
void
df_mali_job_irq(void)
{
	if (!dfm_gpu) {
		return;
	}
	uint32_t raw = dfm_r(dfm_gpu, JOB_IRQ_RAWSTAT);
	dfm_w(dfm_gpu, JOB_IRQ_MASK, 0);
	if (raw) {
		dfm_w(dfm_gpu, JOB_IRQ_CLEAR, raw);
		dfm_irq_raw |= raw;
		dfm_irq_cnt++;
		thread_wakeup_prim((void *)&dfm_irq_raw, 0, 0);
	} else if (++dfm_irq_spurious >= 32) {
		df_gicd_disable_spi(DFM_JOB_INTID);
		dfm_irq_enabled = 0;
	}
}

static void
dfm_irq_init(void)
{
	if (!dfm_gpu || dfm_irq_enabled) {
		return;
	}
	dfm_w(dfm_gpu, JOB_IRQ_MASK, 0);
	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	dfm_irq_raw = 0;
	dfm_irq_spurious = 0;
	/* Mali JOB SPI 276 is active-low level: invert polarity in mtk-sysirq (0x0c53a650) */
	if (dfm_sysirq) {
		unsigned pol_off = 0x650u + (DFM_JOB_SPI / 32u) * 4u;
		uint32_t bit = 1u << (DFM_JOB_SPI % 32u);
		dfm_w(dfm_sysirq, pol_off, dfm_r(dfm_sysirq, pol_off) | bit);
	}
	df_gicd_enable_spi(DFM_JOB_INTID);
	dfm_irq_enabled = 1;
	printf("mali: JOB IRQ SPI %u (INTID %u) armed via mtk-sysirq\n",
	    DFM_JOB_SPI, DFM_JOB_INTID);
}

/* Wait for a Mali job slot completion (IRQ sleep with automatic polling fallback). */
static int
dfm_wait_job(uint32_t done_bit, uint32_t fail_bit, uint32_t *out_raw)
{
	uint32_t mask = done_bit | fail_bit;
	if (dfm_irq_enabled) {
		for (int tries = 0; tries < 4; tries++) {
			int s = ml_set_interrupts_enabled(0);
			uint32_t raw = dfm_irq_raw | dfm_r(dfm_gpu, JOB_IRQ_RAWSTAT);
			if (raw & mask) {
				dfm_irq_raw &= ~mask;
				dfm_w(dfm_gpu, JOB_IRQ_MASK, 0);
				dfm_w(dfm_gpu, JOB_IRQ_CLEAR, raw & mask);
				ml_set_interrupts_enabled(s);
				*out_raw = raw;
				return 0;
			}
			dfm_w(dfm_gpu, JOB_IRQ_MASK, mask);
			assert_wait_timeout((void *)&dfm_irq_raw, 0, 50u, 1000000u);
			ml_set_interrupts_enabled(s);
			thread_block((void *)0);
			raw = dfm_irq_raw | dfm_r(dfm_gpu, JOB_IRQ_RAWSTAT);
			if (raw & mask) {
				int s2 = ml_set_interrupts_enabled(0);
				dfm_irq_raw &= ~mask;
				dfm_w(dfm_gpu, JOB_IRQ_MASK, 0);
				dfm_w(dfm_gpu, JOB_IRQ_CLEAR, raw & mask);
				ml_set_interrupts_enabled(s2);
				*out_raw = raw;
				return 0;
			}
		}
		dfm_w(dfm_gpu, JOB_IRQ_MASK, 0);
		if (dfm_irq_cnt == 0) {
			printf("mali: JOB IRQ not received (cnt=0), using polling fallback\n");
			dfm_irq_enabled = 0;
		}
	}
	uint32_t raw = 0;
	for (int i = 0; i < 20000; i++) {
		raw = dfm_r(dfm_gpu, JOB_IRQ_RAWSTAT);
		if (raw & mask) {
			dfm_w(dfm_gpu, JOB_IRQ_CLEAR, raw & mask);
			*out_raw = raw;
			return 0;
		}
		dfm_udelay(10);
	}
	*out_raw = raw;
	return -1;
}

static uint64_t *
dfm_pt_alloc(uint64_t *pa)
{
	if (dfm_pt_used + 0x1000 > sizeof(dfm_pt)) {
		return 0;
	}
	uint64_t *t = (uint64_t *)(dfm_pt + dfm_pt_used);
	*pa = dfm_pt_pa + dfm_pt_used;
	dfm_pt_used += 0x1000;
	return t;
}

/* next-level table for entry e of table t (creating it if needed) */
static uint64_t *
dfm_pt_next(uint64_t *t, unsigned e)
{
	if ((t[e] & 3) == 3) {
		uint64_t pa = t[e] & 0x0000fffffffff000ULL;
		return (uint64_t *)(dfm_pt + (pa - dfm_pt_pa));
	}
	uint64_t pa;
	uint64_t *n = dfm_pt_alloc(&pa);
	if (n) {
		t[e] = pa | 3;
	}
	return n;
}

#define DFM_PTE_ATTR ((1ULL << 6) | (1ULL << 10) | (1ULL << 11))   /* EL0 RW, AF, nG, AttrIdx 0 */

static int
dfm_map4k(uint64_t va, uint64_t pa)
{
	uint64_t *l1 = (uint64_t *)dfm_pt;
	uint64_t *l2 = dfm_pt_next(l1, (unsigned)(va >> 30));
	uint64_t *l3 = l2 ? dfm_pt_next(l2, (unsigned)((va >> 21) & 511)) : 0;
	if (!l3) {
		return -1;
	}
	l3[(va >> 12) & 511] = (pa & ~0xfffULL) | 3 | DFM_PTE_ATTR;
	return 0;
}

static int
dfm_map_block_gb(uint64_t pa_any)
{
	uint64_t *l1 = (uint64_t *)dfm_pt;
	uint64_t *l2 = dfm_pt_next(l1, (unsigned)(pa_any >> 30));
	if (!l2) {
		return -1;
	}
	uint64_t gb = pa_any >> 30;
	for (uint64_t i = 0; i < 512; i++) {
		if ((l2[i] & 3) != 3) {
			l2[i] = (gb << 30) | (i << 21) | 1 | DFM_PTE_ATTR;
		}
	}
	return 0;
}

static int
dfm_map_kva(uint64_t va, const void *kva, uint64_t len)
{
	for (uint64_t off = 0; off < len; off += 0x1000) {
		uint64_t pa = ml_vtophys((vm_offset_t)kva + off);
		if (!pa || dfm_map4k(va + off, pa)) {
			return -1;
		}
	}
	return 0;
}

static int dfm_ensure_as0_ready(void);

static int
dfm_comp_build(const uint32_t *swfb)
{
	if (dfm_ensure_as0_ready() != 0) {
		return -1;
	}
	uint8_t *blobk = dfm_mem + 0x6000;                     /* 4K-aligned copy of the blob */
	for (unsigned i = 0; i < 0x2000; i++) {
		blobk[i] = 0;
	}
	{
		const uint8_t *src = df_mali_blob;
		unsigned n = DF_MALI_BLOB_SIZE;
		if (dfm_comp_solid == 1) { src = df_mali_blob_fc; n = DF_MALI_FC_SIZE; }
		if (dfm_comp_solid == 2) { src = df_mali_blob_tex64; n = DF_MALI_TEX64_SIZE; }
		if (dfm_comp_solid == 3) { src = df_mali_blob_solid; n = DF_MALI_SOLID_SIZE; }
		for (unsigned i = 0; i < n; i++) {
			blobk[i] = src[i];
		}
		static unsigned s_build_logs = 0;
		if (s_build_logs < 5) {
			printf("mali: comp variant %d: %s\n", dfm_comp_solid, dfm_var_name[dfm_comp_solid]);
		}
		s_build_logs++;
	}
	int e = 0;
	e |= dfm_map_kva(DF_MALI_BLOB_VA, blobk, 0x2000);
	e |= dfm_map_kva(DF_MALI_SWFB_VA, swfb, (uint64_t)DFM_SW_STRIDE * DFM_SW_H); /* native 1080x2400 @ 4352 B */
	{
		static unsigned s_tbl_logs = 0;
		if (e || s_tbl_logs++ < 5) {
			printf("mali: comp tables %s, %u KB used, pt pa 0x%llx, regs %u\n", e ? "FAILED" : "ok",
			    dfm_pt_used >> 10, dfm_pt_pa, DF_MALI_WORK_REGS);
		}
	}
	if (e) {
		return -1;
	}
	dfm_clean(dfm_pt, dfm_pt_used);
	dfm_clean(dfm_mem, sizeof(dfm_mem));
	dfm_w(dfm_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
	return dfm_as_cmd(1 /* UPDATE */);
}

/* Called from SwapEnd (df_mfb.cpp). 0 = GPU drew the frame, -1 = use the CPU path. */
int df_mali_compose(const uint32_t *swfb);
int
df_mali_compose(const uint32_t *swfb)
{
	if (dfm_comp_state <= 0 || !swfb || !dfm_gpu) {
		return -1;
	}
	if (dfm_comp_state == 1 || swfb != dfm_comp_swfb) {
		dfm_comp_swfb = swfb;
		if (dfm_comp_build(swfb)) {
			dfm_comp_state = -1;
			return -1;
		}
		dfm_comp_state = 2;
	}
	uint64_t base = ml_vtophys((vm_offset_t)dfm_mem);
	uint64_t heap = ml_vtophys((vm_offset_t)dfm_heap);
	uint32_t *job = (uint32_t *)(dfm_mem + 0x5000);
	uint32_t *fbd = (uint32_t *)(dfm_mem + 0x5100);
	uint32_t *rt = fbd + 32;
	uint32_t *tctx = (uint32_t *)(dfm_mem + 0x5400);
	uint32_t *theap = (uint32_t *)(dfm_mem + 0x5600);
	uint16_t *sloc = (uint16_t *)(dfm_mem + 0x5700);
	for (unsigned i = 0x5000; i < 0x5800; i++) {
		dfm_mem[i] = 0;
	}
	for (int i = 0; i < 64; i++) {
		sloc[i] = 128;
	}
	uint64_t tctx_pa = base + 0x5400, theap_pa = base + 0x5600, sloc_pa = base + 0x5700;
	theap[1] = 0x40000;
	theap[2] = (uint32_t)heap;  theap[3] = (uint32_t)(heap >> 32);
	theap[4] = (uint32_t)heap;  theap[5] = (uint32_t)(heap >> 32);
	theap[6] = (uint32_t)(heap + 0x40000);  theap[7] = (uint32_t)((heap + 0x40000) >> 32);
	tctx[2] = 0x28;
	tctx[3] = (DFM_FB_W - 1) | ((uint32_t)(DFM_FB_H - 1) << 16);
	tctx[6] = (uint32_t)theap_pa;  tctx[7] = (uint32_t)(theap_pa >> 32);

	fbd[0] = 1;                                         /* Pre Frame 0 = Always */
	fbd[4] = (uint32_t)sloc_pa;  fbd[5] = (uint32_t)(sloc_pa >> 32);
	fbd[6] = (uint32_t)DF_MALI_DCD_VA;  fbd[7] = (uint32_t)(DF_MALI_DCD_VA >> 32);
	fbd[8] = (DFM_FB_W - 1) | ((uint32_t)(DFM_FB_H - 1) << 16);
	fbd[10] = (DFM_FB_W - 1) | ((uint32_t)(DFM_FB_H - 1) << 16);
	fbd[11] = (8u << 9) | (1u << 24);                   /* 16x16 tiles, 1 RT, 1 KB/tile */
	fbd[12] = (1u << 29);                               /* write every tile */
	fbd[14] = (uint32_t)tctx_pa;  fbd[15] = (uint32_t)(tctx_pa >> 32);
	rt[0] = (1u << 26);
	rt[1] = 1u | (19u << 3) | (2u << 8) | ((2u | (1u << 3) | (0u << 6) | (3u << 9)) << 16) | (1u << 31);
	rt[8] = (uint32_t)DFM_FB_PA;  rt[9] = (uint32_t)(DFM_FB_PA >> 32);
	rt[10] = DFM_FB_W * 4;
	rt[11] = DFM_FB_W * DFM_FB_H * 4;
	job[4] = 1u | (9u << 1) | (1u << 16);
	job[9] = ((DFM_FB_W - 1) >> 4) | (((uint32_t)(DFM_FB_H - 1) >> 4) << 16);
	uint64_t fbptr = (base + 0x5100) | 1u;
	job[10] = (uint32_t)fbptr;  job[11] = (uint32_t)(fbptr >> 32);

	uint64_t t0 = mach_absolute_time();
	/* the CPU rendered 720x1600 into cacheable memory; the GPU reads it non-cacheable */
	for (uintptr_t a = (uintptr_t)swfb & ~63UL; a < (uintptr_t)swfb + (uintptr_t)DFM_SW_STRIDE * DFM_SW_H; a += 64) {
		__asm__ volatile ("dc cvac, %0" :: "r"(a) : "memory");
	}
	dfm_clean(dfm_mem + 0x5000, 0x800);
	uint64_t t1 = mach_absolute_time();
	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	uint64_t job_pa = base + 0x5000;
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_LO, (uint32_t)job_pa);
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_HI, (uint32_t)(job_pa >> 32));
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_LO, 0x3);
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_HI, 0);
	dfm_w(dfm_gpu, JS0 + JS_CONFIG_NEXT, 0u | (3u << 8) | (3u << 12) | (8u << 16));
	dfm_w(dfm_gpu, JS0 + JS_COMMAND_NEXT, 1);
	uint32_t raw = 0;
	(void)dfm_wait_job(1u << 0, 1u << 16, &raw);
	uint64_t t2 = mach_absolute_time();
	dfm_clean(job, 64);
	int ok = (raw & 1u) && !(raw & (1u << 16)) && job[0] == 1;
	uint32_t mmu_st = dfm_r(dfm_gpu, MMU_IRQ_RAWSTAT);
	if (!ok || dfm_comp_frames < 5 || (dfm_comp_frames % 300) == 0) {
		printf("mali: comp #%u %s raw 0x%x exc 0x%x irq=%u gfault 0x%x @0x%x | flush %llu us gpu %llu us | mmu 0x%x fault 0x%x @0x%x\n",
		    dfm_comp_frames, ok ? "ok" : "FAIL", raw, job[0], dfm_irq_cnt, dfm_r(dfm_gpu, 0x3C), dfm_r(dfm_gpu, 0x40),
		    (t1 - t0) / 13, (t2 - t1) / 13,
		    mmu_st, dfm_r(dfm_gpu, AS0 + AS_FAULTSTATUS),
		    dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_LO));
	}
	if (!ok || mmu_st != 0) {
		dfm_w(dfm_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
		(void)dfm_as_cmd(1 /* UPDATE */);
	}
	dfm_comp_frames++;

	if (0 && dfm_comp_solid < 3 && (!ok || (dfm_comp_solid > 0 && ++dfm_var_frames >= 2))) {   /* bisect done: main only */
		/* bisect: try the next shader variant on the same pipeline */
		dfm_comp_solid++;
		dfm_var_frames = 0;
		dfm_comp_state = 1;
		return ok ? 0 : df_mali_compose(swfb);
	}
	if (dfm_comp_solid == 3 && ok && ++dfm_var_frames >= 2) {
		printf("mali: bisect done, back to the CPU compositor\n");
		dfm_comp_state = -1;
		return 0;
	}
	if (!ok) {
		dfm_comp_state = -1;                            /* fall back to the CPU for good */
		return -1;
	}
	return 0;
}

void df_mali_comp_arm(void);
void
df_mali_comp_arm(void)
{
	dfm_irq_init();
	dfm_comp_state = 1;
	dfm_comp_frames = 0;
	printf("mali: GPU compositor armed (next SwapEnd draws on the Mali)\n");
}

int df_mali_is_armed(void);
int
df_mali_is_armed(void)
{
	return dfm_comp_state > 0;
}

/* ---------------- G1: Dynamic Surface Mapping + Hardware Rect / Raw Job Submit ---------------- */

static int
dfm_ensure_as0_ready(void)
{
	if (!dfm_gpu || !dfm_powered) {
		return -1;
	}
	if (dfm_as0_inited) {
		return 0;
	}
	dfm_pt_pa = ml_vtophys((vm_offset_t)dfm_pt);
	if (!dfm_pt_pa) {
		return -1;
	}
	for (unsigned i = 0; i < sizeof(dfm_pt); i++) {
		dfm_pt[i] = 0;
	}
	for (unsigned i = 0; i < DFM_MAX_SURFS; i++) {
		dfm_surfs[i].mapped = 0;
	}
	dfm_stage_kva = 0;
	dfm_stage_sz = 0;
	for (unsigned i = 0; i < sizeof(dfm_g2_blob_k); i++) {
		dfm_g2_blob_k[i] = (i < DF_MALI_G2_BLOB_SIZE) ? df_mali_g2_blob[i] : 0;
	}
	dfm_pt_used = 0x1000;
	int e = 0;
	e |= dfm_map_kva(DF_MALI_G2_VA, dfm_g2_blob_k, sizeof(dfm_g2_blob_k));
	e |= dfm_map_kva(DFM_G2_WORK_VA, dfm_g2_work, sizeof(dfm_g2_work));
	e |= dfm_map_kva(DFM_G2_HEAP_VA, dfm_g2_heap, sizeof(dfm_g2_heap));
	e |= dfm_map_kva(DF_MALI_WALL_VA, df_wall_px, 544ULL * 1200 * 4);
	e |= dfm_map_block_gb(DFM_FB_PA);
	e |= dfm_map_block_gb(ml_vtophys((vm_offset_t)dfm_mem));
	e |= dfm_map_block_gb(ml_vtophys((vm_offset_t)dfm_heap));
	if (e) {
		return -1;
	}
	dfm_clean(dfm_pt, dfm_pt_used);
	dfm_clean(dfm_g2_blob_k, sizeof(dfm_g2_blob_k));
	uint64_t transcfg = 6ULL | ((uint64_t)(55 - 35) << 6) | (1ULL << 24);
	dfm_w(dfm_gpu, AS0 + AS_TRANSTAB_LO, (uint32_t)dfm_pt_pa);
	dfm_w(dfm_gpu, AS0 + AS_TRANSTAB_HI, (uint32_t)(dfm_pt_pa >> 32));
	dfm_w(dfm_gpu, AS0 + AS_MEMATTR_LO, 0x4C4C4C4Cu);
	dfm_w(dfm_gpu, AS0 + AS_MEMATTR_HI, 0x4C4C4C4Cu);
	dfm_w(dfm_gpu, AS0 + AS_TRANSCFG_LO, (uint32_t)transcfg);
	dfm_w(dfm_gpu, AS0 + AS_TRANSCFG_HI, (uint32_t)(transcfg >> 32));
	if (dfm_as_cmd(1 /* UPDATE */)) {
		return -1;
	}
	dfm_as0_inited = 1;
	return 0;
}

int df_mali_unmap_surface(uint32_t sid);
int df_mali_map_surface(uint32_t sid, const void *kva, uint32_t alloc_size, uint64_t *out_gpu_va);
int
df_mali_map_surface(uint32_t sid, const void *kva, uint32_t alloc_size, uint64_t *out_gpu_va)
{
	if (!out_gpu_va || dfm_ensure_as0_ready() != 0) {
		return -1;
	}
	if (sid == 0) {
		*out_gpu_va = DFM_FB_PA;
		return 0;
	}
	if (sid >= DFM_MAX_SURFS || !kva || alloc_size == 0 || alloc_size > (1u << DFM_DYN_SLOT_SH)) {
		return -2;
	}
	uint64_t gpu_va = DFM_DYN_VA_BASE + ((uint64_t)sid << DFM_DYN_SLOT_SH);
	if (dfm_surfs[sid].mapped && dfm_surfs[sid].kva == kva && dfm_surfs[sid].size == alloc_size) {
		*out_gpu_va = gpu_va;
		return 0;
	}
	if (dfm_surfs[sid].mapped) {
		(void)df_mali_unmap_surface(sid);
	}
	if (dfm_map_kva(gpu_va, kva, alloc_size) != 0) {
		printf("mali: map_surface sid=%u sz=%u OOM in PT pool (%u/%u KB)\n",
		    sid, alloc_size, dfm_pt_used >> 10, DFM_PT_BYTES >> 10);
		return -3;
	}
	dfm_clean(dfm_pt, dfm_pt_used);
	if (dfm_as_cmd(1 /* UPDATE */) != 0) {
		return -4;
	}
	dfm_surfs[sid].mapped = 1;
	dfm_surfs[sid].kva = kva;
	dfm_surfs[sid].size = alloc_size;
	dfm_surfs[sid].gpu_va = gpu_va;
	*out_gpu_va = gpu_va;
	return 0;
}

int df_mali_unmap_surface(uint32_t sid);
int
df_mali_unmap_surface(uint32_t sid)
{
	if (sid == 0 || sid >= DFM_MAX_SURFS || !dfm_surfs[sid].mapped || !dfm_gpu) {
		return 0;
	}
	uint64_t gpu_va = dfm_surfs[sid].gpu_va;
	uint32_t len = dfm_surfs[sid].size;
	uint64_t *l1 = (uint64_t *)dfm_pt;
	for (uint64_t off = 0; off < len; off += 0x1000) {
		uint64_t va = gpu_va + off;
		uint64_t e1 = l1[va >> 30];
		if ((e1 & 3) != 3) continue;
		uint64_t *l2 = (uint64_t *)(dfm_pt + ((e1 & 0x0000fffffffff000ULL) - dfm_pt_pa));
		uint64_t e2 = l2[(va >> 21) & 511];
		if ((e2 & 3) != 3) continue;
		uint64_t *l3 = (uint64_t *)(dfm_pt + ((e2 & 0x0000fffffffff000ULL) - dfm_pt_pa));
		l3[(va >> 12) & 511] = 0;
	}
	dfm_surfs[sid].mapped = 0;
	dfm_surfs[sid].kva = 0;
	dfm_surfs[sid].size = 0;
	dfm_clean(dfm_pt, dfm_pt_used);
	(void)dfm_as_cmd(1 /* UPDATE */);
	return 0;
}

/*
 * G1 hardware-accelerated pixel-exact solid-color filled rectangle on Mali-G52 JS0.
 * Uses Bifrost v7 MFBD bounding box (bound_min/bound_max) + Empty Tile Write Enable
 * to write ARGB8888 straight into either LCD FB (target_gpu_va == DFM_FB_PA) or any
 * 4K-mapped IOSurface (target_kva != NULL -> cache cleaned/invalidated around GPU job).
 */
int df_mali_fill_rect(uint64_t target_gpu_va, uint32_t fb_w, uint32_t fb_h,
    uint32_t fb_stride, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
    uint32_t argb, void *target_kva, uint32_t target_alloc_sz);
int
df_mali_fill_rect(uint64_t target_gpu_va, uint32_t fb_w, uint32_t fb_h,
    uint32_t fb_stride, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
    uint32_t argb, void *target_kva, uint32_t target_alloc_sz)
{
	if (!dfm_gpu || !dfm_powered || dfm_ensure_as0_ready() != 0) {
		return -1;
	}
	if (fb_w == 0 || fb_h == 0 || fb_w > 8192 || fb_h > 8192 || fb_stride < fb_w * 4) {
		return -2;
	}
	if (x >= fb_w || y >= fb_h || w == 0 || h == 0) {
		return 0; /* clipped empty rect */
	}
	if (w > fb_w - x) w = fb_w - x;
	if (h > fb_h - y) h = fb_h - y;

	uint64_t base = ml_vtophys((vm_offset_t)dfm_mem);
	uint64_t heap = ml_vtophys((vm_offset_t)dfm_heap);
	uint32_t *job   = (uint32_t *)(dfm_mem + 0x5800);
	uint32_t *fbd   = (uint32_t *)(dfm_mem + 0x5900);
	uint32_t *rt    = fbd + 32;
	uint32_t *tctx  = (uint32_t *)(dfm_mem + 0x5C00);
	uint32_t *theap = (uint32_t *)(dfm_mem + 0x5E00);
	uint16_t *sloc  = (uint16_t *)(dfm_mem + 0x5F00);
	for (unsigned i = 0x5800; i < 0x6000; i++) {
		dfm_mem[i] = 0;
	}
	for (int i = 0; i < 64; i++) {
		sloc[i] = 128;
	}
	uint64_t tctx_pa = base + 0x5C00, theap_pa = base + 0x5E00, sloc_pa = base + 0x5F00;
	theap[1] = 0x40000;
	theap[2] = (uint32_t)heap;  theap[3] = (uint32_t)(heap >> 32);
	theap[4] = (uint32_t)heap;  theap[5] = (uint32_t)(heap >> 32);
	theap[6] = (uint32_t)(heap + 0x40000);  theap[7] = (uint32_t)((heap + 0x40000) >> 32);
	tctx[2] = 0x28;
	tctx[3] = (fb_w - 1u) | ((fb_h - 1u) << 16);
	tctx[6] = (uint32_t)theap_pa;  tctx[7] = (uint32_t)(theap_pa >> 32);

	uint32_t max_x = x + w - 1u;
	uint32_t max_y = y + h - 1u;
	fbd[4]  = (uint32_t)sloc_pa;  fbd[5] = (uint32_t)(sloc_pa >> 32);
	fbd[8]  = (fb_w - 1u) | ((fb_h - 1u) << 16);
	fbd[9]  = x | (y << 16);
	fbd[10] = max_x | (max_y << 16);
	fbd[11] = (8u << 9) | (1u << 24);                   /* 16x16 tiles, 1 RT, 1 KB/tile */
	fbd[12] = (1u << 29);                               /* Empty Tile Write Enable */
	fbd[14] = (uint32_t)tctx_pa;  fbd[15] = (uint32_t)(tctx_pa >> 32);

	rt[0] = (1u << 26);                                 /* internal format R8G8B8A8 */
	rt[1] = 1u | (19u << 3) | (2u << 8) |
	    ((2u | (1u << 3) | (0u << 6) | (3u << 9)) << 16) | (1u << 31);
	rt[8]  = (uint32_t)target_gpu_va;  rt[9] = (uint32_t)(target_gpu_va >> 32);
	rt[10] = fb_stride;
	rt[11] = fb_stride * fb_h;
	uint32_t r = (argb >> 16) & 0xffu;
	uint32_t g = (argb >> 8) & 0xffu;
	uint32_t b = argb & 0xffu;
	uint32_t a = (argb >> 24) & 0xffu;
	rt[12] = r | (g << 8) | (b << 16) | (a << 24);

	job[4]  = 1u | (9u << 1) | (1u << 16);              /* 64-bit FRAGMENT, index 1 */
	job[8]  = (x >> 4) | ((y >> 4) << 16);
	job[9]  = (max_x >> 4) | ((max_y >> 4) << 16);
	uint64_t fbptr = (base + 0x5900) | 1u;
	job[10] = (uint32_t)fbptr;  job[11] = (uint32_t)(fbptr >> 32);

	/* Clean CPU cache lines of target rect before GPU writes non-cacheably */
	if (target_kva && target_alloc_sz) {
		uint64_t row_off = (uint64_t)y * fb_stride;
		uint64_t row_len = (uint64_t)h * fb_stride;
		if (row_off < target_alloc_sz) {
			if (row_off + row_len > target_alloc_sz) {
				row_len = target_alloc_sz - row_off;
			}
			dfm_clean((const uint8_t *)target_kva + row_off, row_len);
		}
	}
	dfm_clean(dfm_mem + 0x5800, 0x800);

	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	uint64_t job_pa = base + 0x5800;
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_LO, (uint32_t)job_pa);
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_HI, (uint32_t)(job_pa >> 32));
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_LO, 0x3);
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_HI, 0);
	dfm_w(dfm_gpu, JS0 + JS_CONFIG_NEXT, 0u | (3u << 8) | (3u << 12) | (8u << 16));
	dfm_w(dfm_gpu, JS0 + JS_COMMAND_NEXT, 1);

	uint32_t raw = 0;
	int wrc = dfm_wait_job(1u << 0, 1u << 16, &raw);
	dfm_clean(job, 64);
	if (target_kva && target_alloc_sz) {
		uint64_t row_off = (uint64_t)y * fb_stride;
		uint64_t row_len = (uint64_t)h * fb_stride;
		if (row_off < target_alloc_sz) {
			if (row_off + row_len > target_alloc_sz) {
				row_len = target_alloc_sz - row_off;
			}
			dfm_clean((const uint8_t *)target_kva + row_off, row_len);
		}
	}
	dfm_g1_jobs++;
	int ok = (wrc == 0) && (raw & 1u) && !(raw & (1u << 16)) && job[0] == 1;
	if (!ok || dfm_g1_jobs <= 5) {
		printf("mali: G1 fill_rect #%u %s (%u,%u %ux%u argb=0x%08x va=0x%llx) raw=0x%x exc=0x%x\n",
		    dfm_g1_jobs, ok ? "ok" : "FAIL", x, y, w, h, argb, target_gpu_va, raw, job[0]);
	}
	return ok ? 0 : -5;
}

/* G2 helper: submit an arbitrary GPU-mapped descriptor chain on JS0 (frag) or JS1 (vertex/tiler). */
int df_mali_submit_raw(uint64_t job_va, uint32_t slot, uint32_t *out_raw);
int
df_mali_submit_raw(uint64_t job_va, uint32_t slot, uint32_t *out_raw)
{
	if (!dfm_gpu || !dfm_powered || dfm_ensure_as0_ready() != 0 || slot > 1u || !job_va) {
		return -1;
	}
	unsigned js = (slot == 0u) ? JS0 : JS1;
	uint32_t done_bit = 1u << slot;
	uint32_t fail_bit = 1u << (16u + slot);
	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, done_bit | fail_bit);
	dfm_w(dfm_gpu, js + JS_HEAD_NEXT_LO, (uint32_t)job_va);
	dfm_w(dfm_gpu, js + JS_HEAD_NEXT_HI, (uint32_t)(job_va >> 32));
	dfm_w(dfm_gpu, js + JS_AFFINITY_NEXT_LO, 0x3);
	dfm_w(dfm_gpu, js + JS_AFFINITY_NEXT_HI, 0);
	dfm_w(dfm_gpu, js + JS_CONFIG_NEXT, 0u | (3u << 8) | (3u << 12) | (8u << 16));
	dfm_w(dfm_gpu, js + JS_COMMAND_NEXT, 1);
	uint32_t raw = 0;
	int rc = dfm_wait_job(done_bit, fail_bit, &raw);
	if (out_raw) *out_raw = raw;
	return (rc == 0 && (raw & done_bit) && !(raw & fail_bit)) ? 0 : -2;
}

int df_mali_map_user_pages(uint32_t slot, const uint64_t *pas, uint32_t npages, uint64_t *out_gpu_va);
int
df_mali_map_user_pages(uint32_t slot, const uint64_t *pas, uint32_t npages, uint64_t *out_gpu_va)
{
	if (!pas || !out_gpu_va || slot >= DFM_USER_MAX_SLOTS || npages == 0 ||
	    npages > (1u << (DFM_USER_SLOT_SH - 12u)) || dfm_ensure_as0_ready() != 0) {
		return -1;
	}
	uint64_t gpu_va = DFM_USER_VA_BASE + ((uint64_t)slot << DFM_USER_SLOT_SH);
	for (uint32_t i = 0; i < npages; i++) {
		if (!pas[i] || dfm_map4k(gpu_va + ((uint64_t)i << 12), pas[i]) != 0) {
			return -2;
		}
	}
	*out_gpu_va = gpu_va;
	return 0;
}

void df_mali_unmap_user_pages(uint32_t slot, uint32_t npages);
void
df_mali_unmap_user_pages(uint32_t slot, uint32_t npages)
{
	if (slot >= DFM_USER_MAX_SLOTS || npages == 0 || !dfm_gpu) {
		return;
	}
	uint64_t gpu_va = DFM_USER_VA_BASE + ((uint64_t)slot << DFM_USER_SLOT_SH);
	uint64_t *l1 = (uint64_t *)dfm_pt;
	for (uint32_t i = 0; i < npages; i++) {
		uint64_t va = gpu_va + ((uint64_t)i << 12);
		uint64_t e1 = l1[va >> 30];
		if ((e1 & 3) != 3) continue;
		uint64_t *l2 = (uint64_t *)(dfm_pt + ((e1 & 0x0000fffffffff000ULL) - dfm_pt_pa));
		uint64_t e2 = l2[(va >> 21) & 511];
		if ((e2 & 3) != 3) continue;
		uint64_t *l3 = (uint64_t *)(dfm_pt + ((e2 & 0x0000fffffffff000ULL) - dfm_pt_pa));
		l3[(va >> 12) & 511] = 0;
	}
}

int df_mali_flush_pt(void);
int
df_mali_flush_pt(void)
{
	if (!dfm_gpu || !dfm_powered) {
		return -1;
	}
	dfm_clean(dfm_pt, dfm_pt_used);
	return dfm_as_cmd(1 /* UPDATE */);
}

int df_mali_map_stage(const void *kva, uint32_t alloc_size, uint64_t *out_gpu_va);
int
df_mali_map_stage(const void *kva, uint32_t alloc_size, uint64_t *out_gpu_va)
{
	if (!kva || !out_gpu_va || alloc_size == 0 || alloc_size > (16u * 1024u * 1024u) ||
	    dfm_ensure_as0_ready() != 0) {
		return -1;
	}
	if (dfm_stage_kva == kva && dfm_stage_sz == alloc_size) {
		*out_gpu_va = DFM_STAGE_VA;
		return 0;
	}
	if (dfm_map_kva(DFM_STAGE_VA, kva, alloc_size) != 0) {
		printf("mali: map_stage sz=%u OOM in PT pool (%u/%u KB)\n",
		    alloc_size, dfm_pt_used >> 10, DFM_PT_BYTES >> 10);
		return -2;
	}
	dfm_clean(dfm_pt, dfm_pt_used);
	if (dfm_as_cmd(1 /* UPDATE */) != 0) {
		return -3;
	}
	dfm_stage_kva = kva;
	dfm_stage_sz = alloc_size;
	*out_gpu_va = DFM_STAGE_VA;
	return 0;
}

/* ---------------- G2: Bifrost v7 Batched Tiler + Fragment 2D/2.5D Quad Pipeline ---------------- */

/* Must match DFGpuQuadResolved in xnu/df_mfb.cpp (pure integer IEEE-754 float bits, no kernel FP) */
struct df_mali_quad_desc {
	uint32_t kind;        /* 0=SOLID, 1=TEX, 2=BLUR */
	uint32_t flags;       /* bits[1:0]=blend(0=OPQ,1=BLD,2=ADD), bit2=nearest */
	uint64_t src_gpu_va;  /* GPU VA of texture pixels (kind != 0) */
	uint32_t src_w;
	uint32_t src_h;
	uint32_t src_bpr;
	uint32_t src_fmt;     /* 0=BGRA8888, 1=BGRX8888, 2=A8->AAAA, 3=L8->LLL1 */
	uint16_t sc_x0, sc_y0, sc_x1, sc_y1; /* inclusive scissor rect */
	uint32_t pos_f32[8];  /* 4 screen-space (x,y) pairs (TRIANGLE_STRIP) as IEEE-754 uint32 */
	uint32_t ubo_f32[16]; /* 64B shader uniform block as IEEE-754 uint32 */
};

static uint32_t
dfm_u32_to_f32(uint32_t v)
{
	if (v == 0u) return 0u;
	unsigned lz = (unsigned)__builtin_clz(v);
	unsigned exp = 31u - lz;
	uint32_t mant = (exp <= 23u) ? ((v << (23u - exp)) & 0x7fffffu)
	                             : ((v >> (exp - 23u)) & 0x7fffffu);
	return ((exp + 127u) << 23) | mant;
}

static inline void
dfm_put64(uint8_t *base, unsigned byte_off, uint64_t val)
{
	uint32_t *p = (uint32_t *)(base + byte_off);
	p[0] = (uint32_t)val;
	p[1] = (uint32_t)(val >> 32);
}

int df_mali_submit_quads(uint64_t target_gpu_va, uint32_t fb_w, uint32_t fb_h,
    uint32_t fb_stride, uint32_t batch_flags, uint32_t clear_argb,
    uint32_t dirty_x0, uint32_t dirty_y0, uint32_t dirty_x1, uint32_t dirty_y1,
    const struct df_mali_quad_desc *quads, uint32_t count,
    void *target_kva, uint32_t target_alloc_sz,
    uint32_t *out_tiler_us, uint32_t *out_frag_us);
int
df_mali_submit_quads(uint64_t target_gpu_va, uint32_t fb_w, uint32_t fb_h,
    uint32_t fb_stride, uint32_t batch_flags, uint32_t clear_argb,
    uint32_t dirty_x0, uint32_t dirty_y0, uint32_t dirty_x1, uint32_t dirty_y1,
    const struct df_mali_quad_desc *quads, uint32_t count,
    void *target_kva, uint32_t target_alloc_sz,
    uint32_t *out_tiler_us, uint32_t *out_frag_us)
{
	if (!dfm_gpu || !dfm_powered || dfm_ensure_as0_ready() != 0) {
		return -1;
	}
	if (!quads || count == 0 || count > DFM_G2_MAX_QUADS ||
	    fb_w == 0 || fb_h == 0 || fb_w > 8192 || fb_h > 8192 || fb_stride < fb_w * 4) {
		return -2;
	}
	if (dirty_x1 >= fb_w || dirty_x1 < dirty_x0) { dirty_x0 = 0; dirty_x1 = fb_w - 1u; }
	if (dirty_y1 >= fb_h || dirty_y1 < dirty_y0) { dirty_y0 = 0; dirty_y1 = fb_h - 1u; }

	const uint64_t WVA = DFM_G2_WORK_VA;
	const uint64_t HVA = DFM_G2_HEAP_VA;
	uint8_t *wm = dfm_g2_work;
	unsigned work_used = 0x1000u + count * 512u;
	for (unsigned i = 0; i < 0x1000u; i++) wm[i] = 0;
	for (unsigned i = 0; i < 0x10000u; i++) dfm_g2_heap[i] = 0; /* clear full 64 KB polygon list */

	/* 1. TILER_HEAP (+0x400) & TILER_CONTEXT (+0x300) */
	uint32_t *theap = (uint32_t *)(wm + 0x400);
	theap[1] = 0x70000u; /* 448 KB heap after 64 KB polygon list */
	dfm_put64((uint8_t *)theap, 8,  HVA + 0x10000ULL);
	dfm_put64((uint8_t *)theap, 16, HVA + 0x10000ULL);
	dfm_put64((uint8_t *)theap, 24, HVA + 0x80000ULL);

	uint32_t *tctx = (uint32_t *)(wm + 0x300);
	dfm_put64((uint8_t *)tctx, 0, HVA); /* polygon_list */
	tctx[2] = 0x00000028u;              /* hierarchy_mask = 0x28, single-sampled */
	tctx[3] = (fb_w - 1u) | ((fb_h - 1u) << 16);
	dfm_put64((uint8_t *)tctx, 24, WVA + 0x400ULL); /* heap */

	uint16_t *sloc = (uint16_t *)(wm + 0x500);
	for (int i = 0; i < 64; i++) sloc[i] = 128;

	uint32_t fbw_f32 = dfm_u32_to_f32(fb_w);
	uint32_t fbh_f32 = dfm_u32_to_f32(fb_h);

	/* 2. Optional Pre-Frame 0 DCD (+0x600) to preserve existing destination pixels */
	int preserve_dst = ((batch_flags & 1u) && !(batch_flags & 2u) &&
	    (fb_stride & 63u) == 0 && (target_gpu_va & 63ULL) == 0) ? 1 : 0;
	if (preserve_dst) {
		uint32_t *psrf = (uint32_t *)(wm + 0x740);
		dfm_put64((uint8_t *)psrf, 0, target_gpu_va);
		psrf[2] = fb_stride;
		psrf[3] = fb_stride * fb_h;

		uint32_t *ptex = (uint32_t *)(wm + 0x700);
		ptex[0] = df_g2_tex_tmpl[0];
		ptex[1] = (fb_w - 1u) | ((fb_h - 1u) << 16);
		ptex[2] = df_g2_tex_tmpl[2];
		dfm_put64((uint8_t *)ptex, 16, WVA + 0x740ULL);

		uint32_t *pvp = (uint32_t *)(wm + 0x780);
		pvp[0] = 0u; pvp[1] = 0u;
		pvp[2] = fbw_f32; pvp[3] = fbh_f32;
		pvp[4] = 0u; pvp[5] = 0x3f800000u; /* 1.0f */
		pvp[6] = 0u;
		pvp[7] = (fb_w - 1u) | ((fb_h - 1u) << 16);

		uint32_t *ppos = (uint32_t *)(wm + 0x7C0);
		ppos[0]  = 0u;      ppos[1]  = 0u;      ppos[2]  = 0x3f000000u; ppos[3]  = 0x3f800000u;
		ppos[4]  = fbw_f32; ppos[5]  = 0u;      ppos[6]  = 0x3f000000u; ppos[7]  = 0x3f800000u;
		ppos[8]  = 0u;      ppos[9]  = fbh_f32; ppos[10] = 0x3f000000u; ppos[11] = 0x3f800000u;
		ppos[12] = fbw_f32; ppos[13] = fbh_f32; ppos[14] = 0x3f000000u; ppos[15] = 0x3f800000u;

		uint32_t *pdcd = (uint32_t *)(wm + 0x600);
		pdcd[0] = 0x00000003u; /* 4 comps, 64b, clean_fragment_write=false */
		dfm_put64((uint8_t *)pdcd, 16,  WVA + 0x7C0ULL); /* position */
		dfm_put64((uint8_t *)pdcd, 32,  WVA + 0x700ULL); /* textures */
		dfm_put64((uint8_t *)pdcd, 40,  DF_G2_SAMP_TXF); /* samplers */
		dfm_put64((uint8_t *)pdcd, 56,  DF_G2_RSD_PRELOAD);
		dfm_put64((uint8_t *)pdcd, 96,  WVA + 0x780ULL); /* viewport */
		dfm_put64((uint8_t *)pdcd, 112, DF_G2_TLS);
	}

	/* 3. Pack N linked TILER_JOB descriptors (+0x1000 + i*512) */
	for (uint32_t i = 0; i < count; i++) {
		const struct df_mali_quad_desc *q = &quads[i];
		unsigned qoff = 0x1000u + i * 512u;
		uint8_t *qb = wm + qoff;
		uint64_t qva = WVA + qoff;
		for (unsigned k = DF_G2_TILER_JOB_SIZE; k < 512u; k++) qb[k] = 0;
		for (unsigned k = 0; k < DF_G2_TILER_JOB_SIZE; k++) {
			qb[k] = df_mali_g2_blob[DF_G2_OFF_TILER_TMPL + k];
		}

		/* Header: index = i+1, next = next TILER_JOB or 0 */
		uint32_t *tj = (uint32_t *)qb;
		tj[4] = (tj[4] & 0xffffu) | ((i + 1u) << 16);
		uint64_t next_va = (i + 1u < count) ? (WVA + 0x1000ULL + (uint64_t)(i + 1u) * 512ULL) : 0ULL;
		dfm_put64(qb, 24, next_va);
		dfm_put64(qb, DF_G2_TILER_TCTX_OFF, WVA + 0x300ULL);

		/* 4 screen-space vertices (+0x100) */
		uint32_t *vpos = (uint32_t *)(qb + 0x100);
		for (int v = 0; v < 4; v++) {
			vpos[v * 4 + 0] = q->pos_f32[v * 2 + 0];
			vpos[v * 4 + 1] = q->pos_f32[v * 2 + 1];
			vpos[v * 4 + 2] = 0x3f000000u; /* z = 0.5f */
			vpos[v * 4 + 3] = 0x3f800000u; /* w = 1.0f */
		}

		/* Per-quad viewport + scissor (+0x180) */
		uint32_t sx0 = q->sc_x0, sy0 = q->sc_y0, sx1 = q->sc_x1, sy1 = q->sc_y1;
		if (sx1 >= fb_w || sx1 < sx0) { sx0 = dirty_x0; sx1 = dirty_x1; }
		if (sy1 >= fb_h || sy1 < sy0) { sy0 = dirty_y0; sy1 = dirty_y1; }
		uint32_t *vp = (uint32_t *)(qb + 0x180);
		vp[0] = 0u; vp[1] = 0u;
		vp[2] = fbw_f32; vp[3] = fbh_f32;
		vp[4] = 0u; vp[5] = 0x3f800000u;
		vp[6] = sx0 | (sy0 << 16);
		vp[7] = sx1 | (sy1 << 16);

		/* Push uniforms (+0x140) permuted to match Mesa bi_opt_push_ubo FAU layout */
		uint32_t *push = (uint32_t *)(qb + 0x140);
		uint64_t rsd_va = DF_G2_RSD_SOLID_BLD;
		const uint16_t *poff = df_g2_push_off_SOLID;
		unsigned pcnt = DF_G2_PUSH_CNT_SOLID;
		uint32_t bmode = q->flags & 3u; /* 0=OPQ, 1=BLD(SrcOver), 2=ADD(Src+Dst) */
		if (q->kind == 1u) {
			rsd_va = (bmode == 0u) ? DF_G2_RSD_TEX_OPQ :
			         (bmode == 2u) ? DF_G2_RSD_TEX_ADD : DF_G2_RSD_TEX_BLD;
			poff = df_g2_push_off_TEX;
			pcnt = DF_G2_PUSH_CNT_TEX;
		} else if (q->kind == 2u) {
			rsd_va = (bmode == 0u) ? DF_G2_RSD_BLUR_OPQ : DF_G2_RSD_BLUR_BLD;
			poff = df_g2_push_off_BLUR;
			pcnt = DF_G2_PUSH_CNT_BLUR;
		} else {
			rsd_va = (bmode == 0u) ? DF_G2_RSD_SOLID_OPQ :
			         (bmode == 2u) ? DF_G2_RSD_SOLID_ADD : DF_G2_RSD_SOLID_BLD;
		}
		for (unsigned p = 0; p < pcnt; p++) {
			unsigned wi = poff[p] >> 2;
			push[p] = (wi < 16u) ? q->ubo_f32[wi] : 0u;
		}

		/* Valid 8-byte UNIFORM_BUFFER descriptor (+0x1D0) required because RSD.uniform_buffer_count == 1 */
		dfm_put64(qb, 0x1D0, ((qva + 0x140ULL) << DF_G2_UBO_PTR_LSHIFT) | DF_G2_UBO_ENTRIES4_BASE);

		/* DRAW descriptor inside TILER_JOB (+DF_G2_TILER_DRAW_OFF = +128) */
		uint8_t *draw = qb + DF_G2_TILER_DRAW_OFF;
		dfm_put64(draw, DF_G2_DRAW_OFF_POS,  qva + 0x100ULL); /* position */
		dfm_put64(draw, DF_G2_DRAW_OFF_UBO,  qva + 0x1D0ULL); /* uniform_buffers (valid entries=4) */
		dfm_put64(draw, DF_G2_DRAW_OFF_PUSH, qva + 0x140ULL); /* push_uniforms */
		dfm_put64(draw, DF_G2_DRAW_OFF_RSD,  rsd_va);         /* state (RSD + BLEND) */
		dfm_put64(draw, DF_G2_DRAW_OFF_VP,   qva + 0x180ULL); /* viewport */
		dfm_put64(draw, DF_G2_DRAW_OFF_TLS,  DF_G2_TLS);      /* thread_storage */

		if (q->kind != 0u) {
			if (!q->src_gpu_va || q->src_w == 0 || q->src_h == 0 || q->src_bpr < q->src_w) {
				return -3;
			}
			uint32_t *srf = (uint32_t *)(qb + 0x1C0);
			dfm_put64((uint8_t *)srf, 0, q->src_gpu_va);
			srf[2] = q->src_bpr;
			srf[3] = q->src_bpr * q->src_h;

			uint32_t fmt_idx = (q->src_fmt < 4u) ? q->src_fmt : 0u;
			uint32_t *tex = (uint32_t *)(qb + 0x1A0);
			tex[0] = df_g2_tex_tmpls[fmt_idx][0];
			tex[1] = (q->src_w - 1u) | ((q->src_h - 1u) << 16);
			tex[2] = df_g2_tex_tmpls[fmt_idx][2];
			dfm_put64((uint8_t *)tex, 16, qva + 0x1C0ULL);

			dfm_put64(draw, DF_G2_DRAW_OFF_TEX,  qva + 0x1A0ULL);
			dfm_put64(draw, DF_G2_DRAW_OFF_SAMP, (q->flags & 4u) ? DF_G2_SAMP_NEAREST : DF_G2_SAMP_LINEAR);
		} else {
			dfm_put64(draw, DF_G2_DRAW_OFF_TEX,  0ULL);
			dfm_put64(draw, DF_G2_DRAW_OFF_SAMP, 0ULL);
		}
	}

	/* 4. FRAGMENT job (+0x000) + MFBD (+0x100) + RT0 (+0x180) */
	uint32_t *fbd = (uint32_t *)(wm + 0x100);
	uint32_t *rt  = fbd + 32;
	if (preserve_dst) {
		fbd[0] = 1u; /* Pre Frame 0 = Always */
		dfm_put64((uint8_t *)fbd, 24, WVA + 0x600ULL);
	}
	dfm_put64((uint8_t *)fbd, 16, WVA + 0x500ULL); /* sample_locations */
	fbd[8]  = (fb_w - 1u) | ((fb_h - 1u) << 16);
	fbd[9]  = dirty_x0 | (dirty_y0 << 16);
	fbd[10] = dirty_x1 | (dirty_y1 << 16);
	fbd[11] = (8u << 9) | (1u << 24);              /* 16x16 tiles, 1 RT, 1 KB/tile */
	fbd[12] = (batch_flags & 2u) ? (1u << 29) : 0u; /* Empty Tile Write Enable on CLEAR */
	dfm_put64((uint8_t *)fbd, 56, WVA + 0x300ULL); /* tiler_ctx */

	rt[0] = (1u << 26);                            /* R8G8B8A8 internal */
	rt[1] = 1u | (19u << 3) | (2u << 8) |
	    ((2u | (1u << 3) | (0u << 6) | (3u << 9)) << 16) | (1u << 31);
	dfm_put64((uint8_t *)rt, 32, target_gpu_va);
	rt[10] = fb_stride;
	rt[11] = fb_stride * fb_h;
	if (batch_flags & 2u) {
		uint32_t cr = (clear_argb >> 16) & 0xffu;
		uint32_t cg = (clear_argb >> 8) & 0xffu;
		uint32_t cb = clear_argb & 0xffu;
		uint32_t ca = (clear_argb >> 24) & 0xffu;
		rt[12] = cr | (cg << 8) | (cb << 16) | (ca << 24);
	}

	uint32_t *fj = (uint32_t *)(wm + 0x000);
	fj[4] = 1u | (9u << 1) | (1u << 16);           /* 64-bit FRAGMENT, index 1 */
	fj[8] = (dirty_x0 >> 4) | ((dirty_y0 >> 4) << 16);
	fj[9] = (dirty_x1 >> 4) | ((dirty_y1 >> 4) << 16);
	dfm_put64((uint8_t *)fj, 40, (WVA + 0x100ULL) | 1ULL);

	/* Clean target surface & descriptor/heap caches before submitting to Mali */
	if (target_kva && target_alloc_sz) {
		uint32_t cy0 = dirty_y0 & ~15u;
		uint32_t cy1 = (dirty_y1 | 15u);
		if (cy1 >= fb_h) cy1 = fb_h - 1u;
		uint64_t row_off = (uint64_t)cy0 * fb_stride;
		uint64_t row_len = (uint64_t)(cy1 - cy0 + 1u) * fb_stride;
		if (row_off < target_alloc_sz) {
			if (row_off + row_len > target_alloc_sz) row_len = target_alloc_sz - row_off;
			dfm_clean((const uint8_t *)target_kva + row_off, row_len);
		}
	}
	dfm_clean(wm, work_used);
	dfm_clean(dfm_g2_heap, 0x10000u);

	/* 5. Run JS1 TILER chain */
	uint64_t t0 = mach_absolute_time();
	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, 0xffffffffu);
	uint64_t tj0_va = WVA + 0x1000ULL;
	dfm_w(dfm_gpu, JS1 + JS_HEAD_NEXT_LO, (uint32_t)tj0_va);
	dfm_w(dfm_gpu, JS1 + JS_HEAD_NEXT_HI, (uint32_t)(tj0_va >> 32));
	dfm_w(dfm_gpu, JS1 + JS_AFFINITY_NEXT_LO, 0x3u);
	dfm_w(dfm_gpu, JS1 + JS_AFFINITY_NEXT_HI, 0u);
	dfm_w(dfm_gpu, JS1 + JS_CONFIG_NEXT, 0u | (3u << 8) | (3u << 12) | (8u << 16));
	dfm_w(dfm_gpu, JS1 + JS_COMMAND_NEXT, 1u);
	uint32_t raw_t = 0;
	int rc_t = dfm_wait_job(1u << 1, 1u << 17, &raw_t);
	uint64_t t1 = mach_absolute_time();
	dfm_clean(wm + 0x1000, 64);
	uint32_t exc_t = *(uint32_t *)(wm + 0x1000);
	int ok_t = (rc_t == 0) && (raw_t & (1u << 1)) && !(raw_t & (1u << 17)) && (exc_t == 1u);
	if (!ok_t) {
		printf("mali: G2 TILER FAIL cnt=%u raw=0x%x exc=0x%x js1=0x%x mmu=0x%x fault=0x%x @0x%x%08x\n",
		    count, raw_t, exc_t, dfm_r(dfm_gpu, JS1 + JS_STATUS),
		    dfm_r(dfm_gpu, MMU_IRQ_RAWSTAT), dfm_r(dfm_gpu, AS0 + AS_FAULTSTATUS),
		    dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_HI), dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_LO));
		dfm_w(dfm_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
		(void)dfm_as_cmd(1 /* UPDATE */);
		return -10;
	}

	/* 6. Run JS0 FRAGMENT job */
	dfm_w(dfm_gpu, JOB_IRQ_CLEAR, (1u << 0) | (1u << 16));
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_LO, (uint32_t)WVA);
	dfm_w(dfm_gpu, JS0 + JS_HEAD_NEXT_HI, (uint32_t)(WVA >> 32));
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_LO, 0x3u);
	dfm_w(dfm_gpu, JS0 + JS_AFFINITY_NEXT_HI, 0u);
	dfm_w(dfm_gpu, JS0 + JS_CONFIG_NEXT, 0u | (3u << 8) | (3u << 12) | (8u << 16));
	dfm_w(dfm_gpu, JS0 + JS_COMMAND_NEXT, 1u);
	uint32_t raw_f = 0;
	int rc_f = dfm_wait_job(1u << 0, 1u << 16, &raw_f);
	uint64_t t2 = mach_absolute_time();
	dfm_clean(fj, 64);
	if (target_kva && target_alloc_sz) {
		uint32_t cy0 = dirty_y0 & ~15u;
		uint32_t cy1 = (dirty_y1 | 15u);
		if (cy1 >= fb_h) cy1 = fb_h - 1u;
		uint64_t row_off = (uint64_t)cy0 * fb_stride;
		uint64_t row_len = (uint64_t)(cy1 - cy0 + 1u) * fb_stride;
		if (row_off < target_alloc_sz) {
			if (row_off + row_len > target_alloc_sz) row_len = target_alloc_sz - row_off;
			dfm_clean((const uint8_t *)target_kva + row_off, row_len);
		}
	}
	uint32_t t_us = (uint32_t)((t1 - t0) / 13ULL);
	uint32_t f_us = (uint32_t)((t2 - t1) / 13ULL);
	if (out_tiler_us) *out_tiler_us = t_us;
	if (out_frag_us)  *out_frag_us  = f_us;
	int ok_f = (rc_f == 0) && (raw_f & 1u) && !(raw_f & (1u << 16)) && (fj[0] == 1u);
	uint32_t mmu_st = dfm_r(dfm_gpu, MMU_IRQ_RAWSTAT);
	dfm_g2_batches++;
	if (!ok_f || dfm_g2_batches <= 8) {
		printf("mali: G2 batch #%u %s quads=%u tiler=%u us frag=%u us raw_f=0x%x exc_f=0x%x irq=%u js0=0x%x mmu=0x%x fault=0x%x @0x%x%08x\n",
		    dfm_g2_batches, ok_f ? "ok" : "FAIL", count, t_us, f_us, raw_f, fj[0], dfm_irq_cnt,
		    dfm_r(dfm_gpu, JS0 + JS_STATUS), mmu_st,
		    dfm_r(dfm_gpu, AS0 + AS_FAULTSTATUS), dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_HI),
		    dfm_r(dfm_gpu, AS0 + AS_FAULTADDR_LO));
		if (!ok_f) {
			printf("mali: G2 FAIL dst=0x%llx %ux%u bpr=%u fl=0x%x dirty=(%u,%u)-(%u,%u)\n",
			    target_gpu_va, fb_w, fb_h, fb_stride, batch_flags, dirty_x0, dirty_y0, dirty_x1, dirty_y1);
			for (uint32_t qi = 0; qi < count && qi < 4u; qi++) {
				printf("  q[%u] k=%u fl=0x%x src=0x%llx %ux%u bpr=%u fmt=%u sc=(%u,%u)-(%u,%u)\n",
				    qi, quads[qi].kind, quads[qi].flags, quads[qi].src_gpu_va,
				    quads[qi].src_w, quads[qi].src_h, quads[qi].src_bpr, quads[qi].src_fmt,
				    quads[qi].sc_x0, quads[qi].sc_y0, quads[qi].sc_x1, quads[qi].sc_y1);
			}
		}
	}
	if (!ok_f || mmu_st != 0) {
		dfm_w(dfm_gpu, MMU_IRQ_CLEAR, 0xffffffffu);
		(void)dfm_as_cmd(1 /* UPDATE */);
	}
	return ok_f ? 0 : -11;
}

void df_mali_get_stats(uint32_t *gpu_id, uint32_t *gpu_mhz, uint32_t *armed,
    uint32_t *irq_cnt, uint32_t *comp_frames, uint32_t *g1_jobs);
void
df_mali_get_stats(uint32_t *gpu_id, uint32_t *gpu_mhz, uint32_t *armed,
    uint32_t *irq_cnt, uint32_t *comp_frames, uint32_t *g1_jobs)
{
	if (gpu_id)      *gpu_id      = dfm_gpu_id;
	if (gpu_mhz)     *gpu_mhz     = df_power_get_gpu_mhz();
	if (armed)       *armed       = (uint32_t)(dfm_comp_state > 0 ? dfm_comp_state : 0);
	if (irq_cnt)     *irq_cnt     = dfm_irq_cnt;
	if (comp_frames) *comp_frames = dfm_comp_frames;
	if (g1_jobs)     *g1_jobs     = dfm_g1_jobs;
}
