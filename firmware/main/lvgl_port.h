#ifndef __LVGL_PORT_H__
#define __LVGL_PORT_H__

#include "lvgl.h"
#include <stdint.h>

/**
 * @brief       LVGL移植层初始化 (显示器 + 触摸输入设备)
 * @note        调用前须先完成 LCD 硬件初始化 (st7789_i80_hw_init)
 */
void lvgl_port_init(void);

/**
 * @brief       LVGL任务函数 (创建UI + 循环调 lv_timer_handler)
 */
void lvgl_task(void *arg);

/**
 * @brief       加LVGL互斥锁 (外部任务如websocket更新UI前必须先拿锁)
 * @param       timeout_ms: 超时毫秒数, 0=一直等到拿到锁
 * @return      true=拿到锁
 */
bool lvgl_port_lock(uint32_t timeout_ms);

/** 解LVGL互斥锁 (与 lvgl_port_lock 配对) */
void lvgl_port_unlock(void);

#endif /* __LVGL_PORT_H__ */
