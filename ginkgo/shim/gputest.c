/*
 * GPUTEST: can we power and clock the Adreno 610 (SM6125 "trinket") and talk
 * to its registers, without Linux? Step 1 of the GPU investigation.
 *
 * Sources: LineageOS sm6125 gpucc-trinket.c (GPU CC offsets), mainline
 * gcc-sm6125.c (GCC GPU branches), Linux a6xx_gpu.c / adreno_device.c
 * (A610: chip id 0x06010000, SQE a630_sqe.fw, zap a610_zap.mdt, no GMU).
 *
 * Steps (each announced on screen first, so a hang shows where it stopped):
 *   1. GCC: gpu_cfg_ahb, gpu_memnoc_gfx, gpu_snoc_dvm branches; GPLL0 taps
 *   2. GPU CC: ahb, crc_ahb, cx_snoc_dvm, cxo, smmu vote; CX then GX GDSC on
 *   3. core clock gx_gfx3d_clk_src from GPLL0 (600 MHz) / 3 = 200 MHz; the
 *      GPU PLLs are left alone
 *   4. read RBBM_STATUS, write/read CP_SCRATCH(0), run the CP perf counter
 */
#include <stdint.h>
#include "console.h"

#define GCC		0x01400000UL
#define GPUCC		0x05990000UL
#define GPU		0x05900000UL

#define A6XX(r)		(GPU + 4UL * (r))
#define RBBM_STATUS		0x210
#define RBBM_CLOCK_CNTL		0x0ae
#define RBBM_PERFCTR_CNTL	0x500
#define RBBM_PERFCTR_CP0_LO	0x400
#define CP_PERFCTR_CP_SEL0	0x8d0
#define CP_SCRATCH0		0x883

static inline uint32_t rd(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uintptr_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t ticks(void)
{
	uint64_t v;
	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v));
	return v;
}

static void udelay(unsigned us)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	uint64_t end = ticks() + f / 1000000 * us;
	while (ticks() < end)
		;
}

/* Branch CBCR: bit 0 enable, bit 31 CLK_OFF. Returns the final CBCR. */
static uint32_t branch_on(uintptr_t cbcr)
{
	wr(cbcr, rd(cbcr) | 1);
	for (int i = 0; i < 1000 && (rd(cbcr) & (1u << 31)); i++)
		udelay(10);
	return rd(cbcr);
}

/* GDSCR: bit 0 SW_COLLAPSE (1 = off), bit 31 PWR_ON. */
static uint32_t gdsc_on(uintptr_t gdscr)
{
	/* power-cycle: collapse first so it comes up with the clocks running */
	wr(gdscr, rd(gdscr) | 1u);
	for (int i = 0; i < 1000 && (rd(gdscr) & (1u << 31)); i++)
		udelay(10);
	udelay(100);
	wr(gdscr, rd(gdscr) & ~1u);
	for (int i = 0; i < 1000 && !(rd(gdscr) & (1u << 31)); i++)
		udelay(10);
	return rd(gdscr);
}

static int gpu_power(void)
{
	con_str("STEP", "1 GCC gpu clocks");
	wr(GCC + 0x79004, rd(GCC + 0x79004) | (1u << 15) | (1u << 16));
	uint32_t c0 = branch_on(GCC + 0x36004);	/* gcc_gpu_cfg_ahb */
	uint32_t c1 = branch_on(GCC + 0x3600c);	/* gcc_gpu_memnoc_gfx */
	uint32_t c2 = branch_on(GCC + 0x36018);	/* gcc_gpu_snoc_dvm_gfx */
	con_hex2("GCC", "ahb=", c0, "memnoc=", c1);
	con_hex2("GCC", "snoc=", c2, "vote=", rd(GCC + 0x79004));
	/*
	 * Qualcomm GDSCs need the domain's clocks running when they power up so
	 * the reset synchronisers clear: enable the GPU AXI (bimc_gpu_axi), qmip
	 * and throttle_xo, and the GPU CC branches, before (re)powering CX/GX.
	 */
	wr(GCC + 0x71154, rd(GCC + 0x71154) | 1);
	wr(GCC + 0x7900c, rd(GCC + 0x7900c) | (1u << 4));
	wr(GCC + 0x36044, rd(GCC + 0x36044) | 1);
	con_hex2("AXI", "bimc_gpu=", rd(GCC + 0x71154), "xo=", rd(GCC + 0x36044));
	/* KGSL alt_mem_iface_clk = GCC_SYS_NOC_COMPUTE_SF_AXI_CLK (0x1050c, CLK_IS_CRITICAL):
	 * the GPU/CDSP compute NoC path into BIMC */
	uint32_t sf0 = rd(GCC + 0x1050c);
	uint32_t sf1 = branch_on(GCC + 0x1050c);
	con_hex2("SF AXI", "was=", sf0, "now=", sf1);

	con_str("STEP", "2 GPU CC + GDSC");
	con_hex2("GPUCC", "ahb=", rd(GPUCC + 0x1078), "cxgdsc=", rd(GPUCC + 0x106c));
	branch_on(GPUCC + 0x1078);			/* gpu_cc_ahb */
	branch_on(GPUCC + 0x107c);			/* crc_ahb */
	branch_on(GPUCC + 0x108c);			/* cx_snoc_dvm */
	branch_on(GPUCC + 0x109c);			/* cxo */
	wr(GPUCC + 0x5000, rd(GPUCC + 0x5000) | 1);	/* hlos1 vote gpu smmu */
	branch_on(GPUCC + 0x1098);			/* cx_gmu */
	wr(GPUCC + 0x1020, (rd(GPUCC + 0x1020) & ~0x71fu) | (5u << 8) | (2 * 3 - 1));
	wr(GPUCC + 0x101c, rd(GPUCC + 0x101c) | 1);
	for (int i = 0; i < 1000 && (rd(GPUCC + 0x101c) & 1); i++)
		udelay(10);
	uint32_t cx = gdsc_on(GPUCC + 0x106c);
	uint32_t gx = gdsc_on(GPUCC + 0x100c);
	branch_on(GPUCC + 0x1054);			/* gx_gfx3d once GX is up */
	con_hex2("GDSC", "cx=", cx, "gx=", gx);
	if (!(cx & (1u << 31)) || !(gx & (1u << 31))) {
		con_str("STOP", "GDSC did not power on");
		return 0;
	}

	con_str("STEP", "3 core clock 200 MHz");
	/* gx_gfx3d_clk_src: CMD 0x101c, CFG 0x1020; parent 5 = GPLL0 main, div 3 */
	con_hex2("RCG", "cmd=", rd(GPUCC + 0x101c), "cfg=", rd(GPUCC + 0x1020));
	wr(GPUCC + 0x1020, (rd(GPUCC + 0x1020) & ~0x71fu) | (5u << 8) | (2 * 3 - 1));
	wr(GPUCC + 0x101c, rd(GPUCC + 0x101c) | 1);	/* UPDATE */
	for (int i = 0; i < 1000 && (rd(GPUCC + 0x101c) & 1); i++)
		udelay(10);
	uint32_t g3 = branch_on(GPUCC + 0x1054);	/* gx_gfx3d */
	uint32_t c3 = branch_on(GPUCC + 0x10a4);	/* cx_gfx3d */
	con_hex2("RCG", "cmd=", rd(GPUCC + 0x101c), "cfg=", rd(GPUCC + 0x1020));
	con_hex2("CORE", "gx=", g3, "cx=", c3);
	udelay(1000);
	return 1;
}

void gpu_test(void)
{
	con_clear(BLUE);
	con_str("GPUTEST", "Adreno 610 power-up");
	if (!gpu_power())
		return;

	con_str("STEP", "4 GPU registers");
	con_hex2("RBBM", "status=", rd(A6XX(RBBM_STATUS)), "clkcntl=", rd(A6XX(RBBM_CLOCK_CNTL)));
	wr(A6XX(CP_SCRATCH0), 0x12345678);
	uint32_t s0 = rd(A6XX(CP_SCRATCH0));
	wr(A6XX(CP_SCRATCH0), 0xa5a55a5a);
	uint32_t s1 = rd(A6XX(CP_SCRATCH0));
	con_hex2("SCRATCH", "w1=", s0, "w2=", s1);
	con_str(s0 == 0x12345678 && s1 == 0xa5a55a5a ? "SCRATCH" : "SCRATCH",
		s0 == 0x12345678 && s1 == 0xa5a55a5a ? "OK: registers writable" : "BAD");

	wr(A6XX(RBBM_PERFCTR_CNTL), 1);
	wr(A6XX(CP_PERFCTR_CP_SEL0), 0);		/* PERF_CP_ALWAYS_COUNT */
	uint32_t p0 = rd(A6XX(RBBM_PERFCTR_CP0_LO));
	udelay(10000);
	uint32_t p1 = rd(A6XX(RBBM_PERFCTR_CP0_LO));
	con_hex2("CYCLES", "t0=", p0, "t10ms=", p1);
	con_hex2("CYCLES", "delta=", p1 - p0, "MHz~=", (p1 - p0) / 10000);
	con_str("GPUTEST", "done");
}

/*
 * GPUSMMU: power the GPU, then dump its own SMMU (kgsl-iommu @ 0x59a0000,
 * ARM SMMUv2: sCR0 0x0, sIDR0/1 0x20/0x24, SMRn 0x800, S2CRn 0xc00; context
 * banks start after the global space). Last, try RBBM_SECVID_TRUST_CNTL = 0
 * (Linux does that when no zap shader can be loaded; may be blocked).
 */
#define GSMMU		0x059a0000UL
#define RBBM_SECVID_TRUST_CNTL	0xf400

void gpu_smmu_test(void)
{
	con_clear(BLUE);
	con_str("GPUSMMU", "Adreno 610 IOMMU state");
	if (!gpu_power())
		return;
	/*
	 * kgsl_smmu is "qcom,skip-init": hyp/TZ own the global space (reading
	 * sCR0 hung the phone). KGSL only touches the context banks, CB0 at
	 * +0x8000 (gfx3d_user "qcom,gpu-offset" 0xa8000 from the GPU base).
	 */
	con_str("STEP", "5 GPU SMMU context banks");
	for (uint32_t c = 0; c < 3; c++) {
		uintptr_t cb = GSMMU + 0x8000 + 0x1000 * c;
		char lbl[8] = { 'C', 'B', "0123456789"[c], 0, 0, 0, 0, 0 };
		con_str("READ", lbl);
		con_hex2(lbl, "sctlr=", rd(cb + 0x0), "tcr=", rd(cb + 0x30));
		con_hex2(lbl, "ttbr0=", rd(cb + 0x20), "hi=", rd(cb + 0x24));
		con_hex2(lbl, "fsr=", rd(cb + 0x58), "far=", rd(cb + 0x60));
	}
	con_str("STEP", "6 SECVID_TRUST_CNTL");
	con_hex2("SECVID", "was=", rd(A6XX(RBBM_SECVID_TRUST_CNTL)), "", 0);
	wr(A6XX(RBBM_SECVID_TRUST_CNTL), 0);
	udelay(100);
	con_hex2("SECVID", "now=", rd(A6XX(RBBM_SECVID_TRUST_CNTL)), "", 0);
	con_str("GPUSMMU", "done");
}

int gpu_power_public(void);
int gpu_power_public(void)
{
	return gpu_power();
}
