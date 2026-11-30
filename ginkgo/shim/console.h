#pragma once
#include <stdint.h>

/*
 * ginkgo: ABL continuous splash. Defaults come from the live FDT
 * (cont_splash_region@5c000000, panel nt36672a 1080x2340); con_detect()
 * replaces them with what the MDP pipe is actually scanning out, because
 * ABL may use RGB888 (3 bytes/pixel) instead of a8r8g8b8.
 */
#define FB_BASE_DEF	0x5c000000UL
#define FB_W_DEF	1080
#define FB_H_DEF	2340
#define FB_BPP_DEF	4
#define FB_MAX_BYTES	0xf00000UL	/* cont_splash_region size */

extern uintptr_t fb_base;
extern uint32_t fb_w, fb_h, fb_stride, fb_bpp;
/* What con_detect() saw: pipe index (or -1), raw SRC_FORMAT, UNPACK_PATTERN. */
extern int32_t fb_pipe;
extern uint32_t fb_fmt, fb_unpack;

#define FB_BASE		fb_base
#define FB_W		fb_w
#define FB_H		fb_h
#define FB_STRIDE	fb_stride

#define RED	0xffff0000U
#define BLUE	0xff0000a0U
#define WHITE	0xffffffffU
#define YELLOW	0xffffff00U
#define GREEN	0xff00ff00U

extern volatile uint32_t *con_fb;

void fb_band(uint32_t lines);	/* white band at the top, format-agnostic */
void con_detect(void);		/* read MDP SSPP registers (MMU off, Device) */
void con_clear(uint32_t bg);
void con_skip(void);
void con_str(const char *label, const char *s);
void con_hex(const char *label, uint64_t v);
/* label, then "a=xxxxxxxx b=xxxxxxxx" style pairs of 32-bit values */
void con_hex2(const char *label, const char *a, uint32_t va, const char *b, uint32_t vb);
