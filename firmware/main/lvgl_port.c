#include "lvgl_port.h"
#include "st7789_i80.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ui_main.h"
#include "ft6336u.h"

static const char *TAG = "lvgl_port";

//=============================配置: 屏幕参数=============================
#define SCREEN_WIDTH    (320)       /* 屏幕宽度 */
#define SCREEN_HEIGHT   (240)       /* 屏幕高度 */
#define BUF_LINES       (20)        /* 每次渲染的行数: 越大越流畅, 越小越省内存 */

/* 绘制缓冲区: 双缓冲行缓冲 (LVGL 渲染一块 -> DMA 刷一块, 流水线交替) */
static uint8_t *draw_buf1 = NULL;
static uint8_t *draw_buf2 = NULL;

static lv_display_t *s_disp = NULL;              /* LVGL 显示器句柄 */
static SemaphoreHandle_t s_lvgl_mutex = NULL;    /* LVGL互斥锁: websocket等外部任务更新UI前必须先拿锁 */

/**
 * @brief       给 LVGL 提供心跳: 返回系统启动以来的毫秒数
 * @note        极其重要! 没接 tick 源的话 lv_timer_handler 里所有定时器永不超时, 屏幕不会有任何变化
 */
static uint32_t lvgl_get_ticks_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000ULL);   /* us -> ms */
}

/**
 * @brief       LVGL显示驱动刷新回调函数 (v9 签名)
 * @note        st7789_i80_flush 的参数顺序是 (x1, x2, y1, y2), 注意别写反!
 * @note        双缓冲 + I80 队列深度=1 天然构成流水线: 本次传输排队期间,
 *              LVGL 可以在另一块缓冲区上渲染下一块区域, 互不冲突
 */
static void disp_flush(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map)
{
    static int s_flush_cnt = 0;     /* 调试计数: 只打印前几次, 之后静默 */

    esp_err_t err = st7789_i80_flush(area->x1, area->x2, area->y1, area->y2, px_map);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "draw_bitmap failed: %s", esp_err_to_name(err));
    }
    if (s_flush_cnt < 3) {
        ESP_LOGI(TAG, "flush #%d area=(%d,%d)-(%d,%d)",
                 (int)s_flush_cnt, (int)area->x1, (int)area->y1, (int)area->x2, (int)area->y2);
    } else if (s_flush_cnt == 3) {
        ESP_LOGI(TAG, "flush pipeline OK (log muted)");
    }
    s_flush_cnt++;

    //✅ 极其重要！通知LVGL：传输完成，缓冲区可以复用，不加会卡死
    lv_display_flush_ready(disp);
}

/**
 * @brief       触摸读取回调: LVGL 以 read_period(默认30ms) 周期调用
 * @note        屏幕配的是 SPIN_270 (swap_xy + mirror), 触摸原始坐标是竖屏系,
 *              要变换成横屏系才能和 UI 对上: x' = y_raw, y' = (H-1) - x_raw
 *              烧录后如果"点的位置"和"UI响应的位置"对不上, 按下面顺序换映射:
 *                1) x'=y_raw,      y'=(H-1)-x_raw   (当前)
 *                2) x'=(W-1)-y_raw, y'=x_raw
 *                3) x'=(W-1)-y_raw, y'=(H-1)-x_raw
 *                4) x'=y_raw,      y'=x_raw
 */
static void touch_read_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    int16_t tx, ty;
    int pressed = 0;

    ft6336u_read(&tx, &ty, &pressed);           /* 读原始坐标 (竖屏系) */

    data->point.x = ty;                         /* 竖屏系 -> 横屏系 */
    data->point.y = SCREEN_HEIGHT - 1 - tx;
    data->state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;

    (void)indev;    /* 单点触摸无需返回 true (连续多缓存数据才需要) */
}

bool lvgl_port_lock(uint32_t timeout_ms)
{
    if (s_lvgl_mutex == NULL) {
        return false;
    }
    TickType_t ticks = (timeout_ms == 0) ? portMAX_DELAY : pdMS_TO_TICKS(timeout_ms);
    return xSemaphoreTake(s_lvgl_mutex, ticks) == pdTRUE;
}

void lvgl_port_unlock(void)
{
    if (s_lvgl_mutex) {
        xSemaphoreGive(s_lvgl_mutex);
    }
}

/**
 * @brief       LVGL移植层初始化 (内核 + 显示器 + 触摸输入设备)
 * @note        调用前须先完成 LCD 硬件初始化(st7789_i80_hw_init)和复位时序
 */
void lvgl_port_init(void)
{
    //0. 创建LVGL互斥锁 (websocket任务更新字幕时要用)
    s_lvgl_mutex = xSemaphoreCreateMutex();

    //1. 分配 DMA 绘制缓冲区 (RGB565 每像素 2 字节)
    draw_buf1 = heap_caps_malloc(SCREEN_WIDTH * BUF_LINES * sizeof(uint16_t), MALLOC_CAP_DMA);
    draw_buf2 = heap_caps_malloc(SCREEN_WIDTH * BUF_LINES * sizeof(uint16_t), MALLOC_CAP_DMA);
    if (!draw_buf1 || !draw_buf2) {
        ESP_LOGE(TAG, "draw buffer alloc failed!");
        return;
    }

    //2. 初始化LVGL内核 + 接心跳源
    lv_init();
    lv_tick_set_cb(lvgl_get_ticks_ms);

    //3. 创建显示器 (v9 里创建即注册) 并设置刷新回调 + 绘制缓冲区
    s_disp = lv_display_create(SCREEN_WIDTH, SCREEN_HEIGHT);
    lv_display_set_flush_cb(s_disp, disp_flush);
    lv_display_set_buffers(s_disp, draw_buf1, draw_buf2,
                           SCREEN_WIDTH * BUF_LINES * sizeof(uint16_t),
                           LV_DISPLAY_RENDER_MODE_PARTIAL);

    //4. 触摸接入: FT6336U -> LVGL 输入设备
    const ft6336u_cfg_t tp_cfg = {
        .max_x = 240,   /* 注意: 触摸芯片原生坐标是竖屏系(240宽x320高), 上限按原生坐标填 */
        .max_y = 320,
    };
    if (ft6336u_init(&tp_cfg) == ESP_OK) {
        lv_indev_t *touch_indev = lv_indev_create();            /* 创建输入设备 */
        lv_indev_set_type(touch_indev, LV_INDEV_TYPE_POINTER);  /* 触摸 = 指针类设备 */
        lv_indev_set_read_cb(touch_indev, touch_read_cb);       /* LVGL 周期调用它读坐标 */
        lv_indev_set_display(touch_indev, s_disp);              /* 关联显示器 */
    } else {
        ESP_LOGE(TAG, "ft6336u init failed, touch disabled (screen still OK)");
    }

    ESP_LOGI(TAG, "lvgl port ready, disp=%p buf1=%p buf2=%p", s_disp, draw_buf1, draw_buf2);
}

/**
 * @brief       LVGL任务函数
 */
void lvgl_task(void *arg)
{
    lvgl_port_init();                                       /* 移植层初始化 */
    ui_create_main();                                       /* 创建AI助手界面 */

    /* 首帧全屏重绘: 擦掉屏幕 GRAM 里残留的旧固件画面 */
    lv_obj_invalidate(lv_screen_active());

    while (1)
    {
        /* 持锁调 lv_timer_handler: 与外部任务(如websocket更新字幕)互斥 */
        if (lvgl_port_lock(0)) {
            lv_timer_handler();                             /* LVGL心跳，处理动画、脏区刷新 */
            lvgl_port_unlock();
        }
        vTaskDelay(pdMS_TO_TICKS(10));                      /* 延时10ms */
    }
}
