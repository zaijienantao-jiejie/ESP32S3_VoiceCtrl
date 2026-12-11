#ifndef __LED_H__
#define __LED_H__
#include "driver/gpio.h"
#include "driver/ledc.h"

/*引脚定义*/
#define LED_GPIO_PIN GPIO_NUM_15                   /*LED管脚,蓝色灯*/

/*电亮LED*/
#define LED_ON() gpio_set_level(LED_GPIO_PIN, 1)  /*点亮LED*/
#define LED_OFF() gpio_set_level(LED_GPIO_PIN, 0) /*熄灭LED*/

void led_init(void);
void led_breath_init(void);
void led_set(bool on);      /* 常亮/熄灭 (走LEDC占空比, gpio_set_level无效) */
void led_breath(bool enable);

#endif // __LED_H__
