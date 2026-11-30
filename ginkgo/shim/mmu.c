/*
 * ginkgo milestone 2: EL1 stage-1 MMU with the 4K granule.
 *
 * Kryo 260 (Cortex-A73/A53) has no 16K granule (ID_AA64MMFR0.TGran16 = 0),
 * so this is the granule a 4K-page XNU (ARM_PGSHIFT 12, like BCM2837) uses.
 *
 * T0SZ=28 gives a 36-bit VA whose walk starts at level 1: 64 x 1GB entries
 * cover 64GB, identity mapped (VA == PA).
 *
 * Qualcomm XPUs fault on speculative reads of protected carve-outs (TZ,
 * hyp, modem...), so nothing is mapped cacheable except our own image:
 *   - default: 1GB Device-nGnRnE blocks, execute-never (same as MMU off)
 *   - the GB holding image + framebuffer gets an L2 table of 2MB blocks
 *   - the 2MB block(s) holding the image get an L3 table: image pages are
 *     Normal write-back, the rest of the block stays Device
 *   - the splash framebuffer 2MB blocks are Normal non-cacheable
 */
#include <stdint.h>
#include "mmu.h"

#define PG_SHIFT	12
#define PG_SIZE		(1UL << PG_SHIFT)		/* 4K */
#define L2_SHIFT	21
#define L2_SIZE		(1UL << L2_SHIFT)		/* 2MB level-2 block */
#define L1_SHIFT	30
#define L1_SIZE		(1UL << L1_SHIFT)		/* 1GB level-1 block */
#define NENT		512
#define L1_NENT		64				/* 36-bit VA */

#define FB_BYTES	0xf00000UL			/* cont_splash_region */

#define ATTR_DEV	0	/* MAIR attr0 = 0x00 Device-nGnRnE */
#define ATTR_WB		1	/* MAIR attr1 = 0xff Normal WB RW-alloc */
#define ATTR_NC		2	/* MAIR attr2 = 0x44 Normal non-cacheable */
#define MAIR_VAL	0x44ff00UL

#define D_BLOCK		1UL
#define D_TABLE		3UL
#define D_PAGE		3UL
#define D_ATTR(i)	((uint64_t)(i) << 2)
#define D_SH_OUTER	(2UL << 8)
#define D_SH_INNER	(3UL << 8)
#define D_AF		(1UL << 10)
#define D_PXN		(1UL << 53)
#define D_UXN		(1UL << 54)

#define DEV_FLAGS	(D_ATTR(ATTR_DEV) | D_AF | D_PXN | D_UXN)
#define WB_FLAGS	(D_ATTR(ATTR_WB) | D_SH_INNER | D_AF | D_UXN)
#define NC_FLAGS	(D_ATTR(ATTR_NC) | D_SH_OUTER | D_AF | D_PXN | D_UXN)

/*
 * TCR: T0SZ=28, IRGN0/ORGN0=WBWA, SH0=inner, TG0=4K (0b00),
 * T1SZ=28, EPD1, TG1=4K (0b10), IPS=36 bit
 */
#define TCR_VAL		(28UL | (1UL << 8) | (1UL << 10) | (3UL << 12) | (0UL << 14) | \
			 (28UL << 16) | (1UL << 23) | (2UL << 30) | (1UL << 32))

#define SCTLR_M		(1UL << 0)
#define SCTLR_A		(1UL << 1)
#define SCTLR_C		(1UL << 2)
#define SCTLR_I		(1UL << 12)
#define SCTLR_WXN	(1UL << 19)

#define rsr(r) ({ uint64_t _v; __asm__ volatile("mrs %0, " r : "=r"(_v)); _v; })
#define wsr(r, v) __asm__ volatile("msr " r ", %0" : : "r"((uint64_t)(v)))

extern char _head[], _end[];

/* L1 + one L2 + up to 2 L3 tables, each one 4K page */
static uint64_t pt_pool[4 * NENT] __attribute__((aligned(4096)));

static void dcache_inval_range(uintptr_t start, uintptr_t end)
{
	uint64_t line = 4UL << ((rsr("ctr_el0") >> 16) & 0xf);

	for (uintptr_t a = start & ~(line - 1); a < end; a += line)
		__asm__ volatile("dc ivac, %0" : : "r"(a) : "memory");
	__asm__ volatile("dsb sy" ::: "memory");
}

int mmu_enable(struct mmu_info *info)
{
	uintptr_t img_lo = (uintptr_t)_head & ~(PG_SIZE - 1);
	uintptr_t img_hi = ((uintptr_t)_end + PG_SIZE - 1) & ~(PG_SIZE - 1);
	uintptr_t pool = (uintptr_t)pt_pool;
	uint64_t *l1 = (uint64_t *)pool;
	uint64_t *l2 = (uint64_t *)(pool + PG_SIZE);
	int n_l3 = 0;

	info->img_lo = img_lo;
	info->img_hi = img_hi;
	info->ttbr = pool;
	/* image and framebuffer must share one GB (one L2 table) */
	if ((img_lo >> L1_SHIFT) != ((img_hi - 1) >> L1_SHIFT) ||
	    (img_lo >> L1_SHIFT) != (FB_PHYS >> L1_SHIFT))
		return -1;
	if (((img_hi - 1) >> L2_SHIFT) - (img_lo >> L2_SHIFT) > 1)
		return -3;	/* only room for two L3 tables */

	/* L1: Device everywhere RAM or MMIO can be (first 8GB), rest unmapped */
	for (int i = 0; i < L1_NENT; i++)
		l1[i] = i < 8 ? ((uint64_t)i << L1_SHIFT) | DEV_FLAGS | D_BLOCK : 0;

	/* L2 for the GB holding image + framebuffer */
	uint64_t gb = img_lo >> L1_SHIFT;
	for (int i = 0; i < NENT; i++) {
		uint64_t pa = (gb << L1_SHIFT) + ((uint64_t)i << L2_SHIFT);
		int fb = pa + L2_SIZE > FB_PHYS && pa < FB_PHYS + FB_BYTES;
		l2[i] = pa | (fb ? NC_FLAGS : DEV_FLAGS) | D_BLOCK;
	}
	l1[gb] = (uintptr_t)l2 | D_TABLE;

	/* L3 for each 2MB block that holds part of the image */
	for (uint64_t blk = img_lo >> L2_SHIFT; blk <= (img_hi - 1) >> L2_SHIFT; blk++) {
		uint64_t *l3 = (uint64_t *)(pool + (2 + n_l3++) * PG_SIZE);
		uint64_t base = blk << L2_SHIFT;
		for (int i = 0; i < NENT; i++) {
			uint64_t pa = base + ((uint64_t)i << PG_SHIFT);
			int ours = pa >= img_lo && pa < img_hi;
			l3[i] = pa | (ours ? WB_FLAGS : DEV_FLAGS) | D_PAGE;
		}
		l2[blk & (NENT - 1)] = (uintptr_t)l3 | D_TABLE;
	}
	info->n_l3 = n_l3;

	/* Image lines may be stale in the cache from ABL; we wrote memory directly. */
	dcache_inval_range(img_lo, img_hi);
	__asm__ volatile("ic iallu; dsb sy; isb" ::: "memory");

	wsr("mair_el1", MAIR_VAL);
	wsr("tcr_el1", TCR_VAL);
	wsr("ttbr0_el1", pool);
	__asm__ volatile("isb; tlbi vmalle1; dsb nsh; isb" ::: "memory");

	uint64_t sctlr = rsr("sctlr_el1");
	info->sctlr_before = sctlr;
	sctlr &= ~(SCTLR_A | SCTLR_WXN);
	sctlr |= SCTLR_M | SCTLR_C | SCTLR_I;
	wsr("sctlr_el1", sctlr);
	__asm__ volatile("isb" ::: "memory");
	info->sctlr_after = rsr("sctlr_el1");
	return 0;
}

/* Translate a VA with AT S1E1R; returns PAR_EL1. */
uint64_t mmu_probe(uintptr_t va)
{
	__asm__ volatile("at s1e1r, %0; isb" : : "r"(va) : "memory");
	return rsr("par_el1");
}
