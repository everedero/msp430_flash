/* Dump MSP430G2xx info + main flash over SBW as Intel HEX on the console UART.
 * Capture: grep '^:' capture.txt > dump.hex
 * With CONFIG_SBW_FLASH_IMAGE or CONFIG_SBW_SEGMENT_TEST, writes main flash instead.
 */
#include <errno.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/uart.h>
#include <zephyr/sys/printk.h>
#include <zephyr/logging/log.h>
#include "jtag430.h"

LOG_MODULE_REGISTER(sbw_dump, LOG_LEVEL_INF);

static const struct device *const uart = DEVICE_DT_GET(DT_CHOSEN(zephyr_console));

static const struct {
	uint16_t start;
	uint32_t len;
} regions[] = {
	{0x1000, 0x0100}, /* info flash, incl. DCO calibration in segment A */
	{0xE000, 0x2000}, /* main flash, 8 KB parts; adjust for larger MSP430G2xx */
};

static void put(const char *s)
{
	while (*s) {
		uart_poll_out(uart, *s++);
	}
}

static void ihex_record(uint16_t addr, const uint8_t *d, uint8_t n)
{
	char line[1 + 8 + 2 * 16 + 4 + 1];
	uint8_t sum = n + (addr >> 8) + (addr & 0xFF);
	int len = snprintk(line, sizeof(line), ":%02X%04X00", n, addr);

	for (int i = 0; i < n; i++) {
		len += snprintk(line + len, sizeof(line) - len, "%02X", d[i]);
		sum += d[i];
	}
	snprintk(line + len, sizeof(line) - len, "%02X\r\n", (uint8_t)-sum);
	put(line);
}

#ifdef CONFIG_SBW_FLASH_WRITE
#define DEV_ID_8K  0x2452 /* 8 KB MSP430G2xx */
#define INFO_START 0x1000
#define INFO_WORDS 128
#define TLV_ADDR   0x10C0 /* info segment A checksum, differs between chips */

BUILD_ASSERT(CONFIG_SBW_EXPECT_TLV != 0,
	     "set CONFIG_SBW_EXPECT_TLV to the target's word at 0x10C0 (see README)");

/* Compare target words with exp, or with blank flash if exp is NULL */
static int verify(uint16_t addr, const uint16_t *exp, size_t n)
{
	for (size_t i = 0; i < n; i++) {
		uint16_t want = exp ? exp[i] : 0xFFFF;
		uint16_t got = jtag430_read_word(addr + 2 * i);

		if (got != want) {
			LOG_ERR("0x%04x: expected 0x%04x, read 0x%04x",
				(unsigned int)(addr + 2 * i), want, got);
			return -EIO;
		}
	}
	return 0;
}

#ifdef CONFIG_SBW_SEGMENT_TEST
#define TEST_SEGMENT 0xFC00
#define TEST_WORDS   256

static int flash_job(void)
{
	static uint16_t pattern[TEST_WORDS];
	int ret;

	for (size_t i = 0; i < TEST_WORDS; i++) {
		pattern[i] = (TEST_SEGMENT + 2 * i) ^ 0x5AA5;
	}
	if (verify(TEST_SEGMENT, NULL, TEST_WORDS)) {
		LOG_ERR("test segment is not blank, nothing written");
		return -EBUSY;
	}

	LOG_INF("segment test: write");
	ret = jtag430_write(TEST_SEGMENT, pattern, TEST_WORDS);
	ret = ret ? ret : verify(TEST_SEGMENT, pattern, TEST_WORDS);
	if (ret) {
		return ret;
	}
	LOG_INF("segment test: erase");
	ret = jtag430_erase(JTAG430_ERASE_SEGMENT, TEST_SEGMENT);
	return ret ? ret : verify(TEST_SEGMENT, NULL, TEST_WORDS);
}
#else
/* Little-endian words, like the target and every supported probe board */
static const union {
	uint8_t bytes[0x2000];
	uint16_t words[0x1000];
} image = {.bytes = {
#include "flash_image.inc"
}};

static bool flash_is_image(void)
{
	for (size_t i = 0; i < ARRAY_SIZE(image.words); i++) {
		if (jtag430_read_word(JTAG430_MAIN_START + 2 * i) != image.words[i]) {
			return false;
		}
	}
	return true;
}

static int flash_job(void)
{
	uint16_t rv = image.words[ARRAY_SIZE(image.words) - 1];
	int ret;

	if ((rv & 1) || rv < JTAG430_MAIN_START || rv > 0xFFDF) {
		LOG_ERR("image reset vector 0x%04x is invalid, nothing written", rv);
		return -EINVAL;
	}
	if (flash_is_image()) { /* a probe reset must not wear the flash */
		LOG_INF("identical, nothing written");
		return 0;
	}

	LOG_INF("erasing main flash");
	ret = jtag430_erase(JTAG430_ERASE_MAIN, 0xFFFE);
	ret = ret ? ret : verify(JTAG430_MAIN_START, NULL, ARRAY_SIZE(image.words));
	if (ret) {
		return ret;
	}
	LOG_INF("writing");
	ret = jtag430_write(JTAG430_MAIN_START, image.words, ARRAY_SIZE(image.words));
	return ret ? ret : verify(JTAG430_MAIN_START, image.words, ARRAY_SIZE(image.words));
}
#endif /* CONFIG_SBW_SEGMENT_TEST */

static int flash_run(uint16_t dev_id)
{
	static uint16_t info[INFO_WORDS];
	uint16_t tlv = jtag430_read_word(TLV_ADDR);
	int ret;

	if (dev_id != DEV_ID_8K || tlv != CONFIG_SBW_EXPECT_TLV) {
		LOG_ERR("wrong target: ID 0x%04x (want 0x%04x), TLV 0x%04x (want 0x%04x), "
			"nothing written", dev_id, DEV_ID_8K, tlv, CONFIG_SBW_EXPECT_TLV);
		return -EPERM;
	}
	for (size_t i = 0; i < INFO_WORDS; i++) {
		info[i] = jtag430_read_word(INFO_START + 2 * i);
	}
	ret = flash_job();
	if (verify(INFO_START, info, INFO_WORDS)) {
		LOG_ERR("info flash changed");
		return -EIO;
	}
	return ret;
}
#endif /* CONFIG_SBW_FLASH_WRITE */

int main(void)
{
	uint16_t dev_id;
	int ret;

	if (!device_is_ready(uart)) {
		return -ENODEV;
	}
	k_msleep(12000); /* let the host (and ModemManager probing) settle after USB enumeration */

	ret = jtag430_get_device(&dev_id);
	if (ret == -EACCES) {
		LOG_ERR("JTAG fuse blown: flash cannot be read over SBW");
		return ret;
	}
	if (ret) {
		LOG_ERR("target not reached (%d): check wiring, 3.3 V, RST capacitor", ret);
		return ret;
	}
	LOG_INF("device ID 0x%04x", dev_id);

#ifdef CONFIG_SBW_FLASH_WRITE
	ret = flash_run(dev_id);
	jtag430_release();
	if (ret) {
		LOG_ERR("FAIL (%d), target released", ret);
	} else {
		LOG_INF("PASS, target released");
	}
	return ret;
#endif

	uint16_t rv = jtag430_read_word(0xFFFE);

	LOG_INF("reset vector 0x%04x%s", rv, rv >= 0xE000 ? "" : " (outside main flash!)");

	for (size_t r = 0; r < ARRAY_SIZE(regions); r++) {
		for (uint32_t off = 0; off < regions[r].len; off += 16) {
			uint16_t addr = regions[r].start + off;
			uint8_t buf[16];

			for (int i = 0; i < 16; i += 2) {
				uint16_t w = jtag430_read_word(addr + i);

				buf[i] = w & 0xFF;
				buf[i + 1] = w >> 8;
			}
			ihex_record(addr, buf, sizeof(buf));
		}
	}
	put(":00000001FF\r\n");

	jtag430_release();
	LOG_INF("dump done, target released");
	return 0;
}
