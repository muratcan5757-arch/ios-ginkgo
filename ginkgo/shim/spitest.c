/*
 * SPI bring-up for the ginkgo touch controller, run by the shim (MMU off,
 * Device memory) so one experiment costs a 10 s local build instead of a
 * 15 min XNU CI build. Same hardware path as bsd/dev/ginkgo_touch.c:
 * GCC votes for QUP wrap0 + SE2, GPIO6-9 qup02, SE2 (0x4a88000) GENI SPI in
 * FIFO mode, NT36672A on CS0.
 *
 * Prints, in the shim's large font: FIFO bookkeeping (do TX FIFO writes even
 * land?), loopback variants, and the Novatek chip id for each variant.
 * Writes: one GCC vote register (OR), TLMM cfg of GPIO6-9, SE2 registers;
 * on the NT36672A only its bootloader reset / page registers.
 */
#include <stdint.h>
#include "console.h"

#define GCC			0x01400000UL
#define GCC_VOTE		(GCC + 0x7900c)
#define TLMM			0x00500000UL
#define SE			0x04a88000UL

#define GENI_FORCE_DEFAULT	0x020
#define GENI_OUTPUT_CTRL	0x024
#define GENI_CGC_CTRL		0x028
#define SE_GENI_STATUS		0x040
#define GENI_SER_M_CLK_CFG	0x048
#define GENI_SER_S_CLK_CFG	0x04c
#define GENI_FW_REVISION_RO	0x068
#define SE_GENI_CLK_SEL		0x07c
#define SE_SPI_CPHA		0x224
#define SE_SPI_LOOPBACK		0x22c
#define SE_SPI_CPOL		0x230
#define SE_SPI_DEMUX_OUTPUT_INV	0x24c
#define SE_SPI_DEMUX_SEL	0x250
#define SE_GENI_BYTE_GRAN	0x254
#define SE_GENI_DMA_MODE_EN	0x258
#define SE_SPI_TRANS_CFG	0x25c
#define SE_GENI_TX_PACK0	0x260
#define SE_GENI_TX_PACK1	0x264
#define SE_SPI_WORD_LEN		0x268
#define SE_SPI_TX_TRANS_LEN	0x26c
#define SE_SPI_RX_TRANS_LEN	0x270
#define SE_SPI_PRE_POST_DLY	0x274
#define SE_SPI_DELAY_COUNTERS	0x278
#define SE_GENI_RX_PACK0	0x284
#define SE_GENI_RX_PACK1	0x288
#define SE_SPI_SLAVE_EN		0x2bc
#define SE_GENI_M_CMD0		0x600
#define SE_GENI_M_CMD_CTRL	0x604
#define SE_GENI_M_IRQ_STATUS	0x610
#define SE_GENI_M_IRQ_EN	0x614
#define SE_GENI_M_IRQ_CLEAR	0x618
#define SE_GENI_S_IRQ_EN	0x644
#define SE_GENI_S_IRQ_CLEAR	0x648
#define SE_GENI_TX_FIFO		0x700
#define SE_GENI_RX_FIFO		0x780
#define SE_GENI_TX_FIFO_STATUS	0x800
#define SE_GENI_RX_FIFO_STATUS	0x804
#define SE_GENI_TX_WM		0x80c
#define SE_GENI_RX_WM		0x810
#define SE_GENI_RX_RFR_WM	0x814
#define SE_GSI_EVENT_EN		0xe18
#define SE_IRQ_EN		0xe1c
#define SE_HW_PARAM_0		0xe24
#define SE_HW_PARAM_1		0xe28
#define SE_DMA_GENERAL_CFG	0xe30

#define M_CMD_DONE		(1u << 0)
#define M_ERRORS		0x3eu
#define M_RX_WM			(1u << 26)
#define M_RX_LAST		(1u << 27)
#define M_TX_WM			(1u << 30)
#define PACK0			0x0007f8feu
#define PACK1			0x000ffefeu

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

static uint64_t freq(void)
{
	uint64_t v;
	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return v;
}

static void udelay(unsigned us)
{
	uint64_t end = ticks() + freq() / 1000000 * us;
	while (ticks() < end)
		;
}

static int wait_clear(uintptr_t a, uint32_t m, unsigned us)
{
	for (unsigned i = 0; i < us; i++) {
		if (!(rd(a) & m))
			return 1;
		udelay(1);
	}
	return 0;
}

/* ---- knobs for one experiment ---- */
struct knobs {
	unsigned bpw;		/* bytes per FIFO word: 4 (4x8) or 1 (1x8) */
	int prefill;		/* fill TX FIFO before M_CMD0 */
	int wm_first;		/* TX watermark 1 written before M_CMD0 */
};

static uint32_t x_irq, x_txw, x_rxw, x_txst_after_fill;
static int trace;	/* print each step of xfer (first loopback) */
#define T(s) do { if (trace) con_str("STEP", s); } while (0)

static void se_abort(void)
{
	wr(SE + SE_GENI_TX_WM, 0);
	wr(SE + SE_GENI_M_CMD_CTRL, 2);
	wait_clear(SE + SE_GENI_STATUS, 1, 5000);
	/* abort leaves TX words behind (seen: 2 after abort): cancel/flush them too */
	for (int i = 0; i < 64 && (rd(SE + SE_GENI_RX_FIFO_STATUS) & 0x1ffffff); i++)
		(void)rd(SE + SE_GENI_RX_FIFO);
	wr(SE + SE_GENI_M_IRQ_CLEAR, 0xffffffff);
}

/*
 * M_CMD_CTRL abort leaves TX words in the FIFO, and the next command sends
 * them first: every transfer then carried the previous one's tail. Send any
 * leftover words to an unused chip select (CS3) with a TX-only command, and
 * drop stale RX words.
 */
static uint32_t drained_tx, drained_rx;

static void fifo_drain(void)
{
	uint32_t n = rd(SE + SE_GENI_TX_FIFO_STATUS) & 0xfffffff;
	if (n) {
		drained_tx += n;
		wr(SE + SE_SPI_DEMUX_SEL, 3);
		wr(SE + SE_GENI_M_IRQ_CLEAR, 0xffffffff);
		wr(SE + SE_SPI_TX_TRANS_LEN, n * 4);
		wr(SE + SE_GENI_M_CMD0, 1u << 27);	/* SPI_TX_ONLY */
		for (int i = 0; i < 100000 && !(rd(SE + SE_GENI_M_IRQ_STATUS) & M_CMD_DONE); i++)
			udelay(1);
		wr(SE + SE_GENI_M_IRQ_CLEAR, 0xffffffff);
		wr(SE + SE_SPI_DEMUX_SEL, 0);
	}
	for (int i = 0; i < 64 && (rd(SE + SE_GENI_RX_FIFO_STATUS) & 0x1ffffff); i++) {
		(void)rd(SE + SE_GENI_RX_FIFO);
		drained_rx++;
	}
}

/* Full-duplex transfer; returns 0, 1 (busy), 2 (error irq), 3 (timeout). */
static int xfer2(const uint8_t *tx, uint32_t txlen, uint8_t *rx, uint32_t rxlen);

static int xfer_raw(const struct knobs *k, const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	T("wait idle");
	if (!wait_clear(SE + SE_GENI_STATUS, 1, 10000)) {
		T("busy -> abort");
		se_abort();
		return 1;
	}
	fifo_drain();
	T("irq clear");
	wr(SE + SE_GENI_M_IRQ_CLEAR, 0xffffffff);
	T("trans len");
	wr(SE + SE_SPI_TX_TRANS_LEN, len);
	wr(SE + SE_SPI_RX_TRANS_LEN, len);
	uint32_t sent = 0, got = 0, depth = 16;
	x_irq = x_txw = x_rxw = 0;
	if (k->prefill) {
		while (x_txw < depth - 1 && sent < len) {
			uint32_t w = 0;
			for (unsigned j = 0; j < k->bpw && sent < len; j++)
				w |= (uint32_t)tx[sent++] << (8 * j);
			wr(SE + SE_GENI_TX_FIFO, w);
			x_txw++;
		}
		x_txst_after_fill = rd(SE + SE_GENI_TX_FIFO_STATUS);
	}
	if (k->wm_first && sent < len)
		wr(SE + SE_GENI_TX_WM, 1);
	T("m_cmd0");
	wr(SE + SE_GENI_M_CMD0, 7u << 27);	/* SPI_TX_RX */
	T("cmd written");
	if (!k->wm_first && sent < len)
		wr(SE + SE_GENI_TX_WM, 1);
	uint64_t end = ticks() + freq();	/* 1 s */
	unsigned loops = 0;
	for (;;) {
		uint32_t irq = rd(SE + SE_GENI_M_IRQ_STATUS);
		if (trace && loops++ < 3)
			con_hex2("STEP irq", "irq=", irq, "txst=", rd(SE + SE_GENI_TX_FIFO_STATUS));
		x_irq |= irq;
		if (irq & M_ERRORS) {
			se_abort();
			return 2;
		}
		if (sent < len && (irq & M_TX_WM)) {
			uint32_t used = rd(SE + SE_GENI_TX_FIFO_STATUS) & 0xfffffff;
			while (used < depth - 1 && sent < len) {
				uint32_t w = 0;
				for (unsigned j = 0; j < k->bpw && sent < len; j++)
					w |= (uint32_t)tx[sent++] << (8 * j);
				wr(SE + SE_GENI_TX_FIFO, w);
				x_txw++;
				used++;
			}
			if (sent >= len)
				wr(SE + SE_GENI_TX_WM, 0);
			wr(SE + SE_GENI_M_IRQ_CLEAR, M_TX_WM);
			irq &= ~M_TX_WM;
		}
		uint32_t rxst = rd(SE + SE_GENI_RX_FIFO_STATUS);
		uint32_t wc = rxst & 0x1ffffff;
		if (trace && loops < 4)
			con_hex2("STEP rx", "rxst=", rxst, "got=", got);
		if (wc > 16)
			wc = 16;
		while (wc--) {
			uint32_t w = rd(SE + SE_GENI_RX_FIFO);
			x_rxw++;
			for (unsigned j = 0; j < k->bpw && got < len; j++)
				rx[got++] = (uint8_t)(w >> (8 * j));
		}
		if ((irq & M_CMD_DONE) && got >= len && sent >= len) {
			wr(SE + SE_GENI_M_IRQ_CLEAR, irq);
			return 0;
		}
		wr(SE + SE_GENI_M_IRQ_CLEAR, irq & (M_RX_WM | M_RX_LAST));
		if (ticks() > end) {
			T("timeout -> abort");
			se_abort();
			T("aborted");
			return 3;
		}
	}
}

/* Experiment: send the first byte twice (chip missing the first byte after CS?). */
static int dup_first;
static uint8_t dtx[40], drx[40];

static int xfer(const struct knobs *k, const uint8_t *tx, uint8_t *rx, uint32_t len)
{
	if (!dup_first)
		return xfer_raw(k, tx, rx, len);
	dtx[0] = tx[0];
	for (uint32_t i = 0; i < len && i < 38; i++)
		dtx[i + 1] = tx[i];
	int e = xfer_raw(k, dtx, drx, len + 1);
	for (uint32_t i = 0; i < len; i++)
		rx[i] = drx[i + 1];
	return e;
}

static void set_pack(unsigned bpw)
{
	uint32_t p0 = bpw == 1 ? 0xffu : PACK0, p1 = bpw == 1 ? 0 : PACK1;
	wr(SE + SE_GENI_TX_PACK0, p0);
	wr(SE + SE_GENI_TX_PACK1, p1);
	wr(SE + SE_GENI_RX_PACK0, p0);
	wr(SE + SE_GENI_RX_PACK1, p1);
}

static uint32_t le(const uint8_t *b)
{
	return (uint32_t)b[0] << 24 | (uint32_t)b[1] << 16 | (uint32_t)b[2] << 8 | b[3];
}

/* ---- Novatek ---- */
static uint8_t tb[136], rb[136];

static int nvt_w(const struct knobs *k, const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		tb[i] = b[i];
	tb[0] |= 0x80;
	return xfer(k, tb, rb, n);
}

static int nvt_page(const struct knobs *k, uint32_t a)
{
	uint8_t b[3] = { 0xff, (uint8_t)(a >> 15), (uint8_t)(a >> 7) };
	return nvt_w(k, b, 3);
}

static int nvt_waddr(const struct knobs *k, uint32_t a, uint8_t d)
{
	uint8_t b[2] = { (uint8_t)(a & 0x7f), d };
	int e = nvt_page(k, a);
	return e ? e : nvt_w(k, b, 2);
}

/* chip id at 0x1F64E: 6 bytes into id[] */
static int nvt_id(const struct knobs *k, uint8_t *id)
{
	nvt_waddr(k, 0x7FFF80, 0x5a);		/* eng reset */
	udelay(1000);
	nvt_waddr(k, 0x3F0FE, 0x69);		/* bootloader reset */
	udelay(5000);
	nvt_waddr(k, 0x3F310, 0x00);		/* SPI_RD_FAST off */
	nvt_page(k, 0x1F600);
	for (int i = 0; i < 16; i++)
		tb[i] = 0;
	tb[0] = 0x4e;
	int e = xfer(k, tb, rb, 8);		/* addr + dummy + 6 */
	for (int i = 0; i < 6; i++)
		id[i] = rb[2 + i];
	return e;
}

/* ---- setup ---- */
static void gpio_func(unsigned pin, unsigned func, unsigned drv)
{
	uintptr_t c = TLMM + 0x1000UL * pin;
	wr(c, (rd(c) & ~0x3ffu) | (func << 2) | (drv << 6));
}

static int setup(void)
{
	wr(GCC_VOTE, rd(GCC_VOTE) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9) | (1u << 12));
	udelay(100);
	for (unsigned p = 6; p <= 9; p++)
		gpio_func(p, 1, 2);
	uint32_t fw = rd(SE + GENI_FW_REVISION_RO);
	con_hex2("SE2", "fw=", fw, "st=", rd(SE + SE_GENI_STATUS));
	con_hex2("SE2", "hw0=", rd(SE + SE_HW_PARAM_0), "hw1=", rd(SE + SE_HW_PARAM_1));
	if (((fw >> 8) & 0xff) != 1)
		return -1;
	wr(SE + SE_GSI_EVENT_EN, 0);
	wr(SE + SE_IRQ_EN, 0);
	wr(SE + SE_GENI_S_IRQ_EN, 0);
	wr(SE + SE_GENI_M_IRQ_CLEAR, 0xffffffff);
	wr(SE + SE_GENI_S_IRQ_CLEAR, 0xffffffff);
	wr(SE + SE_GENI_DMA_MODE_EN, 0);
	wr(SE + GENI_CGC_CTRL, rd(SE + GENI_CGC_CTRL) | 0x7f);
	wr(SE + SE_DMA_GENERAL_CFG, rd(SE + SE_DMA_GENERAL_CFG) | 0xf);
	wr(SE + GENI_OUTPUT_CTRL, 0x7f);
	wr(SE + GENI_FORCE_DEFAULT, 1);
	wr(SE + SE_GENI_CLK_SEL, 0);
	wr(SE + GENI_SER_M_CLK_CFG, (3u << 4) | 1);
	wr(SE + GENI_SER_S_CLK_CFG, (3u << 4) | 1);
	wr(SE + SE_SPI_SLAVE_EN, 0);
	wr(SE + SE_SPI_LOOPBACK, 0);
	wr(SE + SE_SPI_CPHA, 0);
	wr(SE + SE_SPI_CPOL, 0);
	wr(SE + SE_SPI_DEMUX_SEL, 0);
	wr(SE + SE_SPI_DEMUX_OUTPUT_INV, 0);	/* CS active low */
	wr(SE + SE_SPI_TRANS_CFG, 0);
	wr(SE + SE_SPI_WORD_LEN, 4);
	wr(SE + SE_SPI_PRE_POST_DLY, 0);
	wr(SE + SE_SPI_DELAY_COUNTERS, 0);
	wr(SE + SE_GENI_BYTE_GRAN, 0);
	set_pack(4);
	wr(SE + SE_GENI_TX_WM, 0);
	wr(SE + SE_GENI_RX_WM, 0);
	wr(SE + SE_GENI_RX_RFR_WM, 14);
	wr(SE + SE_GENI_M_IRQ_EN, M_CMD_DONE | M_ERRORS | M_RX_WM | M_RX_LAST | M_TX_WM);
	con_hex2("PACK", "tx0=", rd(SE + SE_GENI_TX_PACK0), "rx0=", rd(SE + SE_GENI_RX_PACK0));
	con_hex2("CFG", "cgc=", rd(SE + GENI_CGC_CTRL), "mclk=", rd(SE + GENI_SER_M_CLK_CFG));
	return 0;
}

/*
 * This GENI SPI firmware runs SPI_TX_RX as TX phase then RX phase (not full
 * duplex): reads are TX [addr, dummy] + RX n, writes are SPI_TX_ONLY.
 */
static int xfer2(const uint8_t *tx, uint32_t txlen, uint8_t *rx, uint32_t rxlen)
{
	fifo_drain();
	wr(SE + SE_GENI_M_IRQ_CLEAR, 0xffffffff);
	uint32_t op = rxlen ? 7u : 1u;
	wr(SE + SE_SPI_TX_TRANS_LEN, txlen);
	if (rxlen)
		wr(SE + SE_SPI_RX_TRANS_LEN, rxlen);
	wr(SE + SE_GENI_M_CMD0, op << 27);
	uint32_t sent = 0, got = 0, depth = 16;
	if (txlen)
		wr(SE + SE_GENI_TX_WM, 1);
	uint64_t end = ticks() + freq();
	for (;;) {
		uint32_t irq = rd(SE + SE_GENI_M_IRQ_STATUS);
		if (irq & M_ERRORS) {
			se_abort();
			return 2;
		}
		if (sent < txlen && (irq & M_TX_WM)) {
			uint32_t used = rd(SE + SE_GENI_TX_FIFO_STATUS) & 0xfffffff;
			while (used < depth - 1 && sent < txlen) {
				uint32_t w = 0;
				for (unsigned j = 0; j < 4 && sent < txlen; j++)
					w |= (uint32_t)tx[sent++] << (8 * j);
				wr(SE + SE_GENI_TX_FIFO, w);
				used++;
			}
			if (sent >= txlen)
				wr(SE + SE_GENI_TX_WM, 0);
			wr(SE + SE_GENI_M_IRQ_CLEAR, M_TX_WM);
			irq &= ~M_TX_WM;
		}
		uint32_t wc = rd(SE + SE_GENI_RX_FIFO_STATUS) & 0x1ffffff;
		if (wc > 16)
			wc = 16;
		while (wc--) {
			uint32_t w = rd(SE + SE_GENI_RX_FIFO);
			for (unsigned j = 0; j < 4 && got < rxlen; j++)
				rx[got++] = (uint8_t)(w >> (8 * j));
		}
		if ((irq & M_CMD_DONE) && got >= rxlen && sent >= txlen) {
			wr(SE + SE_GENI_M_IRQ_CLEAR, irq);
			return 0;
		}
		wr(SE + SE_GENI_M_IRQ_CLEAR, irq & (M_RX_WM | M_RX_LAST));
		if (ticks() > end) {
			se_abort();
			return 3;
		}
	}
}

static int n2_write(const uint8_t *b, uint32_t n)
{
	for (uint32_t i = 0; i < n; i++)
		tb[i] = b[i];
	tb[0] |= 0x80;
	return xfer2(tb, n, rb, 0);
}

static int n2_page(uint32_t a)
{
	uint8_t b[3] = { 0xff, (uint8_t)(a >> 15), (uint8_t)(a >> 7) };
	return n2_write(b, 3);
}

static int n2_waddr(uint32_t a, uint8_t d)
{
	uint8_t b[2] = { (uint8_t)(a & 0x7f), d };
	int e = n2_page(a);
	return e ? e : n2_write(b, 2);
}

/* read n bytes at a (page set first) into out */
static int n2_read(uint32_t a, uint8_t *out, uint32_t n)
{
	int e = n2_page(a);
	uint8_t c[2] = { (uint8_t)(a & 0x7f), 0 };
	return e ? e : xfer2(c, 2, out, n);
}

#define IMEM_RESTART_REASON	0x0c12565cUL
#define RESTART_BOOTLOADER	0x77665500U

void spi_test(void)
{
	/* If anything below hangs and the watchdog resets us, ABL should land in fastboot. */
	wr(IMEM_RESTART_REASON, RESTART_BOOTLOADER);
	con_clear(BLUE);
	con_str("SPITEST", "ginkgo touch SE2");
	if (setup()) {
		con_str("SE2", "not SPI firmware");
		return;
	}
	con_skip();

	/* 1. Do TX FIFO writes land without a command? */
	uint32_t before = rd(SE + SE_GENI_TX_FIFO_STATUS);
	wr(SE + SE_GENI_TX_FIFO, 0x78563412);
	wr(SE + SE_GENI_TX_FIFO, 0xf0debc9a);
	uint32_t after = rd(SE + SE_GENI_TX_FIFO_STATUS);
	con_hex2("TXFIFO", "before=", before, "after=", after);
	se_abort();
	con_hex2("TXFIFO", "abort=", rd(SE + SE_GENI_TX_FIFO_STATUS), "st=", rd(SE + SE_GENI_STATUS));

	con_hex2("TXFIFO", "drain=", (fifo_drain(), rd(SE + SE_GENI_TX_FIFO_STATUS)), "tx=", drained_tx);

	/* 2. Sequential TX-then-RX protocol: chip id and SRAM write/read-back */
	uint8_t id[8] = { 0 };
	for (int pass = 0; pass < 2; pass++) {
		n2_waddr(0x3F0FE, 0x69);		/* bootloader reset */
		udelay(5000);
		n2_waddr(0x3F310, 0x00);		/* SPI_RD_FAST off */
		int e = n2_read(0x1F64E, id, 6);
		con_hex2(e ? "ID err" : "ID", "", le(id), "", (uint32_t)id[4] << 24 | (uint32_t)id[5] << 16);
	}
	con_str("WANT", "0AFFFF72 66030000");
	uint8_t w[9] = { 0x10, 0xa1, 0xb2, 0xc3, 0xd4, 0xe5, 0xf6, 0x07, 0x18 };
	n2_page(0x21C00);
	int ew = n2_write(w, 9);
	uint8_t r[8] = { 0 };
	int er = n2_read(0x21C10, r, 8);
	con_hex2(ew || er ? "SRAM err" : "SRAM", "", le(r), "", le(r + 4));
	con_str("WANT", "A1B2C3D4 E5F60718");
	/* 32 bytes at 0x1F640 */
	uint8_t big[32] = { 0 };
	n2_read(0x1F640, big, 32);
	for (int q = 0; q < 32; q += 8) {
		char lbl[8] = { '1', 'F', '6', "4567"[q / 16], "08"[(q / 8) & 1], 0, 0, 0 };
		con_hex2(lbl, "", le(big + q), "", le(big + q + 4));
	}
}
