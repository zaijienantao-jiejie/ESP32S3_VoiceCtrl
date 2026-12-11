#ifndef __KEY_H__
#define __KEY_H__

#include "driver/gpio.h"

#define KEY_BOOT_PIN GPIO_NUM_0

void key_init(void);
bool get_key_state(void);

#endif //_KEY_H

