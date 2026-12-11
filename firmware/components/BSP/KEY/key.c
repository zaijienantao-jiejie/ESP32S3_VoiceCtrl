#include "key.h"

/**
 * @brief BOOT按键初始化
 */
void key_init(void)
{
    /*1. gpio管脚配置 */
    gpio_config_t key_conf = {
        .pin_bit_mask = (1ULL << KEY_BOOT_PIN),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&key_conf);
}

/**
 * @brief 读取按键状态
 * @return true 按下 false 未按下
 */
bool get_key_state(void)
{
    return gpio_get_level(KEY_BOOT_PIN) == 0;
}
