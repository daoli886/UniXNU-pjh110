// SPDX-License-Identifier: BSD-2-Clause-Patent
// PJH110 (MT6896) physical input interfaces shared by the touch driver,
// the button driver and the HID probe glue.
#pragma once
#include <stdint.h>

struct pjh110_touch_frame {
    unsigned mask;
    uint16_t x[10];
    uint16_t y[10];
};

extern volatile uint32_t pjh110_touch_stats[16];

#ifdef __cplusplus
extern "C" {
#endif
int pjh110_touch_open(void);
int pjh110_touch_poll(struct pjh110_touch_frame *frame);
int pjh110_touch_down(void);
int pjh110_buttons_init(void);
int pjh110_buttons_start(void);
void pjh110_touch_start(void);
void native_hid_input_probe_async(void);
#ifdef __cplusplus
}
#endif
