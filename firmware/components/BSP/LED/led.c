#include "led.h"
#include "driver/gpio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/* 呼吸灯参数: 每步 duty 增量 + 节拍, 决定呼吸快慢 */
#define BREATH_DUTY_MAX     4095        /* 12位分辨率满占空比 */
#define BREATH_DUTY_STEP    64          /* 每20ms走一步, 约1.3s一个单程 */
#define BREATH_PERIOD_MS    20

static TaskHandle_t s_breath_task = NULL;   /* 呼吸任务句柄(NULL=没在呼吸) */
static volatile bool s_breath_run = false;  /* 呼吸任务运行标志 */

void led_init(void)
{
    gpio_config_t gpio_init_struct = {
        .pin_bit_mask = (1ULL << LED_GPIO_PIN),             // 设置GPIO输出引脚
        .mode = GPIO_MODE_OUTPUT,                           // 设置为输出模式
        .pull_up_en = GPIO_PULLUP_ENABLE,                   // 使能上拉
        .pull_down_en = GPIO_PULLDOWN_DISABLE,              // 禁止下拉
        .intr_type = GPIO_INTR_DISABLE                      // 失能中断
    };
    gpio_config(&gpio_init_struct);                         // 配置GPIO
}

//LED呼吸灯初始化
void led_breath_init(void)
{
    //1、初始化一个定时器
    ledc_timer_config_t ledc_timer = {
        .speed_mode       = LEDC_LOW_SPEED_MODE,            //低速模式
        .timer_num        = LEDC_TIMER_0,                   //定时器ID
        .duty_resolution  = LEDC_TIMER_12_BIT,              //占空比分辨率，这里是12位，最大值为2^12-1
        .freq_hz          = 5000,                           //PWM频率,这里是5KHZ
        .clk_cfg          = LEDC_AUTO_CLK                   //时钟源，AUTO即可
    };
    ESP_ERROR_CHECK(ledc_timer_config(&ledc_timer));
    //2、ledc通道初始化
    ledc_channel_config_t ledc_channel = {
        .speed_mode     = LEDC_LOW_SPEED_MODE,              //低速模式
        .channel        = LEDC_CHANNEL_0,                   //PWM 通道0-7
        .timer_sel      = LEDC_TIMER_0,                     //关联定时器，也就是上面初始化好的那个定时器
        .gpio_num       = GPIO_NUM_15,                      //设置输出PWM方波的GPIO管脚
        .duty           = 0,                                //设置默认占空比为0
        .hpoint         = 0,
    };
    ESP_ERROR_CHECK(ledc_channel_config(&ledc_channel));
}

/**
 * @brief       呼吸任务: 循环渐亮->渐暗 (软件按步进改占空比实现真呼吸)
 * @note        s_breath_run 置 false 后自动熄灭并自删
 */
static void led_breath_task(void *arg)
{
    bool up = true;                         /* 当前渐亮/渐暗方向 */
    int duty = 0;
    while (s_breath_run) {
        duty += up ? BREATH_DUTY_STEP : -BREATH_DUTY_STEP;
        if (duty >= BREATH_DUTY_MAX) { duty = BREATH_DUTY_MAX; up = false; }   /* 到顶, 转渐暗 */
        if (duty <= 0)               { duty = 0;               up = true;  }   /* 到底, 转渐亮 */
        ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, duty);
        ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
        vTaskDelay(pdMS_TO_TICKS(BREATH_PERIOD_MS));
    }
    /* 退出前熄灭 */
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    s_breath_task = NULL;
    vTaskDelete(NULL);
}

/**
 * @brief 控制LED常亮/熄灭
 * @param on true=常亮(满占空比) false=熄灭(0占空比)
 * @note  引脚已被 ledc_channel_config 接管, gpio_set_level 对它无效,
 *        常亮/熄灭必须走 LEDC 占空比驱动; 若呼吸在跑会先停掉
 */
void led_set(bool on)
{
    led_breath(false);                  /* 呼吸任务若在跑, 先停, 避免它继续改duty */
    ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, on ? BREATH_DUTY_MAX : 0);
    ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
}

/**
 * @brief 控制LED呼吸模式开关
 * @param enable true=启动呼吸(循环渐亮渐暗) false=停止呼吸, LED熄灭
 */
void led_breath(bool enable)
{
    if (enable) {
        if (s_breath_task == NULL) {    /* 防止重复启动 */
            s_breath_run = true;
            xTaskCreate(led_breath_task, "led_breath", 2048, NULL, 3, &s_breath_task);
        }
    } else {
        if (s_breath_task != NULL) {
            s_breath_run = false;       /* 任务自己熄灭并自删, 这里只发停止信号 */
        }
    }
}
