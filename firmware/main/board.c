#include "board.h"
#include "xl9555.h"
#include "st7789_i80.h"
#include "key.h"
#include "nocodec_audio.h"
#include "esp_err.h"
#include "esp_check.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led.h"

/* ==================== LCD 引脚 (原理图 JP7, 板级私有) ==================== */
/* 8 位 I80 总线, 接 LCD 的 D8~D15 高 8 位 */
#define LCD_CS       GPIO_NUM_2     /* JP7.1  CS  */
#define LCD_DC       GPIO_NUM_1     /* JP7.2  RS  */
#define LCD_WR       GPIO_NUM_41    /* JP7.3  WR  */
#define LCD_DATA0    GPIO_NUM_40    /* JP7.14 D8  */
#define LCD_DATA1    GPIO_NUM_38    /* JP7.15 D9  */
#define LCD_DATA2    GPIO_NUM_39    /* JP7.16 D10 */
#define LCD_DATA3    GPIO_NUM_48    /* JP7.17 D11 */
#define LCD_DATA4    GPIO_NUM_45    /* JP7.18 D12 */
#define LCD_DATA5    GPIO_NUM_21    /* JP7.19 D13 */
#define LCD_DATA6    GPIO_NUM_47    /* JP7.20 D14 */
#define LCD_DATA7    GPIO_NUM_14    /* JP7.21 D15 */
#define LCD_WIDTH    320
#define LCD_HEIGHT   240

void board_init(void)
{
    /*1. XL9555 IO扩展芯片初始化 + IO方向 (RST/BL/TP_RST/SPK_EN 配输出, 按键配输入) */
    ESP_ERROR_CHECK(xl9555_init());
    xl9555_io_config((~(SPK_EN_IO | LCD_RST_IO | LCD_BL_IO | TP_RST_IO)) & 0xFFFF);

    /*2. 硬件复位 LCD + 触摸 (挂在 XL9555 上) */
    xl9555_pin_write(LCD_RST_IO | TP_RST_IO, 0);
    vTaskDelay(pdMS_TO_TICKS(200));
    xl9555_pin_write(LCD_RST_IO | TP_RST_IO, 1);
    vTaskDelay(pdMS_TO_TICKS(200));

    /*3. I80 8bit 面板初始化 (横屏 SPIN_270: 240x320 物理屏 -> 320x240 显示) */
    st7789_i80_cfg_t cfg = {
        .cs = LCD_CS, 
        .rs = LCD_DC, 
        .wr = LCD_WR,
        .rst = GPIO_NUM_NC, 
        .bl = GPIO_NUM_NC,   /* RST/BL 走 XL9555, 驱动不用 */
        .data = {
            LCD_DATA0,
            LCD_DATA1, 
            LCD_DATA2, 
            LCD_DATA3,
            LCD_DATA4, 
            LCD_DATA5, 
            LCD_DATA6, 
            LCD_DATA7
        },
        .bus_width = 8, 
        .width = LCD_WIDTH, 
        .height = LCD_HEIGHT,
        .spin = ST7789_SPIN_270, 
        .done_cb = NULL, 
        .cb_param = NULL,
    };
    ESP_ERROR_CHECK(st7789_i80_hw_init(&cfg));
    st7789_i80_lcd_backlight(true);              /* 背光 (内部走 XL9555) */
    
    /*4. 板载按键 */
    key_init();

    /*5. led初始化 */
    led_init();

    /*6. 呼吸灯初始化 */
    led_breath_init();
}

void board_audio_init(uint32_t sample_rate)
{
    xl9555_pin_write(SPK_EN_IO, 1);                                         /* 打开扬声器电源 (挂在 XL9555 上) */
    init_speaker(I2S_BCLK, I2S_WS, I2S_SDOUT, sample_rate);                 /* 初始化扬声器 */
    init_pdm_microphone(MIC_PDM_DAT_GPIO, MIC_PDM_CLK_GPIO, sample_rate);   /* 初始化麦克风 */
}
