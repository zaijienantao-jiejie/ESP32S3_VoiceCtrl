#ifndef __BOARD_H__
#define __BOARD_H__

#include <stdint.h>

/**
 * @brief   板级公共外设初始化
 * @note    按序完成: XL9555初始化 -> IO方向配置 -> LCD/TP复位时序
 *          -> I80面板初始化 -> 背光 -> 板载按键
 *          LVGL任务须在本函数之后创建 (依赖显示硬件就绪)
 */
void board_init(void);

/**
 * @brief   板级音频外设初始化 (喇叭 + PDM麦克风)
 * @param   sample_rate: 采样率(应用策略决定, 如16000)
 */
void board_audio_init(uint32_t sample_rate);

#endif // __BOARD_H__
