/*
 * Minimal text console on the ABL splash framebuffer. With the MMU off
 * every access is Device memory, so stay aligned (-mstrict-align).
 */
#include "console.h"
#include "font.h"

#define SCALE		3
#define CH_W		(8 * SCALE)
#define CH_H		(16 * SCALE)
#define MARGIN		24
#define LABEL_COLS	8

/*
 * Runtime geometry. Initialised at run time (shim_main -> con_detect), not
 * in .data, so the image stays free of absolute relocations.
 */
uintptr_t fb_base;
uint32_t fb_w, fb_h, fb_stride, fb_bpp;
int32_t fb_pipe;
uint32_t fb_fmt, fb_unpack;
volatile uint32_t *con_fb;
static uint32_t con_bg;
static int row;

/* ---- MDP (SDE) source pipe readout ---- */
#define MDP_BASE		0x05e00000UL	/* mdss_mdp@5e00000, reg "mdp_phys" */
#define SSPP_SRC_SIZE		0x00
#define SSPP_SRC0_ADDR		0x14
#define SSPP_SRC_YSTRIDE0	0x24
#define SSPP_SRC_FORMAT		0x30
#define SSPP_SRC_UNPACK		0x34

static inline uint32_t mrd(uintptr_t a) { return *(volatile uint32_t *)a; }

static void fb_defaults(void)
{
	fb_base = FB_BASE_DEF;
	fb_w = FB_W_DEF;
	fb_h = FB_H_DEF;
	fb_bpp = FB_BPP_DEF;
	fb_stride = FB_W_DEF * FB_BPP_DEF;
	fb_pipe = -1;
	fb_fmt = fb_unpack = 0;
	con_fb = (volatile uint32_t *)fb_base;
}

void con_detect(void)
{
	fb_defaults();
	for (int i = 0; i < 3; i++) {
		/* qcom,sde-sspp-off: VIG0, DMA0, DMA1 */
		uintptr_t p = MDP_BASE + (i == 0 ? 0x5000 : i == 1 ? 0x25000 : 0x27000);
		uint32_t addr = mrd(p + SSPP_SRC0_ADDR);
		if (addr < FB_BASE_DEF || addr >= FB_BASE_DEF + FB_MAX_BYTES)
			continue;
		uint32_t size = mrd(p + SSPP_SRC_SIZE);
		uint32_t stride = mrd(p + SSPP_SRC_YSTRIDE0) & 0xffff;
		uint32_t fmt = mrd(p + SSPP_SRC_FORMAT);
		uint32_t w = size & 0xffff, h = size >> 16;
		uint32_t bpp = ((fmt >> 9) & 3) + 1;
		fb_pipe = i;
		fb_fmt = fmt;
		fb_unpack = mrd(p + SSPP_SRC_UNPACK);
		/* Only trust a self-consistent readout that fits the region. */
		if ((bpp == 3 || bpp == 4) && w >= 320 && w <= 1080 && h >= 320 &&
		    h <= 2400 && stride >= w * bpp &&
		    (uint64_t)(addr - FB_BASE_DEF) + (uint64_t)stride * h <= FB_MAX_BYTES) {
			fb_base = addr;
			fb_w = w;
			fb_h = h;
			fb_bpp = bpp;
			fb_stride = stride;
			con_fb = (volatile uint32_t *)fb_base;
		}
		return;
	}
}

/* White in both RGB888 and a8r8g8b8: every byte 0xff. */
void fb_band(uint32_t lines)
{
	fb_defaults();
	volatile uint32_t *p = (volatile uint32_t *)FB_BASE_DEF;
	for (uint32_t i = 0; i < lines * FB_W_DEF; i++)
		p[i] = 0xffffffffU;
}

static inline void put_px(uint32_t x, uint32_t y, uint32_t c)
{
	if (fb_bpp == 4) {
		con_fb[y * (fb_stride / 4) + x] = c;
	} else {
		/* RGB888 as the MDP fetches it: B, G, R in memory (unpack may differ). */
		volatile uint8_t *b = (volatile uint8_t *)con_fb + y * fb_stride + x * 3;
		b[0] = c;
		b[1] = c >> 8;
		b[2] = c >> 16;
	}
}

void con_clear(uint32_t bg)
{
	for (uint32_t y = 0; y < FB_H; y++)
		for (uint32_t x = 0; x < FB_W; x++)
			put_px(x, y, bg);
	con_bg = bg;
	row = 0;
}

static void put_char(int col, char ch, uint32_t fg)
{
	if (ch < 0x20 || ch > 0x7e)
		ch = '?';
	const unsigned char *g = font8x16[ch - 0x20];
	uint32_t x0 = MARGIN + col * CH_W, y0 = MARGIN + row * CH_H;
	if (x0 + CH_W > FB_W || y0 + CH_H > FB_H)
		return;
	for (int gy = 0; gy < 16; gy++)
		for (int gx = 0; gx < 8; gx++) {
			uint32_t c = (g[gy] & (0x80 >> gx)) ? fg : con_bg;
			for (int sy = 0; sy < SCALE; sy++)
				for (int sx = 0; sx < SCALE; sx++)
					put_px(x0 + gx * SCALE + sx, y0 + gy * SCALE + sy, c);
		}
}

static int put_str(int col, const char *s, uint32_t fg)
{
	while (*s)
		put_char(col++, *s++, fg);
	return col;
}

static void fmt_hex(char *buf, uint64_t v, int digits)
{
	static const char hex[] = "0123456789ABCDEF";
	for (int i = 0; i < digits; i++)
		buf[i] = hex[(v >> (4 * (digits - 1 - i))) & 0xf];
	buf[digits] = 0;
}

void con_skip(void)
{
	row++;
}

void con_str(const char *label, const char *s)
{
	put_str(0, label, YELLOW);
	put_str(LABEL_COLS, s, WHITE);
	row++;
}

void con_hex(const char *label, uint64_t v)
{
	char buf[17];
	fmt_hex(buf, v, 16);
	con_str(label, buf);
}

void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb)
{
	char buf[9];
	int col = put_str(0, label, YELLOW);
	col = col < LABEL_COLS ? LABEL_COLS : col + 1;
	col = put_str(col, a, YELLOW);
	fmt_hex(buf, va, 8);
	col = put_str(col, buf, WHITE);
	if (b) {
		col = put_str(col + 1, b, YELLOW);
		fmt_hex(buf, vb, 8);
		put_str(col, buf, WHITE);
	}
	row++;
}
