/*
 * Spy-Bi-Wire JTAG access to the original MSP430 CPU core (1xx/2xx/4xx, JTAG ID 0x89).
 * Read path, main flash erase and write ported from TI SLAU320 Replicator430 (JTAGfunc430.c / LowLevelFunc430.c,
 * Copyright (C) 2016 Texas Instruments Incorporated, BSD-3-Clause) via ddcc/Replicator430.
 */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/logging/log.h>
#include "jtag430.h"

LOG_MODULE_REGISTER(jtag430, LOG_LEVEL_INF);

#define IR_CNTRL_SIG_16BIT   0xC8
#define IR_CNTRL_SIG_CAPTURE 0x28
#define IR_CNTRL_SIG_RELEASE 0xA8
#define IR_DATA_16BIT        0x82
#define IR_ADDR_16BIT        0xC1
#define IR_ADDR_CAPTURE      0x21
#define IR_DATA_TO_ADDR      0xA1
#define IR_BYPASS            0xFF
#define JTAG_ID              0x89
#define MAX_ENTRY_TRY        7

BUILD_ASSERT(DT_NODE_HAS_PROP(DT_PATH(zephyr_user), sbwtck_gpios) &&
	     DT_NODE_HAS_PROP(DT_PATH(zephyr_user), sbwtdio_gpios),
	     "add sbwtck-gpios and sbwtdio-gpios to zephyr,user in boards/<board>.overlay");

#define SBW_LOW_MAX_NS 7000 /* SBWTCK low longer than this makes the target leave SBW */

static const struct gpio_dt_spec tck = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), sbwtck_gpios);
static const struct gpio_dt_spec tdio = GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), sbwtdio_gpios);

/* Last TCLK level (TCLK = TDI in Run-Test/Idle) */
static bool tclk_saved = true;

/* Busy-loop count for CONFIG_SBW_HALF_PERIOD_NS, calibrated at start-up. k_busy_wait() is
 * not used: its call overhead is several us on some MCUs, too coarse for the 7 us limit. */
static uint32_t dly_loops;

static inline void spin(uint32_t loops)
{
	for (volatile uint32_t i = loops; i; i--) {
	}
}

static inline void dly(void)
{
	spin(dly_loops);
}

static uint32_t cycles_to_ns(uint32_t cycles)
{
	return (uint32_t)((uint64_t)cycles * NSEC_PER_SEC / sys_clock_hw_cycles_per_sec());
}

static inline void tck_set(bool v)
{
	v ? gpio_port_set_bits_raw(tck.port, BIT(tck.pin))
	  : gpio_port_clear_bits_raw(tck.port, BIT(tck.pin));
}

static inline void dio_set(bool v)
{
	v ? gpio_port_set_bits_raw(tdio.port, BIT(tdio.pin))
	  : gpio_port_clear_bits_raw(tdio.port, BIT(tdio.pin));
}

/* One SBW slot driven by the probe. IRQs are locked only around the SBWTCK low phase:
 * that is the phase with the 7 us limit, the high phase may be stretched freely. */
static void slot(bool v)
{
	dio_set(v);
	dly();
	unsigned int key = irq_lock();

	tck_set(0);
	dly();
	tck_set(1);
	irq_unlock(key);
}

/* TMS-low slot that raises SBWTDIO during the low phase (enter TDI slot with TCLK high) */
static void slot_tmsldh(void)
{
	dio_set(0);
	dly();
	unsigned int key = irq_lock();

	tck_set(0);
	dly();
	dio_set(1);
	tck_set(1);
	irq_unlock(key);
}

/* SBWTCK low phase of a TDO slot: the longest one, so check_timing() measures it */
static inline bool tdo_low_phase(void)
{
	bool v;

	tck_set(0);
	dly();
	v = gpio_pin_get_raw(tdio.port, tdio.pin) > 0;
	dly();
	tck_set(1);
	return v;
}

/* TDO slot: the target drives SBWTDIO while SBWTCK is low */
static bool slot_tdo(void)
{
	bool v;

	gpio_pin_configure_dt(&tdio, GPIO_INPUT);
	dly();
	unsigned int key = irq_lock();

	v = tdo_low_phase();
	irq_unlock(key);
	gpio_pin_configure_dt(&tdio, GPIO_OUTPUT); /* keeps the last written level */
	return v;
}

/* One JTAG clock: TMS slot, TDI slot, TDO slot */
static bool cyc(bool tms, bool tdi)
{
	slot(tms);
	slot(tdi);
	return slot_tdo();
}

static void set_tclk(bool v)
{
	tclk_saved ? slot_tmsldh() : slot(0);
	slot(v);
	slot_tdo();
	tclk_saved = v;
}

static uint16_t shift(int bits, uint16_t data)
{
	uint16_t msb = 1U << (bits - 1);
	uint16_t out = 0;

	for (int i = bits; i > 0; i--) {
		/* last bit requires TMS=1 */
		out = (out << 1) | cyc(i == 1, (data & msb) != 0);
		data <<= 1;
	}
	cyc(1, 1);          /* Update */
	cyc(0, tclk_saved); /* Run-Test/Idle */
	return out;
}

static uint16_t dr_shift16(uint16_t data)
{
	cyc(1, tclk_saved); /* Select DR-Scan */
	cyc(0, 1);          /* Capture-DR */
	cyc(0, 1);          /* Shift-DR */
	return shift(16, data);
}

static uint16_t ir_shift(uint8_t instr)
{
	cyc(1, tclk_saved); /* Select DR-Scan */
	cyc(1, 1);          /* Select IR-Scan */
	cyc(0, 1);          /* Capture-IR */
	cyc(0, 1);          /* Shift-IR */
	return shift(8, instr);
}

/* Fuse check: TMS pulses in Run-Test/Idle, then back to Run-Test/Idle */
static void fuse_check(void)
{
	cyc(1, 1);
	cyc(0, 1);
	cyc(1, 1);
	cyc(0, 1);
	cyc(1, 1);
	cyc(1, 1);
	cyc(0, 1);
}

static void reset_tap(void)
{
	for (int i = 0; i < 6; i++) {
		cyc(1, 1);
	}
	cyc(0, 1); /* Test-Logic-Reset -> Run-Test/Idle */
	fuse_check();
}

static void drive_pins(void)
{
	gpio_pin_configure_dt(&tdio, GPIO_OUTPUT_HIGH);
	gpio_pin_configure_dt(&tck, GPIO_OUTPUT_LOW);
}

static void release_pins(void)
{
	gpio_pin_configure_dt(&tdio, GPIO_INPUT);
	gpio_pin_configure_dt(&tck, GPIO_INPUT);
}

/* SBW entry sequence, RST (SBWTDIO) held high so the target keeps running */
static void entry_sequence(void)
{
	tck_set(0);
	k_msleep(4); /* reset TEST logic */
	dio_set(1);
	tck_set(1);
	k_msleep(20); /* activate TEST logic */
	k_busy_wait(60);

	unsigned int key = irq_lock();

	tck_set(0); /* TEST low for ~1 us selects SBW instead of 4-wire JTAG */
	dly();
	tck_set(1);
	irq_unlock(key);
	k_busy_wait(60);
	k_msleep(5);
}

/* Calibrate dly(), then time the TDO-slot low phase against the 7 us SBW limit.
 * RST (SBWTDIO) stays high, so the running target is not disturbed; start_jtag() resets
 * the TEST logic afterwards. */
static int check_timing(void)
{
	unsigned int key = irq_lock();
	uint32_t t0 = k_cycle_get_32();

	dly_loops = 100000;
	dly();
	uint32_t ns = cycles_to_ns(k_cycle_get_32() - t0);

	dly_loops = ns ? (uint32_t)((uint64_t)CONFIG_SBW_HALF_PERIOD_NS * 100000U / ns) : 0;
	irq_unlock(key);

	drive_pins();
	key = irq_lock();
	t0 = k_cycle_get_32();
	for (int i = 0; i < 1000; i++) {
		(void)tdo_low_phase();
	}
	ns = cycles_to_ns(k_cycle_get_32() - t0) / 1000;
	irq_unlock(key);
	release_pins();

	LOG_INF("SBWTCK low phase %u ns (%u delay loops)", ns, dly_loops);
	if (ns >= SBW_LOW_MAX_NS) {
		LOG_ERR("too slow for SBW (< %u ns needed): lower CONFIG_SBW_HALF_PERIOD_NS",
			SBW_LOW_MAX_NS);
		return -ETIME;
	}
	return 0;
}

#ifdef CONFIG_SBW_FLASH_WRITE
/* TCLK clocks the target's flash timing generator during erase and write: 257-476 kHz */
#define STROBE_TARGET_NS 2667 /* 375 kHz */
#define STROBE_MIN_NS    2101 /* 476 kHz */
#define STROBE_MAX_NS    3891 /* 257 kHz */

static uint32_t strobe_loops;

/* TCLK pulses: SBWTDIO low then high while SBWTCK stays high. Returns the mean period in ns.
 * IRQs stay locked for the whole burst (about 30 ms for a main erase). */
static uint32_t strobe_burst(uint32_t n)
{
	unsigned int key = irq_lock();
	uint32_t t0 = k_cycle_get_32();

	for (uint32_t i = n; i; i--) {
		dio_set(0);
		spin(strobe_loops);
		dio_set(1);
		spin(strobe_loops);
	}
	t0 = k_cycle_get_32() - t0;
	irq_unlock(key);
	return cycles_to_ns(t0) / n;
}

/* Calibrate the strobe delay, GPIO call overhead included, then check the resulting rate.
 * Runs before SBW entry; start_jtag() resets the TEST logic afterwards. */
static int check_strobes(void)
{
	uint32_t base, slope, ns;

	drive_pins();
	tck_set(1);
	strobe_loops = 0;
	(void)strobe_burst(100); /* warm the instruction cache */
	base = strobe_burst(1000);
	strobe_loops = 100;
	slope = strobe_burst(1000) - base; /* ns per 100 loops */
	strobe_loops = base < STROBE_TARGET_NS && slope ?
		       (STROBE_TARGET_NS - base) * 100 / slope : 0;
	ns = strobe_burst(1000);
	release_pins();

	LOG_INF("flash strobes %u ns, %u kHz (%u delay loops)", ns, ns ? 1000000 / ns : 0,
		strobe_loops);
	if (ns < STROBE_MIN_NS || ns > STROBE_MAX_NS) {
		LOG_ERR("flash strobes out of range (257-476 kHz): erase and write refused");
		return -ERANGE;
	}
	return 0;
}

static void tclk_strobes(uint32_t n)
{
	tclk_saved ? slot_tmsldh() : slot(0);
	strobe_burst(n); /* TDI slot, SBWTCK high */
	slot(1);
	slot_tdo();
	tclk_saved = true;
}
#endif /* CONFIG_SBW_FLASH_WRITE */

static uint16_t start_jtag(void)
{
	drive_pins();
	k_msleep(10);
	entry_sequence();
	tclk_saved = true;
	reset_tap();
	cyc(0, 1);
	fuse_check();
	return ir_shift(IR_BYPASS); /* the JTAG ID is shifted out with the instruction */
}

static void stop_jtag(void)
{
	release_pins();
	k_msleep(10);
}

static bool set_instr_fetch(void)
{
	ir_shift(IR_CNTRL_SIG_CAPTURE);
	for (int i = 0; i < 50; i++) {
		if (dr_shift16(0x0000) & 0x0080) {
			return true;
		}
		set_tclk(0);
		set_tclk(1);
	}
	return false;
}

static void halt_cpu(void)
{
	if (!set_instr_fetch()) {
		LOG_WRN("CPU did not reach instruction fetch");
	}
	ir_shift(IR_DATA_16BIT);
	dr_shift16(0x3FFF); /* JMP $ */
	set_tclk(0);
	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2409); /* set JTAG_HALT */
	set_tclk(1);
}

static void release_cpu(void)
{
	set_tclk(0);
	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2401); /* clear JTAG_HALT */
	ir_shift(IR_ADDR_CAPTURE);
	set_tclk(1);
}

/* Word write, CPU must already be halted */
static void write_halted(uint16_t addr, uint16_t data)
{
	set_tclk(0);
	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2408); /* word write */
	ir_shift(IR_ADDR_16BIT);
	dr_shift16(addr);
	ir_shift(IR_DATA_TO_ADDR);
	dr_shift16(data);
	set_tclk(1);
}

static void write_word(uint16_t addr, uint16_t data)
{
	halt_cpu();
	write_halted(addr, data);
	release_cpu();
}

/* Word read, CPU must already be halted */
uint16_t jtag430_read_word(uint16_t addr)
{
	uint16_t v;

	set_tclk(0);
	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2409); /* word read */
	ir_shift(IR_ADDR_16BIT);
	dr_shift16(addr);
	ir_shift(IR_DATA_TO_ADDR);
	set_tclk(1);
	set_tclk(0);
	v = dr_shift16(0x0000);
	set_tclk(1);
	return v;
}

#ifdef CONFIG_SBW_FLASH_WRITE
#define FCTL1 0x0128
#define FCTL2 0x012A
#define FCTL3 0x012C

#define FCTL1_OFF      0xA500
#define FCTL1_WRT      0xA540
#define FCTL2_MCLK     0xA540 /* clock = MCLK (TCLK strobes), divider 1 */
/* FCTL3: bit 6 must stay 0 in both values. Writing it as 1 toggles LOCKA, which unlocks info
 * segment A and its factory clock calibration. */
#define FCTL3_UNLOCK   0xA500
#define FCTL3_LOCK     0xA510

static void flash_unlock(uint16_t fctl1)
{
	write_halted(FCTL1, fctl1);
	write_halted(FCTL2, FCTL2_MCLK);
	write_halted(FCTL3, FCTL3_UNLOCK);
}

static void flash_lock(void)
{
	write_halted(FCTL1, FCTL1_OFF);
	write_halted(FCTL3, FCTL3_LOCK);
}

/* Write one word to flash, then clock the timing generator until the operation ends */
static void flash_op(uint16_t addr, uint16_t data, uint32_t strobes)
{
	write_halted(addr, data);
	set_tclk(0);
	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2409); /* back to read */
	tclk_strobes(strobes);
}

int jtag430_erase(enum jtag430_erase_mode mode, uint16_t addr)
{
	if (addr < JTAG430_MAIN_START ||
	    (mode != JTAG430_ERASE_SEGMENT && mode != JTAG430_ERASE_MAIN)) {
		return -EINVAL;
	}
	flash_unlock(mode);
	flash_op(addr & ~1U, 0x55AA, mode == JTAG430_ERASE_MAIN ? 10600 : 4820);
	flash_lock();
	return 0;
}

int jtag430_write(uint16_t addr, const uint16_t *words, size_t n)
{
	if (addr < JTAG430_MAIN_START || (addr & 1) || n > (0x10000U - addr) / 2) {
		return -EINVAL;
	}
	flash_unlock(FCTL1_WRT);
	for (size_t i = 0; i < n; i++) {
		if (words[i] != 0xFFFF) {
			flash_op(addr + 2 * i, words[i], 35);
		}
	}
	flash_lock();
	return 0;
}
#endif /* CONFIG_SBW_FLASH_WRITE */

static bool fuse_blown(void)
{
	for (int i = 0; i < 3; i++) { /* first trial could be wrong */
		ir_shift(IR_CNTRL_SIG_CAPTURE);
		if (dr_shift16(0xAAAA) == 0x5555) {
			return true;
		}
	}
	return false;
}

static int execute_por(void)
{
	uint16_t id;

	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2C01); /* apply reset */
	dr_shift16(0x2401); /* remove reset */
	set_tclk(0);
	set_tclk(1);
	set_tclk(0);
	set_tclk(1);
	set_tclk(0);
	id = ir_shift(IR_ADDR_CAPTURE);
	set_tclk(1);
	write_word(0x0120, 0x5A80); /* WDTCTL: stop the target watchdog */
	/* Keep the CPU halted for the whole dump: firmware running between reads may enter a
	 * low-power mode with MCLK off, after which the CPU never reaches instruction fetch. */
	halt_cpu();
	return id == JTAG_ID ? 0 : -EIO;
}

int jtag430_get_device(uint16_t *dev_id)
{
	uint16_t id = 0;
	int i;

	if (!gpio_is_ready_dt(&tck) || !gpio_is_ready_dt(&tdio)) {
		return -ENODEV;
	}
	if (check_timing()) {
		return -ETIME;
	}
#ifdef CONFIG_SBW_FLASH_WRITE
	if (check_strobes()) {
		return -ERANGE;
	}
#endif

	for (i = 0; i < MAX_ENTRY_TRY; i++) {
		stop_jtag();
		id = start_jtag();
		if (id == JTAG_ID) {
			break;
		}
		LOG_DBG("entry %d: JTAG ID 0x%02x", i, id);
	}
	if (i == MAX_ENTRY_TRY) {
		LOG_ERR("no JTAG ID 0x89 (last read 0x%02x)", id);
		stop_jtag();
		return -ENODEV;
	}
	if (fuse_blown()) {
		stop_jtag();
		return -EACCES;
	}

	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2401); /* JTAG mode, read */
	if (ir_shift(IR_CNTRL_SIG_CAPTURE) != JTAG_ID) {
		stop_jtag();
		return -EIO;
	}
	for (i = 0; i < 50; i++) { /* wait for CPU sync */
		if (dr_shift16(0x0000) & 0x0200) {
			break;
		}
	}
	if (i == 50) {
		stop_jtag();
		return -ETIMEDOUT;
	}

	halt_cpu();
	*dev_id = __builtin_bswap16(jtag430_read_word(0x0FF0));
	release_cpu();

	if (execute_por()) {
		stop_jtag();
		return -EIO;
	}
	return 0;
}

void jtag430_release(void)
{
	ir_shift(IR_CNTRL_SIG_16BIT);
	dr_shift16(0x2C01); /* reset */
	dr_shift16(0x2401);
	ir_shift(IR_CNTRL_SIG_RELEASE);
	stop_jtag();
}
