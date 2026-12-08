/* Dump MSP430G2xx info + main flash over SBW as Intel HEX on the console UART.
 * Capture: grep '^:' capture.txt > dump.hex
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
