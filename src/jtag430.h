#ifndef JTAG430_H_
#define JTAG430_H_

#include <stdint.h>

/* Take the target under SBW/JTAG control. Returns 0, -EACCES if the JTAG fuse is
 * blown, or another negative errno. Leaves the target CPU halted for reads. */
int jtag430_get_device(uint16_t *dev_id);
uint16_t jtag430_read_word(uint16_t addr);
/* Reset the target, let it run, and tristate the probe pins. */
void jtag430_release(void);

#endif
