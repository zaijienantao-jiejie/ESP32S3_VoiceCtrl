#ifndef __XL9555_H__
#define __XL9555_H__

/**
 *【0x00和0x01寄存器】是输入数据寄存器，一供16位对应16个IO口，如果我们把哪个IO口设置成输入，就可以通过这两个寄存器读取它的值
 *【0x02和0x03寄存器】是输出数据寄存器，也是16位对应16个GPIO口，把对应位设置成1，对应的GPIO口可以输出高电平。
 *【0x04和0x05寄存器】是极性翻转，对输入的端口有用，对应位设置位1，如果读取到的是高电平，则输入数据寄存器里面的值就是0，就是电平值进行了翻转。
 *【0x06和0x07】是配置寄存器，一共16位，哪一位上是1，表示对应的IO口为输入，否则为输出
 */
#include "driver/gpio.h"
#include "esp_err.h"

/* I2C 总线级配置 (控制器/SCL/SDA/速率) 统一在 components/BSP/I2C/i2c.h, 供多外设共享 */
#define XL9555_ADDR 0x20

/* 引脚与相关参数定义 */
#define XL9555_INT_IO               GPIO_NUM_17  /* XL9555_INT引脚 */

/*XL9555寄存器宏定义*/
#define XL9555_INPUT_PORT0_REG      0x00         /*!< 输入寄存器0地址 */
#define XL9555_INPUT_PORT1_REG      0x01         /*!< 输入寄存器1地址 */
#define XL9555_OUTPUT_PORT0_REG     0x02         /*!< 输出寄存器0地址 */
#define XL9555_OUTPUT_PORT1_REG     0x03         /*!< 输出寄存器1地址*/
#define XL9555_INVERSION_PORT0_REG  0x04         /* 极性反转寄存器0地址 */
#define XL9555_INVERSION_PORT1_REG  0x05         /* 极性反转寄存器1地址 */
#define XL9555_CONFIG_PORT0_REG     0x06         /* 方向配置寄存器0地址 */
#define XL9555_CONFIG_PORT1_REG     0x07         /* 方向配置寄存器1地址 */

/* XL9555各个IO的功能 */
/* XL9555 IO位定义，严格按照原理图 */
#define SPK_EN_IO        0x0001  // I00_0 输出，喇叭使能
#define KEY0_IO          0x0002  // I00_1 输入，按键0
#define KEY1_IO          0x0004  // I00_2 输入，按键1
#define KEY2_IO          0x0008  // I00_3 输入，按键2
#define KEY3_IO          0x0010  // I00_4 输入，按键3
#define LCD_RST_IO       0x0800  // I01_3 输出，LCD复位
#define LCD_BL_IO        0x0400  // I01_2 输出，LCD背光
#define TP_INT_IO        0x0200  // I01_1 输入，触摸中断
#define TP_RST_IO        0x0100  // I01_0 输出，触摸复位

/* 保留空余位，方便后续扩展 */
#define XL9555_PORT1_BIT1 0x0200
#define XL9555_PORT1_BIT2 0x0400
#define XL9555_PORT1_BIT3 0x0800
#define XL9555_PORT1_BIT4 0x1000
#define XL9555_PORT1_BIT5 0x2000
#define XL9555_PORT1_BIT6 0x4000
#define XL9555_PORT1_BIT7 0x8000

#define KEY0                        xl9555_pin_read(KEY0_IO)        /* 读取KEY0引脚 */
#define KEY1                        xl9555_pin_read(KEY1_IO)        /* 读取KEY1引脚 */
#define KEY2                        xl9555_pin_read(KEY2_IO)        /* 读取KEY2引脚 */
#define KEY3                        xl9555_pin_read(KEY3_IO)        /* 读取KEY3引脚 */

#define KEY0_PRES                   1                               /* KEY0按下 */
#define KEY1_PRES                   2                               /* KEY1按下 */
#define KEY2_PRES                   3                               /* KEY2按下 */
#define KEY3_PRES                   4                               /* KEY3按下 */

esp_err_t xl9555_init(void);
esp_err_t xl9555_read_byte(uint8_t *data, size_t len);
esp_err_t xl9555_write_reg(uint8_t reg, const uint8_t *data, size_t len);
int xl9555_pin_read(uint16_t pin);
uint16_t xl9555_pin_write(uint16_t pin, int val);
void xl9555_io_config(uint16_t config_value);
void xl9555_int_init(void);
uint8_t xl9555_key_scan(uint8_t mode);

#endif // __XL9555_H__

