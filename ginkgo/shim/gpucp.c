/*
 * GPUCP: start the Adreno 610 command processor from bare metal and make it
 * execute our packets. Step 2 of the GPU investigation.
 *
 *  - power + clocks as GPUTEST (gpu_power() in gputest.c)
 *  - the a6xx hw_init subset Linux uses for A610 (no HWCG, no protect)
 *  - SQE microcode (a630_sqe.fw minus its 4-byte header) and a 32 KB ring
 *    at TEST_PA; CP_RB_CNTL as MSM_GPU_RB_CNTL_DEFAULT | NO_UPDATE
 *  - ring: CP_ME_INIT (Linux a6xx_cp_init), CP_MEM_WRITE 0xc0ffee01
 *  - zap shader a610_zap via TZ: PAS 13 init_image(metadata = .mdt),
 *    segments into pil_gpu_mem 0x57115000, auth_and_reset; then
 *    CP_SET_SECURE_MODE 0 and CP_MEM_WRITE 0xc0ffee02
 * GPU addresses are physical: the GPU SMMU CB0 reads SCTLR.M = 0.
 * Firmware is linked in from ~/ginkgo-ios/gpu-fw (build.sh, never in git).
 */
#include <stdint.h>
#include "console.h"
#include "out/gpufw.h"

#define GPU		0x05900000UL
#define A6XX(r)		(GPU + 4UL * (r))
#define BUF		0xA0000000UL	/* free RAM (stock DT reserved-memory) */
#define SQE_PA		(BUF + 0x00000)
#define RING_PA		(BUF + 0x20000)
#define DATA_PA		(BUF + 0x30000)
#define MDATA_PA	(BUF + 0x40000)	/* 4K aligned, uncached (MMU off) */
#define ZAP_REGION	0x57115000UL
#define ZAP_SIZE	0x2000UL

/* a6xx.xml.h (Linux v6.8) */
#define CP_RB_BASE		0x800
#define CP_RB_CNTL		0x802
#define CP_RB_RPTR		0x806
#define CP_RB_WPTR		0x807
#define CP_SQE_CNTL		0x808
#define CP_HW_FAULT		0x821
#define CP_SQE_INSTR_BASE	0x830
#define CP_ADDR_MODE_CNTL	0x842
#define CP_PROTECT_CNTL		0x84f
#define CP_ROQ_THRESHOLDS_1	0x8c1
#define CP_ROQ_THRESHOLDS_2	0x8c2
#define CP_MEM_POOL_SIZE	0x8c3
#define CP_MEM_POOL_DBG_ADDR	0x90e
#define CP_AHB_CNTL		0x98d
#define PC_DBG_ECO_CNTL		0x9e00
#define RBBM_GBIF_CLIENT_QOS	0x011
#define RBBM_GBIF_HALT		0x016
#define RBBM_INT_0_STATUS	0x201
#define RBBM_STATUS		0x210
#define GBIF_QSB_SIDE0		0x3c03
#define GBIF_HALT		0x3c45
#define SECVID_TRUST_CNTL	0xf400
#define SECVID_TSB_TRUSTED_BASE	0xf800
#define SECVID_TSB_TRUSTED_SIZE	0xf802
#define SECVID_TSB_CNTL		0xf803
#define UCHE_WRITE_RANGE_MAX	0xe05
#define UCHE_WRITE_THRU_BASE	0xe07
#define UCHE_TRAP_BASE		0xe09
#define UCHE_GMEM_RANGE_MIN	0xe0b
#define UCHE_GMEM_RANGE_MAX	0xe0d
#define UCHE_CACHE_WAYS		0xe17
#define UCHE_FILTER_CNTL	0xe18

/* adreno_pm4.xml.h */
#define CP_ME_INIT		72
#define CP_MEM_WRITE		61
#define CP_SET_SECURE_MODE	102

static const uint16_t addr_mode_regs[12] = {
	0x842, 0xc01, 0x8601, 0x8e05, 0x9e01, 0xbe05, 0xa601, 0x9601,
	0xe00, 0xae01, 0xb601, 0xf810,
};

static inline uint32_t rd(uintptr_t a) { return *(volatile uint32_t *)a; }
static inline void wr(uintptr_t a, uint32_t v)
{
	*(volatile uint32_t *)a = v;
	__asm__ volatile("dsb sy" ::: "memory");
}
static inline void wr64(uint32_t r, uint64_t v)
{
	wr(A6XX(r), (uint32_t)v);
	wr(A6XX(r + 1), (uint32_t)(v >> 32));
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

static uint32_t parity(uint32_t v)
{
	return (0x9669 >> (0xf & (v ^ (v >> 4) ^ (v >> 8) ^ (v >> 12) ^ (v >> 16) ^
				   (v >> 20) ^ (v >> 24) ^ (v >> 28)))) & 1;
}

static uint32_t pkt7(uint32_t op, uint32_t cnt)
{
	return 0x70000000u | cnt | (parity(cnt) << 15) | ((op & 0x7f) << 16) | (parity(op) << 23);
}

static volatile uint32_t *ring = (volatile uint32_t *)RING_PA;
static uint32_t wptr;

static void emit(uint32_t v) { ring[wptr++] = v; }

/* Submit and wait until the CP has read everything (RPTR == WPTR). */
static int kick(const char *tag)
{
	__asm__ volatile("dsb sy" ::: "memory");
	wr(A6XX(CP_RB_WPTR), wptr);
	uint32_t r = 0;
	for (int i = 0; i < 200; i++) {		/* 200 ms */
		r = rd(A6XX(CP_RB_RPTR));
		if (r == wptr)
			break;
		udelay(1000);
	}
	con_hex2(tag, "rptr=", r, "wptr=", wptr);
	con_hex2(tag, "rbbm=", rd(A6XX(RBBM_STATUS)), "fault=", rd(A6XX(CP_HW_FAULT)));
	con_hex2(tag, "int0=", rd(A6XX(RBBM_INT_0_STATUS)), "sqe=", rd(A6XX(CP_SQE_CNTL)));
	/* GPU SMMU context bank 0 fault status / address */
	con_hex2(tag, "cb0fsr=", rd(0x059a8000UL + 0x58), "far=", rd(0x059a8000UL + 0x60));
	con_hex2(tag, "cb1fsr=", rd(0x059a9000UL + 0x58), "far=", rd(0x059a9000UL + 0x60));
	return r == wptr;
}

/* ---- Qualcomm SCM (SMCCC: x0 = 0x42000000 | svc << 8 | cmd, x1 = arginfo) ---- */
static uint64_t scm(uint32_t svc, uint32_t cmd, uint32_t arginfo,
		    uint64_t a0, uint64_t a1, uint64_t a2, uint64_t *r1)
{
	register uint64_t x0 __asm__("x0");
	register uint64_t x1 __asm__("x1");
	register uint64_t x2 __asm__("x2");
	register uint64_t x3 __asm__("x3");
	register uint64_t x4 __asm__("x4");
	register uint64_t x5 __asm__("x5");
	register uint64_t x6 __asm__("x6");
	for (int tries = 0; tries < 50; tries++) {
		x0 = 0x42000000u | (svc << 8) | cmd;
		x1 = arginfo;
		x2 = a0;
		x3 = a1;
		x4 = a2;
		x5 = 0;
		x6 = 0;
		__asm__ volatile("smc #0"
				 : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6)
				 :
				 : "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14",
				   "x15", "x16", "x17", "memory");
		if (x0 == 1) {			/* QCOM_SCM_INTERRUPTED: resume */
			continue;
		}
		if ((int64_t)x0 == -12) {		/* QCOM_SCM_V2_EBUSY */
			udelay(30000);
			continue;
		}
		break;
	}
	if (r1)
		*r1 = x1;
	return x0;
}

#define PAS_ID		13
#define SVC_PIL		0x02
#define PAS_INIT	0x01
#define PAS_MEM_SETUP	0x02
#define PAS_AUTH_RESET	0x05
#define ARGS(n, t1)	((n) | ((t1) << 6))	/* arg1 type in bits 7:6; VAL=0 RO=1 RW=2 */

struct elf32_phdr {
	uint32_t type, offset, vaddr, paddr, filesz, memsz, flags, align;
};

static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }

static void copy(uintptr_t dst, const uint8_t *src, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		*(volatile uint8_t *)(dst + i) = src[i];
}

static int zap_load(void)
{
	const uint8_t *e = a610_zap_elf;
	if (le32(e) != 0x464c457f || e[4] != 1) {
		con_str("ZAP", "not an ELF32");
		return -1;
	}
	uint32_t phoff = le32(e + 28), phnum = e[44] | e[45] << 8;
	uint32_t minpa = 0xffffffffu, maxpa = 0;
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *p = e + phoff + 32 * i;
		uint32_t type = le32(p), pa = le32(p + 12), mem = le32(p + 20);
		uint32_t fl = le32(p + 24);
		char lbl[8] = { 'P', 'H', "0123456789"[i], 0, 0, 0, 0, 0 };
		con_hex2(lbl, "pa=", pa, "mem=", mem);
		con_hex2(lbl, "type=", type, "flags=", fl);
		if (type == 1 && mem) {
			if (pa < minpa)
				minpa = pa;
			if (pa + mem > maxpa)
				maxpa = pa + mem;
		}
	}
	if (minpa == 0xffffffffu || maxpa - minpa > ZAP_SIZE) {
		con_hex2("ZAP", "span=", maxpa - minpa, "max=", ZAP_SIZE);
		return -1;
	}
	/* metadata = the .mdt (ELF header + program headers + hash segment) */
	copy(MDATA_PA, a610_zap_mdt, a610_zap_mdt_len);
	uint64_t r1 = 0;
	uint64_t rc = scm(SVC_PIL, PAS_INIT, ARGS(2, 2), PAS_ID, MDATA_PA, 0, &r1);
	con_hex2("PAS INIT", "x0=", (uint32_t)rc, "x1=", (uint32_t)r1);
	if (rc || r1)
		return -1;
	/* segments, relocated into the zap carve-out */
	for (uint32_t i = 0; i < phnum; i++) {
		const uint8_t *p = e + phoff + 32 * i;
		uint32_t type = le32(p), off = le32(p + 4), pa = le32(p + 12);
		uint32_t fsz = le32(p + 16), mem = le32(p + 20);
		if (type != 1 || !mem)
			continue;
		uintptr_t dst = ZAP_REGION + (pa - minpa);
		for (uint32_t j = 0; j < mem; j++)
			*(volatile uint8_t *)(dst + j) = j < fsz ? e[off + j] : 0;
	}
	if (minpa != ZAP_REGION) {
		/* mdt_loader: max_addr = ALIGN(p_paddr + p_memsz, SZ_4K) */
		uint32_t span = ((maxpa + 0xfff) & ~0xfffu) - minpa;
		rc = scm(SVC_PIL, PAS_MEM_SETUP, ARGS(3, 0), PAS_ID, ZAP_REGION, span, &r1);
		con_hex2("PAS MEM", "x0=", (uint32_t)rc, "x1=", (uint32_t)r1);
		if (rc || r1)
			return -1;
	}
	rc = scm(SVC_PIL, PAS_AUTH_RESET, ARGS(1, 0), PAS_ID, 0, 0, &r1);
	con_hex2("PAS AUTH", "x0=", (uint32_t)rc, "x1=", (uint32_t)r1);
	return (rc || r1) ? -1 : 0;
}

/*
 * GPU SMMU context bank 0 (kgsl gfx3d_user, 0x059a8000): AArch64 stage-1,
 * 4K granule, 32-bit VA (T0SZ 32, walk starts at level 1), identity map of
 * 0x40000000-0xffffffff in 1 GB blocks (normal WB, inner shareable).
 * ARM SMMUv2 CB registers: SCTLR 0x0, TCR2 0x10, TTBR0 0x20, TCR 0x30,
 * MAIR0 0x38, FSR 0x58, FAR 0x60, FSYNR0 0x68, TLBIALL 0x618,
 * TLBSYNC 0x7f0, TLBSTATUS 0x7f4. The global CBAR/S2CR (hyp-owned) are
 * not touched.
 */
#define GCB0		0x059a8000UL
#define PGT_PA		(BUF + 0x50000)

static void gpu_smmu_cb0(void)
{
	volatile uint64_t *l1 = (volatile uint64_t *)PGT_PA;
	for (int i = 0; i < 512; i++)
		l1[i] = 0;
	for (uint64_t i = 1; i < 4; i++)
		l1[i] = (i << 30) | 0x741;	/* block, AttrIndx 0, AP 01, SH inner, AF */
	__asm__ volatile("dsb sy" ::: "memory");
	con_hex2("CB0 was", "sctlr=", rd(GCB0 + 0x0), "tcr=", rd(GCB0 + 0x30));
	wr(GCB0 + 0x0, 0);				/* off while reprogramming */
	wr(GCB0 + 0x38, 0x000004ff);			/* MAIR0: attr0 normal WB, attr1 device */
	wr(GCB0 + 0x3c, 0);
	wr(GCB0 + 0x10, 0x1);				/* TCR2: PASize 36 bit */
	/* TCR: T0SZ 32, IRGN0 WB(1), ORGN0 WB(1), SH0 inner(3), TG0 4K, EPD1 */
	wr(GCB0 + 0x30, 32 | (1u << 8) | (1u << 10) | (3u << 12) | (1u << 23));
	wr(GCB0 + 0x20, (uint32_t)PGT_PA);
	wr(GCB0 + 0x24, 0);
	wr(GCB0 + 0x58, 0xffffffff);			/* clear FSR */
	wr(GCB0 + 0x618, 0);				/* TLBIALL */
	wr(GCB0 + 0x7f0, 0);				/* TLBSYNC */
	for (int i = 0; i < 1000 && (rd(GCB0 + 0x7f4) & 1); i++)
		udelay(10);
	wr(GCB0 + 0x0, 1u | (1u << 5));			/* M, CFRE */
	udelay(100);
	con_hex2("CB0 now", "sctlr=", rd(GCB0 + 0x0), "tcr=", rd(GCB0 + 0x30));
	con_hex2("CB0 now", "ttbr0=", rd(GCB0 + 0x20), "tlbst=", rd(GCB0 + 0x7f4));
}

extern int gpu_power_public(void);

void gpu_cp_test(void)
{
	con_clear(BLUE);
	con_str("GPUCP", "Adreno 610 command processor");
	if (!gpu_power_public())
		return;

	/* The rest of the GPU CC branches (rbbmtimer/gmu/aon candidates), GMU clock 200 MHz. */
	con_str("STEP", "extra GPU CC clocks");
	uintptr_t cc = 0x05990000UL;
	wr(cc + 0x1124, (rd(cc + 0x1124) & ~0x71fu) | (5u << 8) | (2 * 3 - 1));	/* gmu RCG cfg: GPLL0 / 3 */
	wr(cc + 0x1120, rd(cc + 0x1120) | 1);
	udelay(100);
	static const uint16_t br[6] = { 0x1004, 0x1088, 0x1090, 0x1098, 0x10a4, 0x109c };
	for (int i = 0; i < 6; i++) {
		wr(cc + br[i], rd(cc + br[i]) | 1);
		udelay(50);
	}
	con_hex2("CC", "aon=", rd(cc + 0x1004), "apb=", rd(cc + 0x1088));
	con_hex2("CC", "sleep=", rd(cc + 0x1090), "gmu=", rd(cc + 0x1098));
	con_hex2("CC", "cxgfx=", rd(cc + 0x10a4), "gmurcg=", rd(cc + 0x1124));

	/*
	 * KGSL "mem_clk" is GCC index 209 in the downstream trinket bindings:
	 * GCC_BIMC_GPU_AXI_CLK (0x71154) - the GPU's AXI port into BIMC. It was
	 * never enabled, so the GBIF stayed halted. Also qmip_gpu_cfg_ahb (vote
	 * 0x7900c bit 4) and gpu_throttle_xo (0x36044).
	 */
	con_str("STEP", "GPU AXI to BIMC");
	{
		uintptr_t g = 0x01400000UL;
		wr(g + 0x71154, rd(g + 0x71154) | 1);
		wr(g + 0x7900c, rd(g + 0x7900c) | (1u << 4));
		wr(g + 0x36044, rd(g + 0x36044) | 1);
		udelay(200);
		con_hex2("AXI", "bimc_gpu=", rd(g + 0x71154), "xo=", rd(g + 0x36044));
		con_hex2("GBIF", "ack now=", rd(A6XX(0x3c46)), "", 0);
	}

	con_str("STEP", "hw init");
	/*
	 * gpucp3: GBIF_HALT 0 but GBIF_HALT_ACK 3 (client + arb halted): the GPU
	 * cannot reach memory. Linux a6xx_bus_clear_pending_transactions: halt
	 * clients, wait, halt arb, wait, then clear explicitly. Also RBBM side.
	 */
	con_hex2("GBIF0", "ack=", rd(A6XX(0x3c46)), "rbbmack=", rd(A6XX(0x17)));
	wr(A6XX(GBIF_HALT), 0x1);
	udelay(100);
	wr(A6XX(GBIF_HALT), 0x3);
	udelay(100);
	con_hex2("GBIF1", "ack=", rd(A6XX(0x3c46)), "rbbmack=", rd(A6XX(0x17)));
	wr(A6XX(GBIF_HALT), 0);
	wr(A6XX(RBBM_GBIF_HALT), 1);
	udelay(100);
	wr(A6XX(RBBM_GBIF_HALT), 0);
	udelay(100);
	con_hex2("GBIF2", "ack=", rd(A6XX(0x3c46)), "rbbmack=", rd(A6XX(0x17)));
	if (rd(A6XX(0x3c46)) & 3) {
		/* still halted: soft reset the GPU core (Linux skips it on A610) */
		wr(A6XX(0x43), 1);			/* RBBM_SW_RESET_CMD */
		(void)rd(A6XX(0x43));
		udelay(100);
		wr(A6XX(0x43), 0);
		udelay(100);
		wr(A6XX(GBIF_HALT), 0);
		wr(A6XX(RBBM_GBIF_HALT), 0);
		udelay(100);
		con_hex2("GBIF3", "ack=", rd(A6XX(0x3c46)), "rbbmack=", rd(A6XX(0x17)));
	}
	wr(A6XX(SECVID_TSB_CNTL), 0);
	wr64(SECVID_TSB_TRUSTED_BASE, 0);
	wr(A6XX(SECVID_TSB_TRUSTED_SIZE), 0);
	for (int i = 0; i < 12; i++)
		wr(A6XX(addr_mode_regs[i]), 1);
	for (int i = 0; i < 4; i++)
		wr(A6XX(GBIF_QSB_SIDE0 + i), 0x00071620);
	wr(A6XX(RBBM_GBIF_CLIENT_QOS), 0x3);
	wr64(UCHE_WRITE_RANGE_MAX, 0x0001ffffffffffc0ull);
	wr64(UCHE_TRAP_BASE, 0x0001fffffffff000ull);
	wr64(UCHE_WRITE_THRU_BASE, 0x0001fffffffff000ull);
	wr64(UCHE_GMEM_RANGE_MIN, 0x100000);
	wr64(UCHE_GMEM_RANGE_MAX, 0x100000 + 128 * 1024 + 4096 - 1);
	wr(A6XX(UCHE_FILTER_CNTL), 0x804);
	wr(A6XX(UCHE_CACHE_WAYS), 0x4);
	wr(A6XX(CP_ROQ_THRESHOLDS_2), 0x00800060);
	wr(A6XX(CP_ROQ_THRESHOLDS_1), 0x40201b16);
	wr(A6XX(CP_MEM_POOL_SIZE), 48);
	wr(A6XX(CP_MEM_POOL_DBG_ADDR), 47);
	wr(A6XX(PC_DBG_ECO_CNTL), 0x00080000);
	wr(A6XX(CP_AHB_CNTL), 0x1);
	wr(A6XX(CP_PROTECT_CNTL), 0);

	con_str("STEP", "GPU SMMU CB0 page table");
	gpu_smmu_cb0();

	con_str("STEP", "SQE + ring");
	copy(SQE_PA, a630_sqe_fw + 4, a630_sqe_fw_len - 4);
	con_hex2("SQE", "ver=", le32(a630_sqe_fw), "len=", a630_sqe_fw_len);
	for (int i = 0; i < 8192; i++)
		ring[i] = 0;
	*(volatile uint32_t *)DATA_PA = 0xdeadbeef;
	*(volatile uint32_t *)(DATA_PA + 4) = 0xdeadbeef;
	wr64(CP_SQE_INSTR_BASE, SQE_PA);
	wr64(CP_RB_BASE, RING_PA);
	/* BUFSZ ilog2(32K/8) = 12, BLKSZ ilog2(32/8) = 2, NO_UPDATE */
	wr(A6XX(CP_RB_CNTL), 12 | (2 << 8) | 0x08000000);
	wr(A6XX(CP_SQE_CNTL), 1);
	udelay(1000);
	con_hex2("SQE", "base=", rd(A6XX(CP_SQE_INSTR_BASE)), "rbbase=", rd(A6XX(CP_RB_BASE)));
	con_hex2("SQE", "rbcntl=", rd(A6XX(CP_RB_CNTL)), "rbbm=", rd(A6XX(RBBM_STATUS)));

	con_str("STEP", "CP_ME_INIT + MEM_WRITE 1");
	wptr = 0;
	emit(pkt7(CP_ME_INIT, 8));
	emit(0x2f);
	emit(0x3);
	emit(0x20000000);
	emit(0);
	emit(0);
	emit(0);
	emit(0);
	emit(0);
	emit(pkt7(CP_MEM_WRITE, 3));
	emit((uint32_t)DATA_PA);
	emit(0);
	emit(0xc0ffee01);
	int ok = kick("CP1");
	con_hex2("CB0", "fsr=", rd(GCB0 + 0x58), "far=", rd(GCB0 + 0x60));
	con_hex2("CB0", "fsynr0=", rd(GCB0 + 0x68), "status3=", rd(A6XX(0x213)));
	for (int pass = 0; pass < 2; pass++) {
		uint32_t v[6];
		wr(A6XX(0x908), 0);			/* CP_SQE_STAT_ADDR */
		for (int i = 0; i < 6; i++)
			v[i] = rd(A6XX(0x909));		/* CP_SQE_STAT_DATA, auto-increment */
		con_hex2(pass ? "SQSTAT2" : "SQSTAT1", "0=", v[0], "1=", v[1]);
		con_hex2(pass ? "SQSTAT2" : "SQSTAT1", "2=", v[2], "3=", v[3]);
		udelay(10000);
	}
	con_hex2("GBIF", "halt=", rd(A6XX(0x3c45)), "ack=", rd(A6XX(0x3c46)));
	udelay(2000);
	uint32_t m1 = *(volatile uint32_t *)DATA_PA;
	con_hex2("MEM1", "val=", m1, "want=", 0xc0ffee01);
	con_str("RESULT1", m1 == 0xc0ffee01 ? "GPU EXECUTED OUR PACKET" : (ok ? "CP ran, no write" : "CP stuck"));

#ifndef NOZAP
	con_str("STEP", "zap shader via TZ");
	if (zap_load() == 0) {
		emit(pkt7(CP_SET_SECURE_MODE, 1));
		emit(0);
		emit(pkt7(CP_MEM_WRITE, 3));
		emit((uint32_t)(DATA_PA + 4));
		emit(0);
		emit(0xc0ffee02);
		kick("CP2");
		udelay(2000);
		uint32_t m2 = *(volatile uint32_t *)(DATA_PA + 4);
		con_hex2("MEM2", "val=", m2, "trust=", rd(A6XX(SECVID_TRUST_CNTL)));
		con_str("RESULT2", m2 == 0xc0ffee02 ? "NON-SECURE MODE OK" : "no write after zap");
	}
#endif
	con_str("GPUCP", "done");
}
