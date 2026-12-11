#ifndef __FT6336U_H__
#define __FT6336U_H__

#include <stdint.h>
#include "esp_err.h"

#define FT6336U_I2C_ADDRESS 0x38    /* FT6336U 7位从机地址 */

/* 触摸使用独立的 I2C 总线 (BSP_I2C_BUS_TOUCH, SCL=IO12/SDA=IO13),
 * 总线级参数统一在 components/BSP/I2C/i2c.h, 与 XL9555 的扩展总线互不相干 */
typedef struct {
    uint16_t max_x;         /* 触摸X坐标上限 (=屏幕宽度) */
    uint16_t max_y;         /* 触摸Y坐标上限 (=屏幕高度) */
} ft6336u_cfg_t;

/**
 * @brief   初始化FT6336U触摸屏 (挂到共享 I2C 总线)
 * @param   cfg: 配置(坐标上限)
 * @return  ESP_OK:检测到触摸芯片; 其他:失败
 */
esp_err_t ft6336u_init(const ft6336u_cfg_t *cfg);

/**
 * @brief   读取触摸坐标与状态
 * @param   x/y: 坐标输出指针
 * @param   state: 0=未触摸, 1=触摸中
 */
void ft6336u_read(int16_t *x, int16_t *y, int *state);

#endif // __FT6336U_H__
