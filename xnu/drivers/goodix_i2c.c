/*
 * Goodix GTX8 (GT9896) touch controller on I2C (board: touch-i2c { }, feature "touch-goodix-i2c").
 * Uses bit-banged I2C via board/i2c_gpio.h on the SoC's TLMM pins, powering optional GPIO
 * supplies (analog-enable / io-enable) and polling the interrupt line.
 */
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_types.h>
#include <machine/machine_routines.h>
#include <pexpert/pexpert.h>
#include <sys/board/input.h>
#include <sys/systm.h>

#include "kernel.h"
#include "board.h"
#include "log.h"

static vm_offset_t tlmm;
static bool leaving, busy, on_bus, started;

HAKIOS_DEFINE_SAY(!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST) && ml_get_interrupts_enabled())

#include "mmio.h"
#include "time.h"

#define wait_ms(ms)             hakios_wait_ms((ms), __atomic_load_n(&leaving, __ATOMIC_SEQ_CST))

#define POLL_MS                 8       /* 125 Hz poll when active or IRQ low */
#define IDLE_LOOKS              10
#define LIFT_US                 250000
#define READS_FAILED_MOST       32
#define GOODIX_MAX_CONTACTS     10

/* Goodix GTX8 (Yellowstone GT9896) registers from goodix_cfg_group.bin */
#define GTX8_REG_FW_VERSION     0x4014
#define GTX8_REG_PID            0x4022
#define GTX8_REG_COOR           0x4180
#define GTX8_COOR_TOUCH_FLAG    0x80
#define GTX8_POINT_SIZE         8

#define TLMM_PHYS               (hakios_board()->pins.tlmm)
#define HAKIOS_TLMM             tlmm
#include "tlmm.h"

#define WIRED                   (&hakios_board()->touch_i2c)
#define PIN_SDA                 ((unsigned)WIRED->sda)
#define PIN_SCL                 ((unsigned)WIRED->scl)
#define PIN_INT                 ((unsigned)WIRED->interrupt)
#define PIN_RESET               ((unsigned)WIRED->reset)
#define PIN_AVDD                ((unsigned)WIRED->analog_enable)
#define HAS_AVDD                (WIRED->analog_enable >= 0)
#define PIN_DVDD                ((unsigned)WIRED->io_enable)
#define HAS_DVDD                (WIRED->io_enable >= 0)

#include "i2c_gpio.h"

static struct i2c_gpio i2c_bus;
static uint8_t active_addr;
static uint32_t bus_found_cfg[2], bus_found_io[2];
static bool bus_found;

#define KEPT_PINS               4
static unsigned pin_number[KEPT_PINS];
static uint32_t pin_found_cfg[KEPT_PINS], pin_found_io[KEPT_PINS];
static unsigned pins_kept;
static bool powered;

static uint32_t flip, trace = 1;
static uint32_t panel_x = 8640, panel_y = 19200, contacts = GOODIX_MAX_CONTACTS;
static struct { bool down, seen; uint32_t x, y; } contact[GOODIX_MAX_CONTACTS];
static struct { uint32_t looks, reports, touches, bad, failed; } seen;
static uint64_t believed_at;

static void
show_pin(unsigned pin, const char *what)
{
	uint32_t cfg = rd(GPIO_CFG(pin)), io = rd(GPIO_IO(pin));

	say("goodix_i2c: gpio%u (%s): fn %u, pull %u, %u mA, %s, reads %u\n", pin, what, (cfg >> 2) & 15, cfg & 3,
	    (((cfg >> 6) & 7) + 1) * 2, (cfg & CFG_OUTPUT) ? (io & 2 ? "out-hi" : "out-lo") : "in", io & 1);
}

static void
bus_record(void)
{
	if (__atomic_load_n(&bus_found, __ATOMIC_SEQ_CST)) {
		return;
	}
	bus_found_cfg[0] = rd(GPIO_CFG(i2c_bus.sda));
	bus_found_cfg[1] = rd(GPIO_CFG(i2c_bus.scl));
	bus_found_io[0] = rd(GPIO_IO(i2c_bus.sda));
	bus_found_io[1] = rd(GPIO_IO(i2c_bus.scl));
	__atomic_store_n(&bus_found, true, __ATOMIC_SEQ_CST);
}

static void
bus_give_back(void)
{
	for (unsigned i = 0; i < 2; i++) {
		i2c_bus.found_cfg[i] = bus_found_cfg[i];
		i2c_bus.found_io[i] = bus_found_io[i];
	}
	i2c_gpio_give_back(&i2c_bus);
	__atomic_store_n(&on_bus, false, __ATOMIC_SEQ_CST);
}

static bool
bus_take(void)
{
	unsigned clocks = 0;

	bus_record();
	__atomic_store_n(&on_bus, true, __ATOMIC_SEQ_CST);
	if (i2c_gpio_take(&i2c_bus)) {
		return true;
	}
	if (i2c_gpio_unwedge(&i2c_bus, &clocks)) {
		say("goodix_i2c: bus unwedged after %u clocks\n", clocks);
		return true;
	}
	bus_give_back();
	return false;
}

static bool
reg_read(uint8_t addr, uint16_t reg, uint8_t *buf, unsigned len)
{
	bool ok;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	ok = i2c_gpio_write(&i2c_bus, (uint8_t)(addr << 1)) &&
	    i2c_gpio_write(&i2c_bus, (uint8_t)(reg >> 8)) &&
	    i2c_gpio_write(&i2c_bus, (uint8_t)(reg & 0xff));
	if (ok) {
		i2c_gpio_start(&i2c_bus);
		ok = i2c_gpio_write(&i2c_bus, (uint8_t)((addr << 1) | 1));
	}
	for (unsigned i = 0; ok && i < len; i++) {
		buf[i] = i2c_gpio_read(&i2c_bus, i + 1 < len);
	}
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	return ok;
}

static bool
reg_write_u8(uint8_t addr, uint16_t reg, uint8_t val)
{
	bool ok;

	if (!bus_take()) {
		return false;
	}
	i2c_gpio_start(&i2c_bus);
	ok = i2c_gpio_write(&i2c_bus, (uint8_t)(addr << 1)) &&
	    i2c_gpio_write(&i2c_bus, (uint8_t)(reg >> 8)) &&
	    i2c_gpio_write(&i2c_bus, (uint8_t)(reg & 0xff)) &&
	    i2c_gpio_write(&i2c_bus, val);
	i2c_gpio_stop(&i2c_bus);
	bus_give_back();
	return ok;
}

static void
pins_record(void)
{
	pins_kept = 0;
	pin_number[pins_kept++] = PIN_RESET;
	pin_number[pins_kept++] = PIN_INT;
	if (HAS_AVDD) {
		pin_number[pins_kept++] = PIN_AVDD;
	}
	if (HAS_DVDD) {
		pin_number[pins_kept++] = PIN_DVDD;
	}
	for (unsigned i = 0; i < pins_kept; i++) {
		pin_found_cfg[i] = rd(GPIO_CFG(pin_number[i]));
		pin_found_io[i] = rd(GPIO_IO(pin_number[i]));
	}
	__atomic_store_n(&powered, true, __ATOMIC_SEQ_CST);
}

static void
power_off(void)
{
	if (!__atomic_load_n(&powered, __ATOMIC_SEQ_CST)) {
		return;
	}
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	for (unsigned i = 0; i < pins_kept; i++) {
		if (pin_number[i] != PIN_RESET) {
			wr(GPIO_IO(pin_number[i]), pin_found_io[i] & 2);
		}
		wr(GPIO_CFG(pin_number[i]), pin_found_cfg[i]);
	}
	__atomic_store_n(&powered, false, __ATOMIC_SEQ_CST);
}

static void
contacts_release(void)
{
	for (uint32_t id = 0; id < GOODIX_MAX_CONTACTS; id++) {
		if (contact[id].down) {
			contact[id].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, id, contact[id].x, contact[id].y);
		}
	}
}

static bool
any_down(void)
{
	for (uint32_t id = 0; id < GOODIX_MAX_CONTACTS; id++) {
		if (contact[id].down) {
			return true;
		}
	}
	return false;
}

static bool
bring_up_and_identify(void)
{
	uint8_t ver[40] = { 0 };
	const uint8_t addrs[2] = { WIRED->address, WIRED->address == 0x5d ? 0x14 : 0x5d };

	show_pin(PIN_SDA, "SDA");
	show_pin(PIN_SCL, "SCL");
	show_pin(PIN_INT, "INT");
	show_pin(PIN_RESET, "RST");
	if (HAS_AVDD) {
		show_pin(PIN_AVDD, "AVDD");
	}
	if (HAS_DVDD) {
		show_pin(PIN_DVDD, "DVDD");
	}

	pins_record();
	gpio_output(PIN_RESET, false, PULL_NONE, 2);
	gpio_configure(PIN_INT, 0, PULL_UP, 2, false);
	if (HAS_DVDD) {
		gpio_output(PIN_DVDD, true, PULL_NONE, 2);
	}
	wait_ms(2);
	if (HAS_AVDD) {
		gpio_output(PIN_AVDD, true, PULL_NONE, 2);
	}
	wait_ms(12);
	gpio_set(PIN_RESET, true);
	wait_ms(200);

	for (unsigned attempt = 0; attempt < 8 && !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); attempt++) {
		for (unsigned a = 0; a < 2; a++) {
			if (reg_read(addrs[a], GTX8_REG_FW_VERSION, ver, sizeof(ver))) {
				active_addr = addrs[a];
				say("goodix_i2c: chip at 0x%02x PID=\"%c%c%c%c\" fw=%02x.%02x.%02x.%02x\n",
				    active_addr,
				    (ver[14] >= 32 && ver[14] < 127) ? ver[14] : '.',
				    (ver[15] >= 32 && ver[15] < 127) ? ver[15] : '.',
				    (ver[16] >= 32 && ver[16] < 127) ? ver[16] : '.',
				    (ver[17] >= 32 && ver[17] < 127) ? ver[17] : '.',
				    ver[22], ver[23], ver[24], ver[25]);
				return true;
			}
		}
		wait_ms(100);
	}
	say("goodix_i2c: no ACK at 0x%02x or 0x%02x\n", addrs[0], addrs[1]);
	return false;
}

static void
decode_and_post(const uint8_t *buf, uint32_t count)
{
	static unsigned shown;

	believed_at = now_us();
	for (uint32_t id = 0; id < GOODIX_MAX_CONTACTS; id++) {
		contact[id].seen = false;
	}
	for (uint32_t i = 0; i < count; i++) {
		const uint8_t *t = buf + 8 + GTX8_POINT_SIZE * i;
		uint32_t id = t[1] & 0x0f;
		uint32_t raw_x = ((uint32_t)t[2] << 8) | (uint32_t)t[3];
		uint32_t raw_y = ((uint32_t)t[4] << 8) | (uint32_t)t[5];
		uint32_t x, y;

		if (id >= contacts || raw_x > panel_x || raw_y > panel_y) {
			continue;
		}
		if (trace && shown < 20) {
			shown++;
			say("goodix_i2c: finger %u raw=(%u,%u) of (%u,%u)\n", id, raw_x, raw_y, panel_x, panel_y);
		}
		x = raw_x >= panel_x ? 65535 : raw_x * 65535 / panel_x;
		y = raw_y >= panel_y ? 65535 : raw_y * 65535 / panel_y;
		if (flip & 1) {
			x = 65535 - x;
		}
		if (flip & 2) {
			y = 65535 - y;
		}
		contact[id].seen = true;
		if (!contact[id].down) {
			hakios_touch_post(HAKIOS_TOUCH_DOWN, id, x, y);
		} else if (contact[id].x != x || contact[id].y != y) {
			hakios_touch_post(HAKIOS_TOUCH_MOVE, id, x, y);
		}
		contact[id].down = true;
		contact[id].x = x;
		contact[id].y = y;
		seen.touches++;
	}
	for (uint32_t id = 0; id < GOODIX_MAX_CONTACTS; id++) {
		if (contact[id].down && !contact[id].seen) {
			contact[id].down = false;
			hakios_touch_post(HAKIOS_TOUCH_UP, id, contact[id].x, contact[id].y);
		}
	}
}

static void
poll_once(unsigned tick)
{
	static uint8_t buf[8 + GTX8_POINT_SIZE * GOODIX_MAX_CONTACTS + 4];
	static unsigned consec_fail;
	bool pending = !gpio_get(PIN_INT);
	bool down = any_down();

	if (!pending && !down && tick % IDLE_LOOKS != 0) {
		return;
	}
	seen.looks++;
	/* Read 8-byte Yellowstone event header + up to 2 contacts + tail (26 bytes) */
	if (!reg_read(active_addr, GTX8_REG_COOR, buf, 26)) {
		seen.failed++;
		if (++consec_fail == READS_FAILED_MOST) {
			say("goodix_i2c: %u reads failed in a row, releasing\n", consec_fail);
			contacts_release();
		}
		return;
	}
	consec_fail = 0;
	if (!(buf[0] & GTX8_COOR_TOUCH_FLAG)) {
		if (buf[0] != 0) {
			(void)reg_write_u8(active_addr, GTX8_REG_COOR, 0);
		}
		if (down && now_us() - believed_at >= LIFT_US) {
			contacts_release();
		}
		return;
	}
	uint8_t hsum = 0;
	for (unsigned i = 0; i < 7; i++) {
		hsum += buf[i];
	}
	uint32_t count = buf[2] & 0x0f;
	if (count > contacts) {
		count = contacts;
	}
	if (count > 2 && !reg_read(active_addr, GTX8_REG_COOR + 26, buf + 26, GTX8_POINT_SIZE * (count - 2))) {
		(void)reg_write_u8(active_addr, GTX8_REG_COOR, 0);
		return;
	}
	(void)reg_write_u8(active_addr, GTX8_REG_COOR, 0);
	if (hsum != buf[7]) {
		seen.bad++;
		return;
	}
	if (count > 0) {
		uint32_t psum = 0;
		uint32_t plen = GTX8_POINT_SIZE * count;
		for (uint32_t i = 0; i < plen; i++) {
			psum += buf[8 + i];
		}
		uint32_t expected = ((uint32_t)buf[8 + plen] << 8) | (uint32_t)buf[8 + plen + 1];
		if ((psum & 0xffff) != expected) {
			seen.bad++;
			return;
		}
	}
	seen.reports++;
	decode_and_post(buf, count);
}

static void
goodix_i2c_thread(__unused void *parameter, __unused wait_result_t result)
{
	tlmm = ml_io_map(TLMM_PHYS, TLMM_SIZE);
	if (tlmm == 0) {
		say("goodix_i2c: cannot map TLMM\n");
		thread_terminate(current_thread());
		return;
	}
	if (!bring_up_and_identify()) {
		power_off();
		thread_terminate(current_thread());
		return;
	}
	say("goodix_i2c: ready (%u x %u, %u contacts, gpio%u INT)\n", panel_x, panel_y, contacts, PIN_INT);
	believed_at = now_us();
	for (unsigned tick = 1; !__atomic_load_n(&leaving, __ATOMIC_SEQ_CST); tick++) {
		__atomic_store_n(&busy, true, __ATOMIC_SEQ_CST);
		if (!__atomic_load_n(&leaving, __ATOMIC_SEQ_CST)) {
			poll_once(tick);
		}
		__atomic_store_n(&busy, false, __ATOMIC_SEQ_CST);
		wait_ms(POLL_MS);
	}
	contacts_release();
	power_off();
	thread_terminate(current_thread());
}

void
hakios_goodix_i2c_init(void)
{
	const struct hakios_board *b = hakios_board();
	int32_t enabled = 0;
	thread_t thread;

	if (!PE_parse_boot_argn("touchscreen", &enabled, sizeof(enabled)) || enabled <= 0) {
		return;
	}
	if (b == NULL || b->pins.tlmm == 0 || b->touch_i2c.address == 0) {
		say("goodix_i2c: incomplete board touch-i2c config\n");
		return;
	}
	i2c_bus.sda = WIRED->sda;
	i2c_bus.scl = WIRED->scl;
	panel_x = WIRED->max_x ? WIRED->max_x : 8640;
	panel_y = WIRED->max_y ? WIRED->max_y : 19200;
	contacts = (WIRED->contacts >= 1 && WIRED->contacts <= GOODIX_MAX_CONTACTS) ? WIRED->contacts : GOODIX_MAX_CONTACTS;
	(void)PE_parse_boot_argn("touch_flip", &flip, sizeof(flip));
	(void)PE_parse_boot_argn("touch_trace", &trace, sizeof(trace));
	started = true;
	if (kernel_thread_start(goodix_i2c_thread, NULL, &thread) != KERN_SUCCESS) {
		started = false;
		say("goodix_i2c: failed to start thread\n");
		return;
	}
	thread_deallocate(thread);
}

void
hakios_goodix_i2c_quiesce(void)
{
	if (!started) {
		return;
	}
	__atomic_store_n(&leaving, true, __ATOMIC_SEQ_CST);
	for (int i = 0; i < 2000 && __atomic_load_n(&busy, __ATOMIC_SEQ_CST); i++) {
		spin_us(100);
	}
	if (__atomic_load_n(&on_bus, __ATOMIC_SEQ_CST) && __atomic_load_n(&bus_found, __ATOMIC_SEQ_CST)) {
		i2c_gpio_stop(&i2c_bus);
		bus_give_back();
	}
	power_off();
	say("goodix_i2c: stopped (%u reports, %u touches in %u looks)\n", seen.reports, seen.touches, seen.looks);
}
