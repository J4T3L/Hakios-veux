/*
 * Adreno 619 ("holi", chip id 0x06010900 / SM6375) backend for HakiOS on Xiaomi
 * Redmi Note 11 Pro 5G (veux), adapted from NMattyy/IOS-veux hardware bring-up.
 *
 * Wired into bsd/dev/board/adreno.c whenever hakios_board_has(HAKIOS_HAS_GPU_A619),
 * serving IOKit HakiosGPU (BoardGPU.cpp) for Mesa / HakiosMetal.bundle.
 */
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <mach/vm_param.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/param.h>
#include <sys/systm.h>
#include <vm/memory_types.h>
#include <vm/vm_kern.h>
#include <vm/vm_kern_xnu.h>

#include "adreno_a619.h"
#include "board.h"
#include "cache.h"
#include "kernel.h"
#include "log.h"
#include "rpm_glink.h"
#include "scm.h"
#include "time.h"

#define HAKIOS_MMIO_EXACT
#include "mmio.h"
#include "spmi.h"

extern const uint8_t *hakios_image_file(const char *dir, const char *name, uint64_t *size, int *disk_out);
extern void HakiosGPUStart(void);
extern void HakiosGPUStop(void);

/* ---- SM6375 (holi) hardware bases ------------------------------------------------------------ */

#define A619_GCC_PA             0x01400000u
#define A619_GPUCC_PA           0x05990000u
#define A619_GPU_PA             0x05900000u
#define A619_SMMU_PA            0x05940000u
#define A619_GMUW_PA            0x0596a000u
#define A619_QFPROM_PA          0x01b46000u
#define A619_ZAP_PA             0x8b61a000ull
#define A619_ZAP_SIZE           0x2000u
#define A619_PAS_GPU            13u

#define GPU_RING_WORDS          1024u
#define GPU_USER_LO             0x10000000ull
#define GPU_USER_HI             0x80000000ull
#define GPU_USER_GRANULE        0x10000ull
#define GPU_L3_MAX              1024u           /* 2 GiB / 2 MiB per L3 table */

#define GPU_REC_SLOTS           64u
#define GPU_FREE_MAX            1024u

static volatile int leaving;

HAKIOS_DEFINE_SAY(!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && ml_get_interrupts_enabled())
#define printf say

static inline uint32_t
reg_rd(vm_offset_t base, uint32_t off)
{
	uint32_t v = rd(base + off);
	__asm__ volatile("dmb oshld" ::: "memory");
	return v;
}

static inline void
reg_wr(vm_offset_t base, uint32_t off, uint32_t v)
{
	__asm__ volatile("dmb oshst" ::: "memory");
	wr(base + off, v);
	__asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t
reg_wait(vm_offset_t base, uint32_t off, uint32_t mask, uint32_t want, unsigned max_us, bool *ok)
{
	uint32_t v = reg_rd(base, off);
	for (unsigned us = 0; (v & mask) != want && us < max_us; us++) {
		spin_us(1);
		v = reg_rd(base, off);
	}
	*ok = (v & mask) == want;
	return v;
}

static void
to_memory(void *ptr, vm_size_t size)
{
	if (ptr == NULL || size == 0) {
		hakios_barrier();
		return;
	}
	hakios_cache_flush((vm_offset_t)ptr, (vm_offset_t)ptr + size);
	hakios_barrier();
}

static uint32_t
pkt7(uint32_t opcode, uint32_t cnt)
{
#define ODD(v) ((0x9669u >> (0xfu & ((v) ^ ((v) >> 4) ^ ((v) >> 8) ^ ((v) >> 12) ^ \
	((v) >> 16) ^ ((v) >> 20) ^ ((v) >> 24) ^ ((v) >> 28)))) & 1u)
	return (7u << 28) | (cnt & 0x7fffu) | (ODD(cnt) << 15) | ((opcode & 0x7fu) << 16) | (ODD(opcode) << 23);
#undef ODD
}

/* ---- driver state ---------------------------------------------------------------------------- */

static vm_offset_t gpu_core, gpu_cc, gpu_smmu, gpu_cb, gpu_gmuw;
static uint32_t smmu_cb_idx;
static bool zap_loaded;
static uint32_t gpu_va_mode;
static uint32_t gpu_recover_arg;
static uint32_t gpu_recoveries;
static unsigned speed_bin;
static uint32_t cur_mhz = 532;

static struct {
	uint32_t *rb;
	uint64_t rb_pa;
	volatile uint32_t *fence;
	uint64_t fence_pa;
	uint32_t *scratch;
	uint64_t scratch_pa;
	uint32_t wptr;
	uint32_t seq;
	lck_mtx_t *lock;
	bool ready;
	bool open;
	uint64_t rec_addr[GPU_REC_SLOTS];
	uint32_t rec_words[GPU_REC_SLOTS];
	uint32_t rec_count[GPU_REC_SLOTS];
	uint64_t submit_us[GPU_REC_SLOTS];
	uint32_t timed_seq;
	uint64_t timed_us;
	uint32_t timed_count;
	uint32_t timed_by[7];
	bool dumped;
} gs;

/* ---- GMMU stage-1 39-bit page tables (16 KiB host page sliced into 4 KiB tables) ------------- */

static struct {
	bool on;
	uint64_t *l1, *l2x[2], *l3[GPU_L3_MAX];
	uint64_t l1_pa, l2x_pa[2], l3_pa[GPU_L3_MAX];
	bool l2_dirty[2];
	bool l3_dirty[GPU_L3_MAX];
	vm_offset_t pool;
	unsigned pool_left;
} gmmu;

static uint64_t *
gmmu_alloc_table(uint64_t *pa_out)
{
	if (gmmu.pool_left == 0) {
		vm_offset_t page = 0;
		if (kmem_alloc(kernel_map, &page, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
		    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
			return NULL;
		}
		gmmu.pool = page;
		gmmu.pool_left = PAGE_SIZE / 4096u;
	}
	uint64_t *tbl = (uint64_t *)(gmmu.pool + PAGE_SIZE - 4096u * gmmu.pool_left--);
	bzero(tbl, 4096u);
	*pa_out = kvtophys((vm_offset_t)tbl);
	return tbl;
}

static void
gmmu_tlb_sync(void)
{
	if (!gpu_cb) {
		return;
	}
	reg_wr(gpu_cb, 0x618u, 0);              /* TLBIALL */
	reg_wr(gpu_cb, 0x7f0u, 0);              /* TLBSYNC */
	for (int i = 0; i < 100000 && (reg_rd(gpu_cb, 0x7f4u) & 1u); i++) {
		spin_us(1);
	}
}

static bool
gmmu_enable(vm_offset_t cb)
{
	gmmu.l1 = gmmu_alloc_table(&gmmu.l1_pa);
	gmmu.l2x[0] = gmmu_alloc_table(&gmmu.l2x_pa[0]);
	gmmu.l2x[1] = gmmu_alloc_table(&gmmu.l2x_pa[1]);
	if (!gmmu.l1 || !gmmu.l2x[0] || !gmmu.l2x[1]) {
		printf("a619: mmu: no memory for root tables\n");
		return false;
	}
	for (uint64_t gb = 2; gb < 16; gb++) {
		gmmu.l1[gb] = (gb << 30) | (1ull << 10) | (2ull << 8) | (1ull << 6) | 1ull;
	}
	gmmu.l1[0] = gmmu.l2x_pa[0] | 3ull;
	gmmu.l1[1] = gmmu.l2x_pa[1] | 3ull;
	to_memory(gmmu.l1, 4096u);
	to_memory(gmmu.l2x[0], 4096u);
	to_memory(gmmu.l2x[1], 4096u);

	reg_wr(cb, 0x0u, 0);
	reg_wr(cb, 0x38u, 0x44u);               /* MAIR0: Attr0 Normal NC */
	reg_wr(cb, 0x3cu, 0);
	reg_wr(cb, 0x10u, 2u | (7u << 15));     /* TCR2: 40-bit PA, SEP=7 */
	reg_wr(cb, 0x30u, 25u | (1u << 23));    /* TCR: T0SZ=25, 4K, walks NC, EPD1 */
	reg_wr(cb, 0x20u, (uint32_t)gmmu.l1_pa);
	reg_wr(cb, 0x24u, (uint32_t)(gmmu.l1_pa >> 32));
	reg_wr(cb, 0x58u, reg_rd(cb, 0x58u));
	gmmu_tlb_sync();
	reg_wr(cb, 0x0u, 0x67u);                /* SCTLR: M|TRE|AFE|CFRE|CFIE */

	uint32_t sctlr = reg_rd(cb, 0x0u);
	uint32_t lo = reg_rd(cb, 0x20u), hi = reg_rd(cb, 0x24u);
	if (!(sctlr & 1u) || (((uint64_t)hi << 32) | lo) != gmmu.l1_pa) {
		printf("a619: mmu: SCTLR/TTBR0 rejected (sctlr=%#x)\n", sctlr);
		reg_wr(cb, 0x0u, 0);
		return false;
	}
	gmmu.on = true;
	printf("a619: mmu enabled (SCTLR=%#x TTBR0=%#x%08x)\n", sctlr, hi, lo);
	return true;
}

static uint64_t
gmmu_va_to_pa(uint64_t va)
{
	if (va >= 0x80000000ull && va < 0x400000000ull) {
		return va;
	}
	if (!gmmu.on || va < GPU_USER_LO || va >= GPU_USER_HI) {
		return 0;
	}
	unsigned i2 = (unsigned)(va >> 21), i3 = (unsigned)((va >> 12) & 511u);
	if (i2 >= GPU_L3_MAX || !gmmu.l3[i2] || !(gmmu.l3[i2][i3] & 1u)) {
		return 0;
	}
	return (gmmu.l3[i2][i3] & 0x0000fffffffff000ull) | (va & 0xfffu);
}

/* ---- GPU user VA space allocator (identical contract to adreno.c) ---------------------------- */

static struct {
	uint64_t start, size;
} gpu_free[GPU_FREE_MAX] = { { GPU_USER_LO, GPU_USER_HI - GPU_USER_LO } };
static unsigned gpu_free_count = 1;
static uint64_t gpu_va_used;
static uint32_t gpu_va_live, gpu_va_refused;
static unsigned gpu_va_most = 1;
static uint64_t gpu_va_lost;

static uint64_t
a619_span(uint64_t size)
{
	uint64_t span = (size + (GPU_USER_GRANULE - 1)) & ~(GPU_USER_GRANULE - 1);
	return gpu_va_mode >= 2 ? span + GPU_USER_GRANULE : span;
}

uint64_t
hakios_a619_address(uint64_t size)
{
	uint64_t need = a619_span(size);

	if (size == 0 || need < size) {
		gpu_va_refused++;
		return 0;
	}
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size >= need) {
			uint64_t addr = gpu_free[i].start;
			gpu_free[i].start += need;
			gpu_free[i].size -= need;
			if (gpu_free[i].size == 0) {
				memmove(&gpu_free[i], &gpu_free[i + 1], (gpu_free_count - i - 1) * sizeof(gpu_free[0]));
				gpu_free_count--;
			}
			gpu_va_used += need;
			gpu_va_live++;
			return addr;
		}
	}
	gpu_va_refused++;
	return 0;
}

void
hakios_a619_address_free(uint64_t address, uint64_t size)
{
	uint64_t span = a619_span(size);
	unsigned at;

	if (address < GPU_USER_LO || address + span > GPU_USER_HI || span == 0) {
		return;
	}
	gpu_va_used -= span;
	gpu_va_live--;
	for (at = 0; at < gpu_free_count && gpu_free[at].start < address; at++) {
	}
	if (at > 0 && gpu_free[at - 1].start + gpu_free[at - 1].size == address) {
		gpu_free[at - 1].size += span;
		if (at < gpu_free_count && gpu_free[at - 1].start + gpu_free[at - 1].size == gpu_free[at].start) {
			gpu_free[at - 1].size += gpu_free[at].size;
			memmove(&gpu_free[at], &gpu_free[at + 1], (gpu_free_count - at - 1) * sizeof(gpu_free[0]));
			gpu_free_count--;
		}
		return;
	}
	if (at < gpu_free_count && address + span == gpu_free[at].start) {
		gpu_free[at].start = address;
		gpu_free[at].size += span;
		return;
	}
	if (gpu_free_count == GPU_FREE_MAX) {
		gpu_va_lost += span;
		return;
	}
	memmove(&gpu_free[at + 1], &gpu_free[at], (gpu_free_count - at) * sizeof(gpu_free[0]));
	gpu_free[at].start = address;
	gpu_free[at].size = span;
	gpu_free_count++;
	if (gpu_free_count > gpu_va_most) {
		gpu_va_most = gpu_free_count;
	}
}

void
hakios_a619_space(uint64_t *used, uint32_t *live, uint64_t *largest, unsigned *holes, unsigned *most,
    uint64_t *lost, uint32_t *refused)
{
	uint64_t big = 0;
	for (unsigned i = 0; i < gpu_free_count; i++) {
		if (gpu_free[i].size > big) {
			big = gpu_free[i].size;
		}
	}
	*used = gpu_va_used;
	*live = gpu_va_live;
	*largest = big;
	*holes = gpu_free_count;
	*most = gpu_va_most;
	*lost = gpu_va_lost;
	*refused = gpu_va_refused;
}

bool
hakios_a619_map(uint64_t address, uint64_t phys, bool read_only)
{
	if (!gmmu.on || (address & 0xfffu) || (phys & 0xfffu) ||
	    address < GPU_USER_LO || address >= GPU_USER_HI) {
		return false;
	}
	unsigned i2 = (unsigned)(address >> 21);
	unsigned i3 = (unsigned)((address >> 12) & 511u);
	if (i2 >= GPU_L3_MAX) {
		return false;
	}
	if (!gmmu.l3[i2]) {
		uint64_t pa = 0;
		uint64_t *t = gmmu_alloc_table(&pa);
		if (!t) {
			return false;
		}
		to_memory(t, 4096u);
		gmmu.l3[i2] = t;
		gmmu.l3_pa[i2] = pa;
		gmmu.l2x[i2 >> 9][i2 & 511u] = pa | 3ull;
		gmmu.l2_dirty[i2 >> 9] = true;
	}
	gmmu.l3[i2][i3] = phys | (1ull << 10) | (2ull << 8) | ((read_only ? 3ull : 1ull) << 6) | 3ull;
	gmmu.l3_dirty[i2] = true;
	return true;
}

void
hakios_a619_mapped(void)
{
	bool any = false;
	for (unsigned k = 0; k < 2; k++) {
		if (gmmu.l2_dirty[k]) {
			to_memory(gmmu.l2x[k], 4096u);
			gmmu.l2_dirty[k] = false;
			any = true;
		}
	}
	for (unsigned i = 0; i < GPU_L3_MAX; i++) {
		if (gmmu.l3_dirty[i]) {
			to_memory(gmmu.l3[i], 4096u);
			gmmu.l3_dirty[i] = false;
			any = true;
		}
	}
	if (any) {
		gmmu_tlb_sync();
	}
}

bool
hakios_a619_unmap(uint64_t address, uint64_t size)
{
	if (!gmmu.on || address < GPU_USER_LO || address + size < address || address + size > GPU_USER_HI) {
		return false;
	}
	for (uint64_t o = 0; o < size; o += 4096u) {
		uint64_t va = address + o;
		unsigned i2 = (unsigned)(va >> 21), i3 = (unsigned)((va >> 12) & 511u);
		if (i2 < GPU_L3_MAX && gmmu.l3[i2]) {
			gmmu.l3[i2][i3] = 0;
			gmmu.l3_dirty[i2] = true;
		}
	}
	hakios_a619_mapped();
	return true;
}

void
hakios_a619_to_memory(void *start, uint64_t size)
{
	to_memory(start, (vm_size_t)size);
}

/* ---- ring submission & fence helpers --------------------------------------------------------- */

static void
ring_put(uint32_t w)
{
	gs.rb[gs.wptr] = w;
	gs.wptr = (gs.wptr + 1u) & (GPU_RING_WORDS - 1u);
}

static uint32_t
ring_free(void)
{
	uint32_t rptr = reg_rd(gpu_core, 0x806u * 4u) & (GPU_RING_WORDS - 1u);
	return (rptr - gs.wptr - 1u) & (GPU_RING_WORDS - 1u);
}

uint32_t
hakios_a619_last(void)
{
	return gs.ready ? gs.seq : 0;
}

static uint32_t
fence_completed(void)
{
	if (!gs.fence) {
		return 0;
	}
	hakios_cache_invalidate((vm_offset_t)__DEVOLATILE(void *, gs.fence),
	    (vm_offset_t)__DEVOLATILE(void *, gs.fence) + 64u);
	hakios_barrier();
	return *gs.fence;
}

bool
hakios_a619_done(uint32_t fence)
{
	if (!gs.ready) {
		return false;
	}
	uint32_t done = fence_completed();
	if ((int32_t)(done - gs.timed_seq) > 0) {
		uint64_t now = now_us();
		for (uint32_t s = gs.timed_seq + 1u; (int32_t)(done - s) >= 0; s++) {
			uint64_t dt = now - gs.submit_us[s % GPU_REC_SLOTS];
			gs.timed_us += dt;
			gs.timed_count++;
			unsigned b = dt < 100 ? 0 : dt < 250 ? 1 : dt < 500 ? 2 :
			             dt < 1000 ? 3 : dt < 2000 ? 4 : dt < 4000 ? 5 : 6;
			gs.timed_by[b]++;
		}
		gs.timed_seq = done;
	}
	return (int32_t)(done - fence) >= 0;
}

void
hakios_a619_worked(uint64_t *microseconds, uint32_t *submissions, uint32_t by[7])
{
	(void)hakios_a619_done(fence_completed());
	*microseconds = gs.timed_us;
	*submissions = gs.timed_count;
	memcpy(by, gs.timed_by, sizeof(gs.timed_by));
	gs.timed_us = 0;
	gs.timed_count = 0;
	bzero(gs.timed_by, sizeof(gs.timed_by));
}

static uint32_t
a619_submit_raw(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	if (!gs.ready || count == 0 || count > 64u) {
		return 0;
	}
	for (uint32_t i = 0; i < count; i++) {
		if (addresses[i] == 0 || (addresses[i] & 3u) || words[i] == 0 || words[i] > 0xfffffu) {
			return 0;
		}
	}
	lck_mtx_lock(gs.lock);
	uint32_t need = count * 4u + 4u;
	for (unsigned t = 0; ring_free() < need; t++) {
		if (t >= 2000u) {
			lck_mtx_unlock(gs.lock);
			return 0;
		}
		spin_us(1000);
	}
	uint32_t first = gs.wptr;
	for (uint32_t i = 0; i < count; i++) {
		ring_put(pkt7(0x3f, 3));        /* CP_INDIRECT_BUFFER_PFE */
		ring_put((uint32_t)addresses[i]);
		ring_put((uint32_t)(addresses[i] >> 32));
		ring_put(words[i]);
	}
	uint32_t seq = ++gs.seq;
	if (seq == 0) {
		seq = ++gs.seq;
	}
	uint32_t slot = seq % GPU_REC_SLOTS;
	gs.rec_addr[slot] = addresses[0];
	gs.rec_words[slot] = words[0];
	gs.rec_count[slot] = count;
	gs.submit_us[slot] = now_us();

	ring_put(pkt7(0x3d, 3));                /* CP_MEM_WRITE */
	ring_put((uint32_t)gs.fence_pa);
	ring_put((uint32_t)(gs.fence_pa >> 32));
	ring_put(seq);

	if (gs.wptr > first) {
		to_memory(&gs.rb[first], (gs.wptr - first) * 4u);
	} else {
		to_memory(&gs.rb[first], (GPU_RING_WORDS - first) * 4u);
		to_memory(gs.rb, gs.wptr * 4u);
	}
	reg_wr(gpu_core, 0x807u * 4u, gs.wptr);
	lck_mtx_unlock(gs.lock);
	return seq;
}

uint32_t
hakios_a619_submit(const uint64_t *addresses, const uint32_t *words, uint32_t count)
{
	if (!gs.open) {
		return 0;
	}
	return a619_submit_raw(addresses, words, count);
}

static bool
a619_wait(uint32_t seq, unsigned ms)
{
	for (unsigned t = 0; t <= ms * 5u; t++) {
		if (hakios_a619_done(seq)) {
			return true;
		}
		spin_us(200);
	}
	return false;
}

void
hakios_a619_ib(uint64_t ib[2])
{
	if (!gpu_core) {
		ib[0] = ib[1] = 0;
		return;
	}
	ib[0] = reg_rd(gpu_core, 0x92au * 4u) ?
	    (((uint64_t)reg_rd(gpu_core, 0x929u * 4u) << 32) | reg_rd(gpu_core, 0x928u * 4u)) : 0;
	ib[1] = reg_rd(gpu_core, 0x92du * 4u) ?
	    (((uint64_t)reg_rd(gpu_core, 0x92cu * 4u) << 32) | reg_rd(gpu_core, 0x92bu * 4u)) : 0;
}

void
hakios_a619_report(const char *why)
{
	if (!gpu_core || gs.dumped) {
		return;
	}
	gs.dumped = true;
	uint32_t st[8] = {0};
	for (unsigned i = 0; i < 8; i++) {
		reg_wr(gpu_core, 0x908u * 4u, i);
		st[i] = reg_rd(gpu_core, 0x909u * 4u);
	}
	uint32_t done = fence_completed();
	uint32_t k = (done + 1u) % GPU_REC_SLOTS;
	uint64_t at = gs.rec_addr[k], pa = gmmu_va_to_pa(at);
	printf("a619: %s: fence=%u/%u rptr=%u wptr=%u hw_fault=%#x rbbm=%#x status3=%#x int0=%#x\n"
	    "a619:   sqe_stat %#x %#x %#x %#x %#x %#x %#x %#x\n"
	    "a619:   smmu cb_fsr=%#x cb_far=%#x%08x first_ib=%#llx(pa=%#llx,words=%u)\n",
	    why, done, gs.seq, reg_rd(gpu_core, 0x806u * 4u), gs.wptr,
	    reg_rd(gpu_core, 0x821u * 4u), reg_rd(gpu_core, 0x840u), reg_rd(gpu_core, 0x213u * 4u),
	    reg_rd(gpu_core, 0x201u * 4u),
	    st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7],
	    gpu_cb ? reg_rd(gpu_cb, 0x58u) : 0u,
	    gpu_cb ? reg_rd(gpu_cb, 0x64u) : 0u, gpu_cb ? reg_rd(gpu_cb, 0x60u) : 0u,
	    (unsigned long long)at, (unsigned long long)pa, gs.rec_words[k]);
}

/* ---- clock, power, holi init, zap shader, governor ------------------------------------------- */

static void
branch_on(vm_offset_t base, uint32_t off, const char *name)
{
	bool ok = false;
	reg_wr(base, off, reg_rd(base, off) | 1u);
	uint32_t v = reg_wait(base, off, 0x80000000u, 0, 200, &ok);
	if (!ok) {
		printf("a619: clock %s (%#x) still off: %#x\n", name, off, v);
	}
}

static uint32_t
measure_core_mhz(vm_offset_t gpu)
{
	reg_wr(gpu, 0x500u * 4u, 1u);           /* RBBM_PERFCTR_CNTL */
	reg_wr(gpu, 0x8d0u * 4u, 0);            /* CP_PERFCTR_CP_SEL(0): ALWAYS_COUNT */
	spin_us(100);
	uint64_t a = reg_rd(gpu, 0x400u * 4u) | ((uint64_t)reg_rd(gpu, 0x401u * 4u) << 32);
	spin_us(5000);
	uint64_t b = reg_rd(gpu, 0x400u * 4u) | ((uint64_t)reg_rd(gpu, 0x401u * 4u) << 32);
	return (uint32_t)((b - a) / 5000u);
}

static bool
set_pll0_mhz(unsigned mhz)
{
	vm_offset_t cc = gpu_cc;
	if (!cc) {
		return false;
	}
	uint32_t pll_khz = 2u * mhz * 1000u;
	uint32_t l_val = pll_khz / 19200u;
	uint32_t alpha = (uint32_t)(((uint64_t)(pll_khz % 19200u) << 16) / 19200u);

	if (!(reg_rd(cc, 0x0u) & 1u)) {
		reg_wr(cc, 0x04u, l_val);
		reg_wr(cc, 0x08u, 0x44u);
		reg_wr(cc, 0x40u, alpha);
		reg_wr(cc, 0x18u, 0x20485699u);
		reg_wr(cc, 0x1cu, 0x00002261u);
		reg_wr(cc, 0x20u, 0x329a299cu);
		reg_wr(cc, 0x0cu, 0x00000001u);
		reg_wr(cc, 0x10u, 0x00000805u);
		reg_wr(cc, 0x14u, 0);
		reg_wr(cc, 0x0u, reg_rd(cc, 0x0u) | (1u << 21));
		reg_wr(cc, 0x0u, reg_rd(cc, 0x0u) & ~1u);
		reg_wr(cc, 0x38u, 0);
		reg_wr(cc, 0x0u, reg_rd(cc, 0x0u) | (1u << 2));
		reg_wr(cc, 0x38u, 1u);
		bool ok = false;
		(void)reg_wait(cc, 0x0u, 0x80000000u, 0x80000000u, 1000, &ok);
		if (!ok) {
			return false;
		}
		reg_wr(cc, 0x0cu, reg_rd(cc, 0x0cu) | 0x7u);
		reg_wr(cc, 0x0u, reg_rd(cc, 0x0u) | 1u);

		reg_wr(cc, 0x1020u, (1u << 8) | 3u);
		reg_wr(cc, 0x101cu, reg_rd(cc, 0x101cu) | 1u);
		(void)reg_wait(cc, 0x101cu, 1u, 0, 1000, &ok);
		return ok;
	}

	reg_wr(cc, 0x04u, (reg_rd(cc, 0x04u) & ~0xffffu) | l_val);
	reg_wr(cc, 0x40u, alpha);
	reg_wr(cc, 0x0u, reg_rd(cc, 0x0u) | (1u << 22));
	bool acked = false;
	for (unsigned t = 0; t < 50 && !acked; t++) {
		spin_us(1);
		acked = (reg_rd(cc, 0x0u) & (1u << 29)) != 0;
	}
	reg_wr(cc, 0x0u, reg_rd(cc, 0x0u) & ~(1u << 22));
	bool ok = false;
	(void)reg_wait(cc, 0x0u, 0x80000000u, 0x80000000u, 1500, &ok);
	spin_us(100);
	if (!acked && ok && gpu_core) {
		uint32_t seen = measure_core_mhz(gpu_core);
		acked = seen + seen / 8u >= mhz && seen <= mhz + mhz / 8u;
	}
	if (acked && ok) {
		cur_mhz = mhz;
	}
	return acked && ok;
}

static bool
holi_hw_init(vm_offset_t gpu, uint64_t sqe_pa, uint64_t rb_pa)
{
	static const uint32_t addr_mode[] = {
		0x0842, 0x0c01, 0x8601, 0x8e05, 0x9e01, 0xbe05,
		0xa601, 0x9601, 0x0e00, 0xae01, 0xb601, 0xf810
	};
	reg_wr(gpu, 0x3c45u * 4u, 0);           /* GBIF_HALT (never read RBBM_GBIF_HALT!) */
	(void)reg_rd(gpu, 0x3c45u * 4u);
	reg_wr(gpu, 0x0018u * 4u, 0);           /* RBBM_GPR0_CNTL */
	(void)reg_rd(gpu, 0x0018u * 4u);
	reg_wr(gpu, 0xf803u * 4u, 0);           /* RBBM_SECVID_TSB_CNTL */
	reg_wr(gpu, 0xf800u * 4u, 0);
	reg_wr(gpu, 0xf801u * 4u, 0);
	reg_wr(gpu, 0xf802u * 4u, 0);
	for (unsigned i = 0; i < sizeof(addr_mode) / sizeof(addr_mode[0]); i++) {
		reg_wr(gpu, addr_mode[i] * 4u, 1u);
	}
	reg_wr(gpu, 0x0010u * 4u, 0x3u);        /* RBBM_VBIF_CLIENT_QOS_CNTL */
	reg_wr(gpu, 0x050bu * 4u, 0xffffffffu); /* RBBM_PERFCTR_GPU_BUSY_MASKED */
	reg_wr(gpu, 0x0e05u * 4u, 0xffffffc0u); /* UCHE_WRITE_RANGE_MAX */
	reg_wr(gpu, 0x0e06u * 4u, 0x1u);
	reg_wr(gpu, 0x0e09u * 4u, 0xfffff000u); /* UCHE_TRAP_BASE */
	reg_wr(gpu, 0x0e0au * 4u, 0x1u);
	reg_wr(gpu, 0x0e07u * 4u, 0xfffff000u); /* UCHE_WRITE_THRU_BASE */
	reg_wr(gpu, 0x0e08u * 4u, 0x1u);
	reg_wr(gpu, 0x0e0bu * 4u, 0x100000u);   /* UCHE_GMEM_RANGE_MIN */
	reg_wr(gpu, 0x0e0cu * 4u, 0);
	reg_wr(gpu, 0x0e0du * 4u, 0x17ffffu);   /* UCHE_GMEM_RANGE_MAX (+512 KiB) */
	reg_wr(gpu, 0x0e0eu * 4u, 0);
	reg_wr(gpu, 0x0e18u * 4u, 0x804u);      /* UCHE_FILTER_CNTL */
	reg_wr(gpu, 0x0e17u * 4u, 0x4u);        /* UCHE_CACHE_WAYS */
	reg_wr(gpu, 0x08c2u * 4u, 0x010000c0u); /* CP_ROQ_THRESHOLDS_2 */
	reg_wr(gpu, 0x08c1u * 4u, 0x8040362cu); /* CP_ROQ_THRESHOLDS_1 */
	reg_wr(gpu, 0x08c3u * 4u, 128u);        /* CP_MEM_POOL_SIZE */
	reg_wr(gpu, 0x9e00u * 4u, 0x00180000u); /* PC_DBG_ECO_CNTL */
	reg_wr(gpu, 0x098du * 4u, 0x1u);        /* CP_AHB_CNTL */
	reg_wr(gpu, 0x001fu * 4u, (1u << 30) | 0x3fffffu);
	reg_wr(gpu, 0x0e19u * 4u, (1u << 7) | 0x1u);

	static const uint32_t me_init[8] = { 0x2f, 0x3, 0x20000000, 0, 0, 0, 0, 0 };
	bzero(gs.rb, 4096u);
	gs.rb[0] = pkt7(0x48, 8);               /* CP_ME_INIT */
	for (unsigned i = 0; i < 8; i++) {
		gs.rb[1 + i] = me_init[i];
	}
	to_memory(gs.rb, 4096u);

	reg_wr(gpu, 0x830u * 4u, (uint32_t)sqe_pa);
	reg_wr(gpu, 0x831u * 4u, (uint32_t)(sqe_pa >> 32));
	reg_wr(gpu, 0x800u * 4u, (uint32_t)rb_pa);
	reg_wr(gpu, 0x801u * 4u, (uint32_t)(rb_pa >> 32));
	reg_wr(gpu, 0x802u * 4u, 9u | (1u << 8) | (1u << 27));
	reg_wr(gpu, 0x808u * 4u, 1u);           /* CP_SQE_CNTL: start */
	spin_us(1000);
	reg_wr(gpu, 0x807u * 4u, 9u);           /* CP_RB_WPTR */
	gs.wptr = 9u;

	bool ok = false;
	uint32_t rptr = reg_wait(gpu, 0x806u * 4u, 0xffffffffu, 9u, 200000u, &ok);
	if (!ok) {
		printf("a619: CP_ME_INIT stalled (rptr=%u hw_fault=%#x rbbm=%#x)\n",
		    rptr, reg_rd(gpu, 0x821u * 4u), reg_rd(gpu, 0x840u));
		return false;
	}
	return true;
}

static bool
sptprac_enable(void)
{
	if (!gpu_gmuw) {
		gpu_gmuw = ml_io_map_unmappable(A619_GMUW_PA, 0x1000u, VM_WIMG_IO);
		if (!gpu_gmuw) {
			return false;
		}
	}
	/* Do NOT read 0x10d0 * 4 (GMU_SPTPRAC_PWR_CLK_STATUS): reading it stalls the CPU on SM6375! */
	uint32_t before = reg_rd(gpu_gmuw, 0x81u * 4u);
	reg_wr(gpu_gmuw, 0x81u * 4u, 0x778000u);
	spin_us(100);
	uint32_t after = reg_rd(gpu_gmuw, 0x81u * 4u);
	printf("a619: sptprac ctrl %#x -> %#x clk=%#x rbbm=%#x\n",
	    before, after, reg_rd(gpu_gmuw, 0x80u * 4u), reg_rd(gpu_core, 0x840u));
	return (after & 1u) == 0;
}

static bool
zap_unload(void)
{
	uint64_t ans = ~0ull;
	return hakios_scm_call(SCM_64 | SCM_SIP | SCM_PAS_SHUTDOWN, SCM_ONE_VALUE,
	    A619_PAS_GPU, 0, 0, &ans) == 0 && ans == 0;
}

static bool
zap_load(void)
{
	uint64_t mdt_sz = 0, b02_sz = 0, ans = ~0ull;
	const uint8_t *mdt = hakios_image_file("fw", "a615_zap.mdt", &mdt_sz, NULL);
	const uint8_t *b02 = hakios_image_file("fw", "a615_zap.b02", &b02_sz, NULL);

	if (!mdt || !b02 || mdt_sz == 0 || mdt_sz > PAGE_SIZE || b02_sz == 0 || b02_sz > A619_ZAP_SIZE) {
		printf("a619: missing or invalid fw/a615_zap.{mdt,b02} (%llu, %llu bytes)\n", mdt_sz, b02_sz);
		return false;
	}

	/* Do not call SCM_PAS_SHUTDOWN(13) before INIT_IMAGE (can fault TZ if not running) */

	static vm_offset_t hdr;
	if (!hdr && kmem_alloc(kernel_map, &hdr, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		return false;
	}
	bzero((void *)hdr, PAGE_SIZE);
	memcpy((void *)hdr, mdt, (size_t)mdt_sz);
	to_memory((void *)hdr, PAGE_SIZE);
	uint64_t hdr_pa = kvtophys(hdr);

	int rc = hakios_scm_call(SCM_64 | SCM_SIP | SCM_PAS_INIT_IMAGE, SCM_VALUE_AND_BUFFER,
	    A619_PAS_GPU, hdr_pa, 0, &ans);
	if (rc != 0 || ans != 0) {
		printf("a619: PAS INIT_IMAGE failed rc=%d ans=%#llx\n", rc, ans);
		return false;
	}
	rc = hakios_scm_call(SCM_64 | SCM_SIP | SCM_PAS_MEM_SETUP, SCM_THREE_VALUES,
	    A619_PAS_GPU, A619_ZAP_PA, A619_ZAP_SIZE, &ans);
	if (rc != 0 || ans != 0) {
		printf("a619: PAS MEM_SETUP failed rc=%d ans=%#llx\n", rc, ans);
		return false;
	}

	vm_offset_t region = ml_io_map_unmappable(A619_ZAP_PA, A619_ZAP_SIZE, VM_WIMG_IO);
	if (!region) {
		return false;
	}
	uint32_t off = 0;
	for (; off + 4 <= (uint32_t)b02_sz; off += 4) {
		uint32_t w;
		memcpy(&w, b02 + off, 4);
		wr(region + off, w);
	}
	for (; off < A619_ZAP_SIZE; off += 4) {
		wr(region + off, 0);
	}
	hakios_barrier();
	ml_io_unmap(trunc_page(region), round_page(A619_ZAP_SIZE + (vm_size_t)(A619_ZAP_PA & PAGE_MASK)));

	rc = hakios_scm_call(SCM_64 | SCM_SIP | SCM_PAS_AUTH_AND_RESET, SCM_ONE_VALUE,
	    A619_PAS_GPU, 0, 0, &ans);
	if (rc != 0 || ans != 0) {
		printf("a619: PAS AUTH_AND_RESET failed rc=%d ans=%#llx\n", rc, ans);
		return false;
	}
	zap_loaded = true;
	printf("a619: zap PAS ok (hdr=%#llx) sptp=%#x rbbm=%#x trust=%#x\n",
	    hdr_pa, gpu_gmuw ? reg_rd(gpu_gmuw, 0x81u * 4u) : 0u,
	    reg_rd(gpu_core, 0x840u), reg_rd(gpu_core, 0xf400u * 4u));

	/* Switch 3D core out of secure mode via CP_SET_SECURE_MODE 0 */
	lck_mtx_lock(gs.lock);
	uint32_t first = gs.wptr;
	ring_put(pkt7(0x66, 1));
	ring_put(0);
	to_memory(gs.rb, GPU_RING_WORDS * 4u);
	reg_wr(gpu_core, 0x807u * 4u, gs.wptr);
	lck_mtx_unlock(gs.lock);

	bool ok = false;
	uint32_t rptr = reg_wait(gpu_core, 0x806u * 4u, 0xffffffffu, gs.wptr, 100000u, &ok);
	uint32_t trust = reg_rd(gpu_core, 0xf400u * 4u);
	uint32_t rbbm = reg_rd(gpu_core, 0x840u);
	unsigned waited_us = 0;
	while (ok && (trust != 0 || (rbbm & ~1u) != 0) && waited_us < 200000u) {
		spin_us(100);
		waited_us += 100;
		trust = reg_rd(gpu_core, 0xf400u * 4u);
		rbbm = reg_rd(gpu_core, 0x840u);
	}
	printf("a619: zap CP_SET_SECURE_MODE 0 (%u..%u): rptr=%u ok=%d wait=%uus trust=%#x hw_fault=%#x st1=%#x rbbm=%#x int0=%#x sGFSR=%#x cb_fsr=%#x\n",
	    first, gs.wptr, rptr, ok, waited_us, trust, reg_rd(gpu_core, 0x821u * 4u),
	    reg_rd(gpu_core, 0x825u * 4u), rbbm,
	    reg_rd(gpu_core, 0x201u * 4u), reg_rd(gpu_smmu, 0x48u),
	    gpu_cb ? reg_rd(gpu_cb, 0x58u) : 0u);
	if (trust != 0) {
		uint32_t st[8];
		for (unsigned i = 0; i < 8; i++) {
			reg_wr(gpu_core, 0x908u * 4u, i);
			st[i] = reg_rd(gpu_core, 0x909u * 4u);
		}
		printf("a619: sqe_stat=%#x %#x %#x %#x %#x %#x %#x %#x cp_int=%#x\n",
		    st[0], st[1], st[2], st[3], st[4], st[5], st[6], st[7],
		    reg_rd(gpu_core, 0x823u * 4u));
	}
	return ok && trust == 0;
}

/* ---- clock governor (optional boost above 650 MHz when RPM + SPMI S8 allow) ----------------- */

static const struct {
	uint16_t mhz;
	uint16_t lvl;
} gg_lv[] = {
	{ 266, 0x040 }, { 390, 0x080 }, { 490, 0x0c0 },
	{ 650, 0x100 }, { 770, 0x140 }, { 840, 0x180 }, { 900, 0x1a0 },
};

static unsigned
spmi_read_s8_vset(const struct hakios_spmi *arb, vm_offset_t obs)
{
	uint8_t bytes[2] = { 0, 0 };
	if (!obs || !arb->core) {
		return 0;
	}
	hakios_spmi_lock();
	const char *err = hakios_spmi_read(obs, 0x40u, bytes, 2);
	hakios_spmi_unlock();
	return err == NULL ? (((unsigned)bytes[1] << 8) | bytes[0]) : 0;
}

static void
a619_gov_thread(void *arg __unused, wait_result_t wr_unused __unused)
{
	int gov = 1, boost = 1;
	(void)PE_parse_boot_argn("a619gov", &gov, sizeof(gov));
	(void)PE_parse_boot_argn("a619boost", &boost, sizeof(boost));
	if (!gov) {
		return;
	}

	while (!gs.open && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		sleep_ms(200);
	}
	sleep_ms(3000);
	if (__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		return;
	}

	struct hakios_spmi arb = {0};
	vm_offset_t s8_obs = 0;
	if (hakios_spmi_map(&arb)) {
		for (uint32_t n = 0; n < arb.channels; n++) {
			uint32_t m = hakios_spmi_channel_map(&arb, n);
			if (m != 0 && SPMI_ID_OF(m) == 0x129u) {
				s8_obs = hakios_spmi_observer(&arb, n);
				break;
			}
		}
	}

	int binmax = (speed_bin == 0x00 || speed_bin == 0xbe) ? 6 : (speed_bin == 0xb1) ? 5 : 3;
	int cur = 3, max_idx = 3;
	bool rpm = hakios_rpm_glink_vote(RPM_RWGX, 0, RPM_VLVL, gg_lv[3].lvl);
	unsigned mv_nom = spmi_read_s8_vset(&arb, s8_obs), mv_top = 0;
	if (rpm && boost && binmax > 3) {
		(void)hakios_rpm_glink_vote(RPM_RWGX, 0, RPM_VLVL, gg_lv[binmax].lvl);
		spin_us(2000);
		mv_top = spmi_read_s8_vset(&arb, s8_obs);
		(void)hakios_rpm_glink_vote(RPM_RWGX, 0, RPM_VLVL, gg_lv[3].lvl);
		if (mv_top > mv_nom && mv_nom != 0) {
			max_idx = binmax;
		}
	}
	printf("a619: governor: bin=%#x rpm=%d mv=%u->%u max=%u MHz\n",
	    speed_bin, rpm, mv_nom, mv_top, gg_lv[max_idx].mhz);
	(void)set_pll0_mhz(gg_lv[3].mhz);

	unsigned samples = 0, busy = 0, low = 0;
	while (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
		if (!gs.open) {
			sleep_ms(100);
			continue;
		}
		bool active = gs.ready && fence_completed() != gs.seq;
		busy += active;
		samples++;
		if (samples >= 25) {
			unsigned pct = busy * 100u / samples;
			int next = cur;
			if (pct >= 97) {
				next = cur + 2 > max_idx ? max_idx : cur + 2;
				low = 0;
			} else if (pct >= 85) {
				next = cur + 1 > max_idx ? max_idx : cur + 1;
				low = 0;
			} else if (pct < 35) {
				if (++low >= 2 && cur > 0) {
					next = cur - 1;
					low = 0;
				}
			} else {
				low = 0;
			}
			if (next != cur) {
				if (next > cur && rpm) {
					(void)hakios_rpm_glink_vote(RPM_RWGX, 0, RPM_VLVL, gg_lv[next].lvl);
				}
				if (set_pll0_mhz(gg_lv[next].mhz)) {
					int prev = cur;
					cur = next;
					if (next < prev && rpm) {
						(void)hakios_rpm_glink_vote(RPM_RWGX, 0, RPM_VLVL, gg_lv[next].lvl);
					}
				}
			}
			samples = busy = 0;
		}
		sleep_ms(2);
	}
}

/* ---- parameter & readiness queries ----------------------------------------------------------- */

bool
hakios_a619_ready(void)
{
	return gs.open && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST);
}

uint32_t
hakios_a619_core_mhz(void)
{
	return gs.open ? cur_mhz : 0;
}

bool
hakios_a619_parameter(uint32_t which, uint64_t *value)
{
	switch (which) {
	case 0x01:      *value = 0; return true;                        /* GPU_ID: chip_id identifies A619 */
	case 0x02:      *value = 512u * 1024u; return true;             /* GMEM_SIZE */
	case 0x03:      *value = 0x06010900ull | ((uint64_t)speed_bin << 32); return true;
	case 0x04:      *value = (uint64_t)cur_mhz * 1000000ull; return true;
	case 0x05:      *value = mach_absolute_time(); return true;
	case 0x06:      *value = 0; return true;                        /* GMEM_BASE (HakiosMetal uses kGmemTexBase) */
	case 0x07:      *value = 1; return true;                        /* PRIORITIES */
	case 0x08:      *value = 0; return true;                        /* PP_PGTABLE */
	case 0x09:      *value = gpu_recoveries; return true;           /* FAULTS */
	case 0x0a:      *value = 0; return true;                        /* SUSPENDS */
	case 0x0e:      if (gpu_va_mode == 0) return false; *value = GPU_USER_LO; return true;
	case 0x0f:      if (gpu_va_mode == 0) return false; *value = GPU_USER_HI - GPU_USER_LO; return true;
	case 0x10:      *value = 14; return true;                       /* HIGHEST_BANK_BIT */
	case 0x11:      *value = 0; return true;                        /* RAYTRACING */
	case 0x12:      *value = 6; return true;                        /* UBWC_SWIZZLE */
	case 0x13:      *value = 0; return true;                        /* MACROTILE_MODE */
	default:        return false;
	}
}

bool
hakios_a619_recover(void)
{
	if (!gs.ready || !gpu_recover_arg || gpu_recoveries >= 64u) {
		return false;
	}
	gpu_recoveries++;
	return false;
}

/* ---- clean stop & panic quiesce -------------------------------------------------------------- */

void
hakios_a619_stop(void)
{
	if (!gs.open && !gs.ready) {
		return;
	}
	__atomic_store_n(&leaving, 1, __ATOMIC_SEQ_CST);
	gs.open = false;
	sleep_ms(5);

	uint32_t waited = 0;
	while (!hakios_a619_done(gs.seq) && waited < 5000u) {
		sleep_us(100);
		waited++;
	}
	printf("a619: stopping (%s after %u us)\n",
	    hakios_a619_done(gs.seq) ? "idle" : "STILL BUSY", waited * 100u);

	gs.ready = false;
	if (gpu_core) {
		reg_wr(gpu_core, 0x808u * 4u, 0);       /* stop SQE */
	}
	if (gpu_smmu) {
		reg_wr(gpu_smmu, 0x800u, 0);            /* SMR0 = invalid */
		reg_wr(gpu_smmu, 0xc00u, 0x200ffu);     /* S2CR0 = fault */
	}
	if (gpu_cb) {
		reg_wr(gpu_cb, 0x0u, 0);                /* SCTLR.M = 0 */
		gmmu_tlb_sync();
	}
	if (zap_loaded) {
		/* Leave TrustZone PAS 13 intact across warm boots; GPU SMMU & SQE are stopped above */
		zap_loaded = false;
	}
	if (gpu_cc) {
		reg_wr(gpu_cc, 0x0u, reg_rd(gpu_cc, 0x0u) & ~1u);
	}
}

void
hakios_a619_quiesce(void)
{
	__atomic_store_n(&leaving, 1, __ATOMIC_SEQ_CST);
	gs.open = false;
	sleep_ms(5);
	gs.ready = false;
	if (gpu_smmu) {
		reg_wr(gpu_smmu, 0x800u, 0);
		reg_wr(gpu_smmu, 0xc00u, 0x200ffu);
	}
	if (gpu_cb) {
		reg_wr(gpu_cb, 0x0u, 0);
	}
	zap_loaded = false;
}

/* ---- driver initialization ------------------------------------------------------------------- */

void
hakios_a619_init(void)
{
	int gpu_arg = 0;
	if (!PE_parse_boot_argn("gpu", &gpu_arg, sizeof(gpu_arg)) || !gpu_arg) {
		return;
	}
	uint32_t max_stage = 99;
	(void)PE_parse_boot_argn("a619_stage", &max_stage, sizeof(max_stage));
	(void)PE_parse_boot_argn("gpu_va", &gpu_va_mode, sizeof(gpu_va_mode));
	(void)PE_parse_boot_argn("gpu_recover", &gpu_recover_arg, sizeof(gpu_recover_arg));

	/* Speed bin fuse */
	vm_offset_t qf = ml_io_map_unmappable(A619_QFPROM_PA, 0x1000u, VM_WIMG_IO);
	if (qf) {
		speed_bin = (reg_rd(qf, 0x14u) >> 8) & 0xffu;
		ml_io_unmap(trunc_page(qf), round_page(0x1000u + (vm_size_t)(A619_QFPROM_PA & PAGE_MASK)));
	}
	say("a619: stage 1: fuse=%#x (max_stage=%u)\n", speed_bin, max_stage);

	/* Check GX rail (PM6125 S8 = SPMI 0x129) before touching GX GDSC */
	{
		struct hakios_spmi arb = {0};
		vm_offset_t s8_obs = 0;
		if (hakios_spmi_map(&arb)) {
			for (uint32_t n = 0; n < arb.channels; n++) {
				uint32_t m = hakios_spmi_channel_map(&arb, n);
				if (m != 0 && SPMI_ID_OF(m) == 0x129u) {
					s8_obs = hakios_spmi_observer(&arb, n);
					break;
				}
			}
		}
		if (s8_obs && arb.core) {
			uint8_t en = 0, st = 0;
			unsigned mv = spmi_read_s8_vset(&arb, s8_obs);
			hakios_spmi_lock();
			(void)hakios_spmi_read(s8_obs, 0x08u, &st, 1);
			(void)hakios_spmi_read(s8_obs, 0x46u, &en, 1);
			hakios_spmi_unlock();
			say("a619: gx rail PM6125 S8 vset=%u mV status1=%#x en_ctl=%#x\n", mv, st, en);
			if (!(en & 0x80u)) {
				unsigned rpm_en = 1;
				(void)PE_parse_boot_argn("rpm_glink", &rpm_en, sizeof(rpm_en));
				if (rpm_en) {
					for (int w = 0; w < 40 && !hakios_rpm_glink_ready(); w++) {
						sleep_ms(100);
					}
				}
				if (hakios_rpm_glink_ready()) {
					(void)hakios_rpm_glink_vote(RPM_RWGX, 0, RPM_VLVL, 0x100u);
					spin_us(2000);
					hakios_spmi_lock();
					(void)hakios_spmi_read(s8_obs, 0x46u, &en, 1);
					hakios_spmi_unlock();
					say("a619: gx rail voted on via RPM: en_ctl=%#x\n", en);
				}
			}
		}
	}

	/* 1. Power CX + GX domains via blair GCC & GPUCC */
	vm_offset_t gcc = ml_io_map(A619_GCC_PA + 0x36000u, 0x1000u);
	vm_offset_t gcc79 = ml_io_map(A619_GCC_PA + 0x79000u, 0x1000u);
	gpu_cc = ml_io_map(A619_GPUCC_PA, 0x9000u);
	if (!gcc || !gcc79 || !gpu_cc) {
		printf("a619: failed to map GCC/GPUCC\n");
		return;
	}
	if (reg_rd(gcc, 0x004u) & 0x80000000u) {
		printf("a619: gpu_cfg_ahb off, cannot access GPUCC\n");
		return;
	}

	reg_wr(gcc79, 0x004u, reg_rd(gcc79, 0x004u) | (1u << 15));
	spin_us(10);

	uint32_t g = reg_rd(gpu_cc, 0x106cu);
	g &= ~(0x6u | (0xfu << 20) | (0xfu << 16) | (0xfu << 12));
	g |= (2u << 20) | (8u << 16) | (8u << 12);
	reg_wr(gpu_cc, 0x106cu, g);
	reg_wr(gpu_cc, 0x106cu, g & ~1u);
	spin_us(1);
	bool ok = false;
	(void)reg_wait(gpu_cc, 0x1540u, 0x80000000u, 0x80000000u, 500, &ok);
	if (!ok) {
		printf("a619: CX GDSC timeout\n");
		return;
	}

	branch_on(gcc, 0x00cu, "gcc_memnoc_gfx");
	branch_on(gcc, 0x018u, "gcc_snoc_dvm_gfx");
	branch_on(gpu_cc, 0x1078u, "gpucc_ahb");
	branch_on(gpu_cc, 0x109cu, "gpucc_cxo");
	branch_on(gpu_cc, 0x108cu, "gpucc_cx_snoc_dvm");
	branch_on(gpu_cc, 0x1098u, "gpucc_cx_gmu");

	static const uint32_t bcr[] = { 0x1008u, 0x1160u, 0x8004u };
	for (unsigned i = 0; i < 3; i++) {
		reg_wr(gpu_cc, bcr[i], reg_rd(gpu_cc, bcr[i]) | 1u);
	}
	spin_us(1);
	for (unsigned i = 0; i < 3; i++) {
		reg_wr(gpu_cc, bcr[i], reg_rd(gpu_cc, bcr[i]) & ~1u);
	}
	reg_wr(gpu_cc, 0x1508u, reg_rd(gpu_cc, 0x1508u) | 0x10u);
	spin_us(1);
	reg_wr(gpu_cc, 0x1508u, reg_rd(gpu_cc, 0x1508u) & ~0x10u);
	reg_wr(gpu_cc, 0x1508u, reg_rd(gpu_cc, 0x1508u) & ~1u);
	reg_wr(gpu_cc, 0x100cu, reg_rd(gpu_cc, 0x100cu) & ~1u);
	(void)reg_wait(gpu_cc, 0x100cu, 0x80000000u, 0x80000000u, 2000, &ok);
	if (!ok) {
		printf("a619: GX GDSC timeout\n");
		return;
	}
	spin_us(1);
	reg_wr(gpu_cc, 0x1020u, 0);
	reg_wr(gpu_cc, 0x101cu, reg_rd(gpu_cc, 0x101cu) | 1u);
	(void)reg_wait(gpu_cc, 0x101cu, 1u, 0, 1000, &ok);
	branch_on(gpu_cc, 0x1060u, "gpucc_gx_cxo");
	branch_on(gpu_cc, 0x1054u, "gpucc_gx_gfx3d");
	branch_on(gpu_cc, 0x10a4u, "gpucc_cx_gfx3d");
	branch_on(gpu_cc, 0x10a8u, "gpucc_cx_gfx3d_slv");

	static const uint32_t need_clks[] = { 0x1078u, 0x1060u, 0x1054u, 0x10a4u, 0x10a8u };
	for (unsigned i = 0; i < sizeof(need_clks) / sizeof(need_clks[0]); i++) {
		uint32_t cv = reg_rd(gpu_cc, need_clks[i]);
		if (cv & 0x80000000u) {
			say("a619: clock %#x still off (%#x); refusing GPU MMIO\n", need_clks[i], cv);
			return;
		}
	}
	say("a619: stage 1 done (CX+GX GDSC & clocks on)\n");
	if (max_stage < 2) {
		return;
	}

	/* 2. Map GPU core & SMMU, configure CB bypass + 39-bit S1 page table */
	gpu_core = ml_io_map(A619_GPU_PA, 0x40000u);
	gpu_smmu = ml_io_map(A619_SMMU_PA, 0x10000u);
	if (!gpu_core || !gpu_smmu) {
		printf("a619: failed to map GPU/SMMU\n");
		return;
	}

	uint32_t idr1 = reg_rd(gpu_smmu, 0x24u);
	uint32_t pg = (idr1 & 0x80000000u) ? 0x10000u : 0x1000u;
	uint32_t npage = 1u << (((idr1 >> 28) & 7u) + 1u);
	uint32_t ncb = idr1 & 0xffu;
	if (ncb == 0 || 2u * npage * pg > 0x10000u) {
		printf("a619: unexpected SMMU layout sIDR1=%#x\n", idr1);
		return;
	}
	smmu_cb_idx = ncb - 1u;
	gpu_cb = gpu_smmu + npage * pg + smmu_cb_idx * pg;

	reg_wr(gpu_smmu, 0x48u, reg_rd(gpu_smmu, 0x48u));
	reg_wr(gpu_cb, 0x0u, 0);
	reg_wr(gpu_cb, 0x58u, reg_rd(gpu_cb, 0x58u));
	reg_wr(gpu_smmu, pg + 0x800u + 4u * smmu_cb_idx, 1u);          /* CBA2R: VA64 */
	reg_wr(gpu_smmu, pg + 4u * smmu_cb_idx, 1u << 16);              /* CBAR: S1 translate, S2 bypass */
	reg_wr(gpu_smmu, 0xc00u, smmu_cb_idx);                          /* S2CR0 -> cb */
	reg_wr(gpu_smmu, 0x800u, 0x80000000u);                          /* SMR0: valid, stream 0, mask 0 */

	if (reg_rd(gpu_smmu, 0x800u) != 0x80000000u ||
	    (reg_rd(gpu_smmu, 0xc00u) & 0xffu) != smmu_cb_idx) {
		printf("a619: SMMU bypass config rejected\n");
		return;
	}

	uint32_t mmu_on = 1;
	(void)PE_parse_boot_argn("a619mmu", &mmu_on, sizeof(mmu_on));
	if (mmu_on && !gmmu_enable(gpu_cb)) {
		return;
	}
	say("a619: stage 2 done (SMMU cb%u, gmmu=%d)\n", smmu_cb_idx, gmmu.on);
	if (max_stage < 3) {
		return;
	}

	/* 3. Load SQE firmware & allocate contiguous kernel buffers */
	uint64_t sqe_sz = 0;
	const uint8_t *sqe_fw = hakios_image_file("fw", "a630_sqe.fw", &sqe_sz, NULL);
	if (!sqe_fw || sqe_sz < 8 || sqe_sz - 4 > 0x10000u) {
		printf("a619: missing or bad fw/a630_sqe.fw (%llu)\n", sqe_sz);
		return;
	}

	vm_offset_t sqe_va = 0, ring_va = 0;
	if (kmem_alloc_contig(kernel_map, &sqe_va, 0x10000u, PAGE_MASK, 0, 0,
	    KMA_KOBJECT | KMA_ZERO | KMA_DATA, VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS ||
	    kmem_alloc(kernel_map, &ring_va, PAGE_SIZE, KMA_KOBJECT | KMA_ZERO | KMA_DATA,
	    VM_KERN_MEMORY_IOKIT) != KERN_SUCCESS) {
		printf("a619: buffer allocation failed\n");
		return;
	}
	uint64_t sqe_pa = kvtophys(sqe_va);
	uint64_t ring_base_pa = kvtophys(ring_va);
	if (sqe_pa < 0x80000000ull || sqe_pa + 0x10000u > 0x400000000ull ||
	    ring_base_pa < 0x80000000ull || ring_base_pa + PAGE_SIZE > 0x400000000ull) {
		printf("a619: physical addresses outside identity map (%#llx, %#llx)\n", sqe_pa, ring_base_pa);
		return;
	}

	memcpy((void *)sqe_va, sqe_fw + 4, (size_t)(sqe_sz - 4));
	to_memory((void *)sqe_va, 0x10000u);

	gs.rb = (uint32_t *)ring_va;
	gs.rb_pa = ring_base_pa;
	gs.fence = (volatile uint32_t *)(ring_va + 0x2000u);
	gs.fence_pa = ring_base_pa + 0x2000u;
	to_memory((void *)__DEVOLATILE(void *, gs.fence), 64u);
	gs.scratch = (uint32_t *)(ring_va + 0x3000u);
	gs.scratch_pa = ring_base_pa + 0x3000u;
	gs.lock = lck_mtx_alloc_init(lck_grp_alloc_init("a619_gpu", LCK_GRP_ATTR_NULL), LCK_ATTR_NULL);

	/* 4. Start CP, enable SPTPRAC & PLL0 (532 MHz), authenticate zap, run smoke tests */
	if (!holi_hw_init(gpu_core, sqe_pa, gs.rb_pa)) {
		return;
	}
	gs.ready = true;
	say("a619: stage 3 done (holi_hw_init + CP_ME_INIT ok)\n");
	if (max_stage < 4) {
		gs.ready = false;
		return;
	}

	if (!sptprac_enable()) {
		printf("a619: warning: SPTPRAC enable readback unexpected\n");
	}
	uint32_t mhz = 532;
	(void)PE_parse_boot_argn("a619mhz", &mhz, sizeof(mhz));
	if (mhz < 266) {
		mhz = 266;
	}
	if (mhz > 650) {
		mhz = 650;
	}
	if (set_pll0_mhz(mhz)) {
		cur_mhz = mhz;
	}
	say("a619: stage 4 done: core clock now %u MHz (measured %u MHz)\n", cur_mhz, measure_core_mhz(gpu_core));
	if (max_stage < 5) {
		gs.ready = false;
		return;
	}

	int zap = 1;
	(void)PE_parse_boot_argn("a619zap", &zap, sizeof(zap));
	if (zap && !zap_load()) {
		printf("a619: zap load failed\n");
		gs.ready = false;
		return;
	}
	say("a619: stage 5 done (zap ok=%d)\n", zap_loaded);
	if (max_stage < 6) {
		gs.ready = false;
		return;
	}

	/* Physical submission sanity test */
	gs.scratch[0x200] = 0;
	gs.scratch[0] = pkt7(0x3d, 3);
	gs.scratch[1] = (uint32_t)(gs.scratch_pa + 0x800u);
	gs.scratch[2] = (uint32_t)((gs.scratch_pa + 0x800u) >> 32);
	gs.scratch[3] = 0xc0ffee03u;
	to_memory(gs.scratch, 4096u);
	uint64_t iba = gs.scratch_pa;
	uint32_t ibn = 4;
	uint32_t seq = a619_submit_raw(&iba, &ibn, 1);
	if (!seq || !a619_wait(seq, 200)) {
		hakios_a619_report("smoke ib1");
		gs.ready = false;
		return;
	}

	/* Translated VA test */
	if (gmmu.on) {
		uint64_t test_va = GPU_USER_LO + 0x5000ull;
		if (!hakios_a619_map(test_va, gs.scratch_pa, false)) {
			gs.ready = false;
			return;
		}
		hakios_a619_mapped();
		gs.scratch[0x201] = 0;
		gs.scratch[0] = pkt7(0x3d, 3);
		gs.scratch[1] = (uint32_t)(test_va + 0x804u);
		gs.scratch[2] = (uint32_t)((test_va + 0x804u) >> 32);
		gs.scratch[3] = 0xc0ffee05u;
		to_memory(gs.scratch, 4096u);
		seq = a619_submit_raw(&iba, &ibn, 1);
		bool ok_va = seq && a619_wait(seq, 200);
		hakios_cache_flush((vm_offset_t)&gs.scratch[0x201], (vm_offset_t)&gs.scratch[0x201] + 64u);
		hakios_barrier();
		uint32_t got = gs.scratch[0x201];
		(void)hakios_a619_unmap(test_va, 4096u);
		if (!ok_va || got != 0xc0ffee05u) {
			printf("a619: GMMU VA write test failed (ok=%d got=%#x)\n", ok_va, got);
			hakios_a619_report("smoke gmmu");
			gs.ready = false;
			return;
		}
	}

	gs.open = true;
	say("a619: Adreno 619 ready (%u MHz, GMMU %s, speed bin %#x)\n",
	    cur_mhz, gmmu.on ? "on" : "bypass", speed_bin);

	HakiosGPUStart();

	thread_t gt;
	if (kernel_thread_start(a619_gov_thread, NULL, &gt) == KERN_SUCCESS) {
		thread_deallocate(gt);
	}
}
