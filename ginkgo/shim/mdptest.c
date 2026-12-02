/*
 * Can the MDP scan out an arbitrary RAM buffer? (zero-copy iOS display)
 *
 * The scanning SSPP (VIG0/DMA0/DMA1) fetches ABL's splash buffer at
 * 0x5c000000 through apps_smmu stream 0x400. If ABL left that stream in
 * bypass (or identity mapped all of RAM), pointing SSPP_SRC0_ADDR at another
 * buffer shows it. Test: draw a pattern at 0xA0000000 (free RAM per the
 * stock DT reserved-memory), retarget the pipe for 6 s, then restore it.
 * Writes: the test buffer, the pipe's SRC0_ADDR, CTL_FLUSH bits.
 */
#include <stdint.h>
#include "console.h"

#define MDP			0x05e00000UL
#define TEST_PA			0xA0000000UL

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

static void mdelay(unsigned ms)
{
	uint64_t f;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(f));
	uint64_t end = ticks() + f / 1000 * ms;
	while (ticks() < end)
		;
}

static void flush_pipe(int pipe)
{
	static const uint32_t bits[3] = { 1u << 0, 1u << 11, 1u << 12 };
	for (uint32_t c = 0; c < 6; c++)
		wr(MDP + 0x2000 + 0x200 * c + 0x18, bits[pipe]);
}

void mdp_test(void)
{
	con_clear(BLUE);
	con_str("MDPTEST", "zero-copy scanout");
	if (fb_pipe < 0) {
		con_str("MDP", "no scanning pipe found");
		return;
	}
	static const uint32_t pipes[3] = { 0x5000, 0x25000, 0x27000 };
	uintptr_t p = MDP + pipes[fb_pipe];
	uint32_t orig = rd(p + 0x14);
	con_hex2("PIPE", "n=", (uint32_t)fb_pipe, "src=", orig);
	con_hex2("PIPE", "stride=", rd(p + 0x24), "size=", rd(p + 0x00));

	/* Pattern: green top half, magenta bottom half, white diagonal stripes. */
	volatile uint32_t *t = (volatile uint32_t *)TEST_PA;
	uint32_t w = fb_stride / 4;
	for (uint32_t y = 0; y < fb_h; y++)
		for (uint32_t x = 0; x < w; x++)
			t[y * w + x] = ((x + y) / 60) % 2 ? 0xffffffffu :
			    (y < fb_h / 2 ? 0xff00ff00u : 0xffff00ffu);
	con_str("PATTERN", "green/magenta stripes at A0000000");
	con_str("NEXT", "switching in 3 s for 6 s");
	mdelay(3000);

	wr(p + 0x14, (uint32_t)TEST_PA);
	flush_pipe(fb_pipe);
	mdelay(6000);
	uint32_t seen = rd(p + 0x14);
	wr(p + 0x14, orig);
	flush_pipe(fb_pipe);
	mdelay(500);

	con_hex2("BACK", "src was=", seen, "now=", rd(p + 0x14));
	con_str("ASK", "did stripes show? (camera)");

	/* SMMU stream 0x400 setup, if EL1 may read it (else: panic screen). */
	uintptr_t smmu = 0x0c600000UL;
	uint32_t idr0 = rd(smmu + 0x20);
	uint32_t nsmr = idr0 & 0xff;
	con_hex2("SMMU", "idr0=", idr0, "cr0=", rd(smmu + 0x0));
	for (uint32_t i = 0; i < nsmr && i < 128; i++) {
		uint32_t smr = rd(smmu + 0x800 + 4 * i);
		if (!(smr & (1u << 31)))
			continue;
		uint32_t id = smr & 0x7fff, mask = (smr >> 16) & 0x7fff;
		if ((id & ~mask) != (0x400 & ~mask))
			continue;
		con_hex2("SMR", "idx=", i, "smr=", smr);
		con_hex2("S2CR", "val=", rd(smmu + 0xc00 + 4 * i), "type=", (rd(smmu + 0xc00 + 4 * i) >> 16) & 3);
	}
	con_str("SMMU", "done");
}

/*
 * MDPSCALE: scale a 1125x2436 (iPhone X canvas) buffer onto the 1080x2340
 * panel with the VIG0 QSEED3-lite scaler (pipe + 0xa00), programmed like
 * Linux dpu_hw_setup_scaler3 / _dpu_plane_setup_scaler3 (bilinear, phase
 * step = (1 << 21) * src / dst, preload 4/3). Hold 8 s, then restore.
 */
#define SC		0xa00
#define CW		1125
#define CH		2436
#define CSTRIDE		4608		/* 1125 * 4 rounded up to 64 */

static void sc_dump(const char *tag, uintptr_t p)
{
	con_hex2(tag, "ver=", rd(p + SC + 0x00), "op=", rd(p + SC + 0x04));
	con_hex2(tag, "src=", rd(p + 0x00), "img=", rd(p + 0x04));
	con_hex2(tag, "out=", rd(p + 0x0c), "xy=", rd(p + 0x08));
	con_hex2(tag, "dst=", rd(p + SC + 0x48), "step=", rd(p + SC + 0x10));
}

void mdp_scale_test(void)
{
	con_clear(BLUE);
	con_str("MDPSCALE", "1125x2436 -> 1080x2340");
	if (fb_pipe != 0) {
		con_str("MDP", "scanning pipe is not VIG0");
		return;
	}
	uintptr_t p = MDP + 0x5000;
	uint32_t save[8] = { rd(p + 0x00), rd(p + 0x04), rd(p + 0x08), rd(p + 0x0c),
			     rd(p + 0x10), rd(p + 0x14), rd(p + 0x24), rd(p + SC + 0x04) };
	sc_dump("BEFORE", p);

	/* Canvas: dark grey, red 6 px frame, white grid every 100 px, green home bar. */
	volatile uint32_t *t = (volatile uint32_t *)TEST_PA;
	uint32_t w = CSTRIDE / 4;
	for (uint32_t y = 0; y < CH; y++) {
		for (uint32_t x = 0; x < CW; x++) {
			uint32_t c = 0xff303030u;
			if (x % 100 == 0 || y % 100 == 0)
				c = 0xffa0a0a0u;
			if (y >= 2405 && y < 2420 && x >= 400 && x < 725)
				c = 0xff00ff00u;	/* home indicator position */
			if (x < 6 || x >= CW - 6 || y < 6 || y >= CH - 6)
				c = 0xffff0000u;
			t[y * w + x] = c;
		}
	}
	con_str("CANVAS", "red frame, green bar at y=2405");
	con_str("NEXT", "scaling in 3 s for 8 s");
	mdelay(3000);

	uint32_t sx = (uint32_t)(((uint64_t)1 << 21) * CW / 1080);
	uint32_t sy = (uint32_t)(((uint64_t)1 << 21) * CH / 2340);
	wr(p + 0x14, (uint32_t)TEST_PA);
	wr(p + 0x24, (save[6] & 0xffff0000u) | CSTRIDE);
	wr(p + 0x04, (CH << 16) | CW);
	wr(p + 0x08, 0);
	wr(p + 0x00, (CH << 16) | CW);
	wr(p + 0x0c, (2340u << 16) | 1080u);
	wr(p + 0x10, 0);
	wr(p + SC + 0x90, 0);
	wr(p + SC + 0x94, 0);
	wr(p + SC + 0x98, 0);
	wr(p + SC + 0x9c, 0);
	wr(p + SC + 0x10, sx);
	wr(p + SC + 0x14, sy);
	wr(p + SC + 0x18, sx);
	wr(p + SC + 0x1c, sy);
	wr(p + SC + 0x20, 4u | (3u << 8) | (4u << 16) | (3u << 24));
	wr(p + SC + 0x40, CW | (CH << 16));
	wr(p + SC + 0x44, CW | (CH << 16));
	wr(p + SC + 0x48, 1080u | (2340u << 16));
	/* enable, bilinear Y/RGB (3 << 16), blend_cfg 1 (bit 31), keep bit 14 / alpha bits */
	uint32_t op = save[7] | 1u | (3u << 16) | (1u << 31);
	if (op & (1u << 10))
		op |= 1u << 29;			/* alpha filter: bilinear */
	wr(p + SC + 0x04, op);
	flush_pipe(0);
	mdelay(8000);
	uint32_t seen_op = rd(p + SC + 0x04), seen_step = rd(p + SC + 0x10);

	wr(p + SC + 0x04, save[7]);
	wr(p + 0x00, save[0]);
	wr(p + 0x04, save[1]);
	wr(p + 0x08, save[2]);
	wr(p + 0x0c, save[3]);
	wr(p + 0x10, save[4]);
	wr(p + 0x24, save[6]);
	wr(p + 0x14, save[5]);
	flush_pipe(0);
	mdelay(500);
	con_hex2("DURING", "op=", seen_op, "step=", seen_step);
	con_hex2("STEP", "x=", sx, "y=", sy);
	sc_dump("AFTER", p);
	con_str("ASK", "4 red edges + green bar?");
}
