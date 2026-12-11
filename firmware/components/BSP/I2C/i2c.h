#ifndef BSP_I2C_H
#define BSP_I2C_H

#include "driver/i2c_master.h"
#include "esp_err.h"

/* ==================== 板载 I2C 总线配置 (板级引脚集中在此) ====================
 * ESP32-S3 有两个 I2C 控制器, 本板两条物理总线各占一个:
 *   扩展总线: I2C_NUM_1, SCL=IO11, SDA=IO10  -> XL9555 等板载外设
 *   触摸总线: I2C_NUM_0, SCL=IO12, SDA=IO13  -> LCD 触摸 FT6336U
 * 注意: 不同引脚的两条线不能共用控制器实例; 同一条线上的设备才共享一个控制器 */
typedef enum {
    BSP_I2C_BUS_EXPAND = 0,     /* IO 扩展总线 (XL9555) */
    BSP_I2C_BUS_TOUCH,          /* 触摸总线 (FT6336U) */
    BSP_I2C_BUS_MAX,
} bsp_i2c_bus_t;

/* 扩展总线 (XL9555) */
#define BSP_I2C_EXPAND_PORT     I2C_NUM_1
#define BSP_I2C_EXPAND_SCL_IO   11
#define BSP_I2C_EXPAND_SDA_IO   10

/* 触摸总线 (FT6336U) */
#define BSP_I2C_TOUCH_PORT      I2C_NUM_0
#define BSP_I2C_TOUCH_SCL_IO    12
#define BSP_I2C_TOUCH_SDA_IO    13

#define BSP_I2C_FREQ_HZ         400000      /*!< 两条总线速率 400kHz */

/** 初始化指定的板载 I2C 总线 (幂等: 重复调用直接返回成功)
 * @param bus 总线选择 (BSP_I2C_BUS_EXPAND / BSP_I2C_BUS_TOUCH)
 * @return ESP_OK 成功，其他值失败
*/
esp_err_t bsp_i2c_init(bsp_i2c_bus_t bus);

/** 获取指定总线的句柄 (须先 bsp_i2c_init 该总线成功)
 * @return 总线句柄, 未初始化或参数非法时为 NULL
*/
i2c_master_bus_handle_t bsp_i2c_get_handle(bsp_i2c_bus_t bus);

#endif // BSP_I2C_H
