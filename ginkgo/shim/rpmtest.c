/*
 * RPMTEST: talk to the SM6125 RPM from bare metal (polled, no IRQ).
 *
 * Transport (Linux v6.8 qcom_glink_rpm.c + qcom_glink_native.c):
 *   RPM message RAM 0x045f0000 (0x7000), TOC in its last 256 bytes
 *   ("grt0"), FIFOs "ap2r" (TX) / "r2ap" (RX): [tail][head][data...]
 *   kick: APCS IPC 0x0f111000 + 8, bit 0 (qcom,trinket-apcs-hmss-global)
 *   GLINK: VERSION / VERSION_ACK, OPEN "rpm_requests" / OPEN_ACK, then
 *   intentless TX_DATA {cmd 9, lcid, iid 0, chunk, left} + smd-rpm request.
 * smd-rpm (soc/qcom/smd-rpm.c): "req\0" header + {msg_id, set, type, id,
 *   len} + key/len/value; the reply "msg#" (+ "err\0" with a string).
 * Votes: rwcx/rwmx level (rpmpd.c), bmas/bslv bandwidth (icc-rpm.c).
 */
#include <stdint.h>
#include "console.h"

#define MSGRAM		0x045f0000UL
#define MSGRAM_SIZE	0x7000UL
#define APCS_IPC	(0x0f111000UL + 8)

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

struct pipe {
	uintptr_t tail, head, fifo;
	uint32_t len;
};
static struct pipe tx, rx;

static uint32_t rx_avail(void)
{
	uint32_t h = rd(rx.head), t = rd(rx.tail);
	return h < t ? rx.len - t + h : h - t;
}

static void rx_peek(void *dst, uint32_t off, uint32_t n)
{
	uint32_t t = rd(rx.tail) + off;
	if (t >= rx.len)
		t -= rx.len;
	uint32_t *d = dst;
	for (uint32_t i = 0; i < n / 4; i++) {
		d[i] = rd(rx.fifo + t);
		t += 4;
		if (t >= rx.len)
			t = 0;
	}
}

static void rx_advance(uint32_t n)
{
	uint32_t t = rd(rx.tail) + n;
	if (t >= rx.len)
		t -= rx.len;
	wr(rx.tail, t);
}

/* Write words (len % 4 == 0), pad the frame to 8 bytes, kick. */
static void tx_send(const uint32_t *w, uint32_t bytes)
{
	uint32_t h = rd(tx.head);
	uint32_t total = (bytes + 7) & ~7u;
	for (uint32_t i = 0; i < total / 4; i++) {
		wr(tx.fifo + h, i < bytes / 4 ? w[i] : 0);
		h += 4;
		if (h >= tx.len)
			h = 0;
	}
	wr(tx.head, h);
	wr(APCS_IPC, 1);
}

static uint32_t rcid, lcid = 1, got_open_ack, got_version_ack;
static uint32_t rpm_reply[64], rpm_reply_len;

/* Process everything in RX; returns number of messages handled. */
static int rx_poll(void)
{
	int n = 0;
	while (rx_avail() >= 8) {
		uint32_t m[2];
		rx_peek(m, 0, 8);
		uint32_t cmd = m[0] & 0xffff, p1 = m[0] >> 16, p2 = m[1];
		n++;
		switch (cmd) {
		case 0: {				/* VERSION: answer with VERSION_ACK */
			uint32_t a[2] = { 1 | (1u << 16), 0 };
			rx_advance(8);
			tx_send(a, 8);
			break;
		}
		case 1:					/* VERSION_ACK */
			got_version_ack = 1;
			rx_advance(8);
			break;
		case 2: {				/* remote OPEN: name len p2 */
			rcid = p1;
			rx_advance(8 + ((p2 + 7) & ~7u));
			uint32_t a[2] = { 4 | (rcid << 16), 0 };	/* OPEN_ACK */
			tx_send(a, 8);
			break;
		}
		case 4:					/* OPEN_ACK for our lcid */
			got_open_ack = 1;
			rx_advance(8);
			break;
		case 9:
		case 12: {				/* TX_DATA from RPM */
			if (rx_avail() < 16)
				return n;
			uint32_t hdr[4];
			rx_peek(hdr, 0, 16);
			uint32_t chunk = hdr[2];
			if (rx_avail() < 16 + chunk)
				return n;
			uint32_t w = chunk < sizeof(rpm_reply) ? chunk : sizeof(rpm_reply);
			rx_peek(rpm_reply, 16, (w + 3) & ~3u);
			rpm_reply_len = w;
			rx_advance((16 + chunk + 7) & ~7u);
			break;
		}
		default:				/* RX_DONE, INTENT, SIGNALS, READ_NOTIF... */
			rx_advance(8);
			break;
		}
	}
	return n;
}

static int wait_for(volatile uint32_t *flag, unsigned ms)
{
	for (unsigned i = 0; i < ms * 10; i++) {
		rx_poll();
		if (*flag)
			return 1;
		udelay(100);
	}
	return 0;
}

static int rpm_ready;

static int rpm_open(void)
{
	/* TOC */
	uintptr_t toc = MSGRAM + MSGRAM_SIZE - 256;
	uint32_t magic = rd(toc), count = rd(toc + 4);
	con_hex2("TOC", "magic=", magic, "count=", count);
	if (magic != 0x67727430 || count > 20)
		return 0;
	for (uint32_t i = 0; i < count; i++) {
		uint32_t id = rd(toc + 8 + 12 * i), off = rd(toc + 12 + 12 * i), sz = rd(toc + 16 + 12 * i);
		struct pipe *p = id == 0x61703272 ? &tx : id == 0x72326170 ? &rx : 0;
		if (!p)
			continue;
		p->tail = MSGRAM + off;
		p->head = MSGRAM + off + 4;
		p->fifo = MSGRAM + off + 8;
		p->len = sz;
		con_hex2(p == &tx ? "TX" : "RX", "off=", off, "len=", sz);
		con_hex2(p == &tx ? "TX" : "RX", "tail=", rd(p->tail), "head=", rd(p->head));
	}
	if (!tx.len || !rx.len)
		return 0;
	/* Linux probe: reset our ends, then VERSION (features 0, intentless) */
	wr(tx.head, 0);
	wr(rx.tail, 0);
	uint32_t v[2] = { 0 | (1u << 16), 0 };
	tx_send(v, 8);
	int vok = wait_for(&got_version_ack, 500);
	con_hex2("VERSION", "ack=", vok, "rxav=", rx_avail());
	/* OPEN "rpm_requests" */
	static const char name[] = "rpm_requests";
	uint32_t o[2 + 4] = { 2 | (lcid << 16), sizeof(name) };
	uint8_t *nb = (uint8_t *)&o[2];
	for (unsigned i = 0; i < sizeof(name); i++)
		nb[i] = name[i];
	tx_send(o, 8 + ((sizeof(name) + 3) & ~3u));
	int ook = wait_for(&got_open_ack, 1000);
	for (int i = 0; i < 200 && !rcid; i++) {
		rx_poll();
		udelay(1000);
	}
	con_hex2("OPEN", "ack=", ook, "rcid=", rcid);
	rpm_ready = ook && rcid;
	return rpm_ready;
}

static uint32_t msg_id = 1;

/* One smd-rpm request with a single key/value; returns 0 ok, 1 err, 2 timeout */
static int rpm_write(uint32_t set, uint32_t type, uint32_t id, uint32_t key, uint32_t val,
		     const char *tag)
{
	uint32_t p[4 + 2 + 5 + 3];
	uint32_t i = 0;
	p[i++] = 9 | (lcid << 16);		/* TX_DATA */
	p[i++] = 0;				/* iid (intentless) */
	p[i++] = 8 + 20 + 12;			/* chunk */
	p[i++] = 0;				/* left */
	p[i++] = 0x00716572;			/* "req\0" */
	p[i++] = 20 + 12;
	p[i++] = msg_id++;
	p[i++] = set;
	p[i++] = type;
	p[i++] = id;
	p[i++] = 12;
	p[i++] = key;
	p[i++] = 4;
	p[i++] = val;
	rpm_reply_len = 0;
	tx_send(p, i * 4);
	for (int t = 0; t < 2000 && !rpm_reply_len; t++) {
		rx_poll();
		udelay(500);
	}
	if (!rpm_reply_len) {
		con_str(tag, "TIMEOUT");
		return 2;
	}
	/* reply: "req\0" len, then messages {type, len, data}: look for "err\0" */
	uint32_t total = rpm_reply[1], off = 2;
	int err = 0;
	char es[24] = { 0 };
	while (off + 2 <= 2 + total / 4 && off + 2 < 64) {
		uint32_t mt = rpm_reply[off], ml = rpm_reply[off + 1];
		if (mt == 0x00727265) {
			err = 1;
			const char *s = (const char *)&rpm_reply[off + 2];
			for (unsigned k = 0; k < 23 && k < ml && s[k]; k++)
				es[k] = s[k];
		}
		off += 2 + (ml + 3) / 4;
	}
	con_str(tag, err ? es : "ok");
	return err;
}

#define SET_ACTIVE	0
#define SET_SLEEP	1
#define RWCX		0x78637772
#define RWMX		0x786d7772
#define KEY_ENABLE	0x6e657773
#define KEY_LEVEL	0x6c766c76
#define BMAS		0x73616d62
#define BSLV		0x766c7362
#define KEY_BW		0x00007762
#define LEVEL_NOM	256

void rpm_gpu_votes(void)
{
	con_str("RPM", "GLINK handshake");
	if (!rpm_open()) {
		con_str("RPM", "no channel");
		return;
	}
	con_str("RPM", "votes");
	rpm_write(SET_ACTIVE, RWCX, 0, KEY_ENABLE, 1, "CX on");
	rpm_write(SET_ACTIVE, RWCX, 0, KEY_LEVEL, LEVEL_NOM, "CX nom");
	rpm_write(SET_ACTIVE, RWMX, 0, KEY_ENABLE, 1, "MX on");
	rpm_write(SET_ACTIVE, RWMX, 0, KEY_LEVEL, LEVEL_NOM, "MX nom");
	/* GPU path: mas-qnm-gpu (6) -> slv-gpu-cdsp-bimc (0x10a) -> mas-gpu-cdsp-bimc (0xa5) -> slv-ebi (0) */
	uint32_t bw = 2000000000u;
	rpm_write(SET_ACTIVE, BMAS, 6, KEY_BW, bw, "bmas 6");
	rpm_write(SET_ACTIVE, BSLV, 0x10a, KEY_BW, bw, "bslv 10a");
	rpm_write(SET_ACTIVE, BMAS, 0xa5, KEY_BW, bw, "bmas a5");
	rpm_write(SET_ACTIVE, BSLV, 0, KEY_BW, bw, "bslv 0");
}
