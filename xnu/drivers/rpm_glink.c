/*
 * RPM GLINK transport for SM6375 (Redmi Note 11 Pro 5G / veux).
 *
 * Unlike SM7325/SM8350 SoCs that use RPMh command-db/RSC, SM6375 runs an
 * RPM processor talking GLINK over 4 KiB of shared message RAM (0x045f0000)
 * and IPCC doorbell (0x00208000, offset 0x0c).
 *
 * CRITICAL HARDWARE RULE: Only map and access offsets < 0x1000 of RPM MSG RAM!
 * Touching >= 0x1000 triggers a TrustZone bus fault / delayed SoC shutdown.
 */
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

#include "board.h"
#include "kernel.h"
#include "log.h"
#include "rpm_glink.h"
#include "time.h"

#define RPM_MSG_RAM_PA  0x045f0000u
#define RPM_MSG_RAM_SZ  0x1000u
#define IPCC_BASE_PA    0x00208000u
#define IPCC_SEND_OFF   0x0cu

#define TX_OFF          0x200u
#define RX_OFF          0x900u
#define FIFO_SZ         0x6f8u

struct glink_hdr {
	uint16_t cmd;
	uint16_t p1;
	uint32_t p2;
} __attribute__((packed));

static vm_offset_t ram, ipcc;
static uint32_t msg_id;
static uint16_t remote_cid;
static volatile bool rpm_open;
static volatile int leaving;
static bool rpm_quiet;

static LCK_GRP_DECLARE(rpm_grp, "hakios_rpm_glink");
static LCK_MTX_DECLARE(rpm_lock, &rpm_grp);

HAKIOS_DEFINE_SAY(!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && ml_get_interrupts_enabled())
#define printf say

static uint32_t
r32(uint32_t off)
{
	if (off >= RPM_MSG_RAM_SZ) {
		panic("rpm_glink: read out of range %#x", off);
	}
	return *(volatile uint32_t *)(ram + off);
}

static void
w32(uint32_t off, uint32_t v)
{
	if (off >= RPM_MSG_RAM_SZ) {
		panic("rpm_glink: write out of range %#x", off);
	}
	*(volatile uint32_t *)(ram + off) = v;
}

static void
kick(void)
{
	__asm__ volatile("dsb sy" ::: "memory");
	*(volatile uint32_t *)(ipcc + IPCC_SEND_OFF) = 0;
}

static void
tx(const void *data, uint32_t len)
{
	uint32_t head = r32(TX_OFF + 4);
	uint32_t aligned = (len + 7u) & ~7u;
	const uint8_t *s = (const uint8_t *)data;

	if (head >= FIFO_SZ || (head & 3u)) {
		return;
	}
	for (uint32_t i = 0; i < aligned; i += 4) {
		uint32_t w = 0;
		for (uint32_t b = 0; b < 4 && i + b < len; b++) {
			w |= (uint32_t)s[i + b] << (8 * b);
		}
		w32(TX_OFF + 8 + head, w);
		head += 4;
		if (head >= FIFO_SZ) {
			head = 0;
		}
	}
	__asm__ volatile("dsb sy" ::: "memory");
	w32(TX_OFF + 4, head);
	kick();
}

static uint32_t
rx_avail(void)
{
	uint32_t t = r32(RX_OFF);
	uint32_t h = r32(RX_OFF + 4);

	if (t >= FIFO_SZ || h >= FIFO_SZ) {
		return 0;
	}
	return h >= t ? h - t : FIFO_SZ - t + h;
}

static void
rx_peek(uint32_t rel, void *dst, uint32_t len)
{
	uint32_t pos = r32(RX_OFF) + rel;
	uint8_t *o = (uint8_t *)dst;

	while (pos >= FIFO_SZ) {
		pos -= FIFO_SZ;
	}
	for (uint32_t i = 0; i < len; i += 4) {
		uint32_t w = r32(RX_OFF + 8 + pos);
		for (uint32_t b = 0; b < 4 && i + b < len; b++) {
			o[i + b] = (uint8_t)(w >> (8 * b));
		}
		pos += 4;
		if (pos >= FIFO_SZ) {
			pos = 0;
		}
	}
}

static void
rx_advance(uint32_t n)
{
	uint32_t t = r32(RX_OFF) + n;

	while (t >= FIFO_SZ) {
		t -= FIFO_SZ;
	}
	__asm__ volatile("dsb sy" ::: "memory");
	w32(RX_OFF, t);
}

static bool
rx_next(struct glink_hdr *m, void *pl, uint32_t plmax, uint32_t *pllen, unsigned ms)
{
	for (unsigned t = 0; t <= ms; t++) {
		uint32_t avail = rx_avail();
		if (avail >= 8) {
			rx_peek(0, m, 8);
			if (m->cmd == 9 || m->cmd == 12) {
				uint32_t dh[2];
				if (avail < 16) {
					goto wait;
				}
				rx_peek(8, dh, 8);
				if (dh[0] == 0 || dh[0] > FIFO_SZ) {
					printf("rpm_glink: bad chunk size %#x\n", dh[0]);
					rx_advance(8);
					return false;
				}
				uint32_t al = (dh[0] + 7u) & ~7u;
				if (avail < 16 + al) {
					goto wait;
				}
				uint32_t n = dh[0] < plmax ? dh[0] : plmax;
				if (pl) {
					rx_peek(16, pl, n);
				}
				if (pllen) {
					*pllen = n;
				}
				rx_advance(16 + al);
				return true;
			}
			if (m->cmd == 2) {
				uint32_t al = ((m->p2 & 0xffffu) + 7u) & ~7u;
				if (avail < 8 + al) {
					goto wait;
				}
				char name[33];
				bzero(name, sizeof(name));
				rx_peek(8, name, (m->p2 & 0xffffu) < 32 ? (m->p2 & 0xffffu) : 32);
				printf("rpm_glink: remote OPEN \"%s\" rcid %u\n", name, m->p1);
				rx_advance(8 + al);
				if (pllen) {
					*pllen = 0;
				}
				return true;
			}
			rx_advance(8);
			if (pllen) {
				*pllen = 0;
			}
			return true;
		}
wait:
		if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			return false;
		}
		sleep_ms(1);
	}
	return false;
}

static bool
rpm_set(uint32_t type, uint32_t id, uint32_t key, uint32_t value, const char *what)
{
	struct {
		struct glink_hdr g;
		uint32_t chunk, left;
		uint32_t service, req_len;
		uint32_t msg_id, set, type, id, data_len;
		uint32_t key, size, value;
	} __attribute__((packed)) r;

	if (!rpm_open || __atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		return false;
	}
	lck_mtx_lock(&rpm_lock);
	bzero(&r, sizeof(r));
	r.g.cmd = 9;
	r.g.p1 = 1;
	r.chunk = 40;
	r.service = 0x00716572u;        /* "req" */
	r.req_len = 32;
	r.msg_id = ++msg_id;
	r.set = 0;                      /* active */
	r.type = type;
	r.id = id;
	r.data_len = 12;
	r.key = key;
	r.size = 4;
	r.value = value;
	tx(&r, sizeof(r));

	struct glink_hdr m;
	uint32_t ack[8], n = 0;
	for (int i = 0; i < 20; i++) {
		if (rx_next(&m, ack, sizeof(ack), &n, 50) && m.cmd == 9) {
			if (!rpm_quiet) {
				printf("rpm_glink: %s: ack %u bytes [%#x %#x]\n",
				    what, n, ack[0], n > 4 ? ack[1] : 0);
			}
			lck_mtx_unlock(&rpm_lock);
			return true;
		}
	}
	printf("rpm_glink: %s: no ack\n", what);
	lck_mtx_unlock(&rpm_lock);
	return false;
}

static void
rpm_thread(void *arg __unused, wait_result_t wr __unused)
{
	unsigned delay_s = 2, stage = 3;

	(void)PE_parse_boot_argn("rpmdelay", &delay_s, sizeof(delay_s));
	(void)PE_parse_boot_argn("rpm_stage", &stage, sizeof(stage));
	sleep_ms(delay_s * 1000u);
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) || stage == 0) {
		return;
	}

	ram = ml_io_map(RPM_MSG_RAM_PA, RPM_MSG_RAM_SZ);
	ipcc = ml_io_map(IPCC_BASE_PA, 0x1000u);
	if (!ram || !ipcc) {
		say("rpm_glink: MMIO map failed\n");
		return;
	}

	lck_mtx_lock(&rpm_lock);
	uint32_t tt = r32(TX_OFF), th = r32(TX_OFF + 4);
	uint32_t rt = r32(RX_OFF), rh = r32(RX_OFF + 4);
	say("rpm_glink: FIFO tail/head TX %#x/%#x RX %#x/%#x (stage=%u)\n", tt, th, rt, rh, stage);
	if (stage <= 1 || tt >= FIFO_SZ || th >= FIFO_SZ || rt >= FIFO_SZ || rh >= FIFO_SZ || ((tt | th | rt | rh) & 3u)) {
		if (stage > 1) {
			say("rpm_glink: invalid FIFO indices (%#x/%#x %#x/%#x), stopping\n", tt, th, rt, rh);
		}
		lck_mtx_unlock(&rpm_lock);
		return;
	}

	/* Drop anything left unread by the bootloader or previous run */
	w32(RX_OFF, rh);
	struct glink_hdr v = { 0, 1, 0 };       /* VERSION 1, no features */
	tx(&v, sizeof(v));

	bool their_ack = false, our_version_acked = false, opened = false;
	uint16_t rcid = 0;
	struct glink_hdr m;
	for (int i = 0; i < 100 && !(our_version_acked && their_ack); i++) {
		if (!rx_next(&m, NULL, 0, NULL, 50)) {
			continue;
		}
		if (m.cmd == 0) {
			struct glink_hdr a = { 1, m.p1, 0 };
			tx(&a, sizeof(a));
			their_ack = true;
		} else if (m.cmd == 1) {
			our_version_acked = true;
			their_ack = true;
		}
	}
	say("rpm_glink: version handshake ack=%d their=%d\n", our_version_acked, their_ack);
	if (stage <= 2 || !our_version_acked) {
		lck_mtx_unlock(&rpm_lock);
		return;
	}

	struct {
		struct glink_hdr g;
		char name[16];
	} __attribute__((packed)) o = { { 2, 1, 13 }, "rpm_requests" };
	tx(&o, sizeof(o));

	for (int i = 0; i < 100 && !(opened && rcid); i++) {
		if (!rx_next(&m, NULL, 0, NULL, 50)) {
			continue;
		}
		if (m.cmd == 4 && m.p1 == 1) {
			opened = true;
		} else if (m.cmd == 2) {
			rcid = m.p1;
			struct glink_hdr a = { 4, m.p1, 0 };
			tx(&a, sizeof(a));
		}
	}
	if (!opened || !rcid) {
		say("rpm_glink: rpm_requests not open (ack=%d rcid=%u)\n", opened, rcid);
		lck_mtx_unlock(&rpm_lock);
		return;
	}
	remote_cid = rcid;
	rpm_open = true;
	lck_mtx_unlock(&rpm_lock);
	say("rpm_glink: rpm_requests open (rcid %u)\n", rcid);
}

bool
hakios_rpm_glink_ready(void)
{
	return rpm_open;
}

bool
hakios_rpm_glink_vote(uint32_t type, uint32_t id, uint32_t key, uint32_t value)
{
	rpm_quiet = true;
	bool ok = rpm_set(type, id, key, value, "vote");
	rpm_quiet = false;
	return ok;
}

bool
hakios_rpm_glink_enable_wcn(void)
{
	static const struct {
		uint32_t type, id, uv;
		const char *name;
	} sup[] = {
		{ 0x61706d73u, 5,  984000,  "smpa5 (BT smps)" },
		{ 0x616f646cu, 9,  1700000, "ldoa9 (BT io)" },
		{ 0x616f646cu, 2,  1304000, "ldoa2 (BT core)" },
		{ 0x616f646cu, 16, 1700000, "ldoa16 (BT xtal)" },
		{ 0x616f646cu, 23, 3000000, "ldoa23 (BT pa)" },
		{ 0x656f646cu, 2,  640000,  "ldoe2 (WCN cx-mx)" },
		{ 0x616f646cu, 21, 3000000, "ldoa21 (WCN ch1)" },
	};
	if (!rpm_open) {
		return false;
	}
	bool all = true;
	for (unsigned i = 0; i < sizeof(sup) / sizeof(sup[0]); i++) {
		all &= rpm_set(sup[i].type, sup[i].id, 0x00007675u, sup[i].uv, sup[i].name);
		all &= rpm_set(sup[i].type, sup[i].id, 0x6e657773u, 1, sup[i].name);
		sleep_ms(5);
	}
	all &= rpm_set(0x616b6c63u, 4, 0x62616e45u, 1, "rf_clk1");
	all &= rpm_set(0x616b6c63u, 5, 0x62616e45u, 1, "rf_clk2");
	printf("rpm_glink: WCN supplies %s\n", all ? "on (acked)" : "partial");
	return all;
}

void
hakios_rpm_glink_quiesce(void)
{
	__atomic_store_n(&leaving, 1, __ATOMIC_SEQ_CST);
	if (rpm_open && ram != 0 && ipcc != 0) {
		struct glink_hdr c = { 3, 1, 0 };       /* CLOSE lcid 1 */
		tx(&c, sizeof(c));
		rpm_open = false;
	}
}

void
hakios_rpm_glink_init(void)
{
	int on = 1;
	thread_t t;

	(void)PE_parse_boot_argn("rpm_glink", &on, sizeof(on));
	if (!on || !hakios_board_has(HAKIOS_HAS_GPU_A619)) {
		return;
	}
	if (kernel_thread_start(rpm_thread, NULL, &t) == KERN_SUCCESS) {
		thread_deallocate(t);
	}
}
