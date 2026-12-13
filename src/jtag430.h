#ifndef JTAG430_H_
#define JTAG430_H_

#include <stddef.h>
#include <stdint.h>

/* Take the target under SBW/JTAG control. Returns 0, -EACCES if the JTAG fuse is
 * blown, or another negative errno. Leaves the target CPU halted for reads. */
int jtag430_get_device(uint16_t *dev_id);
uint16_t jtag430_read_word(uint16_t addr);

#define JTAG430_MAIN_START 0xE000 /* main flash, up to 0xFFFF */

/* FCTL1 values. Mass erase is left out on purpose: it also targets info flash. */
enum jtag430_erase_mode {
	JTAG430_ERASE_SEGMENT = 0xA502, /* 512 bytes, any address in the segment */
	JTAG430_ERASE_MAIN = 0xA504,    /* all main flash, use address 0xFFFE */
};

/* Only with CONFIG_SBW_FLASH_WRITE, after jtag430_get_device() returned 0. Addresses outside
 * main flash give -EINVAL. 0 means the sequence was sent: read back to check the result. */
int jtag430_erase(enum jtag430_erase_mode mode, uint16_t addr);
int jtag430_write(uint16_t addr, const uint16_t *words, size_t n);

/* Reset the target, let it run, and tristate the probe pins. */
void jtag430_release(void);

#endif
