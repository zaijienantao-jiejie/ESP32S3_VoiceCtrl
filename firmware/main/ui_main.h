#ifndef __UI_MAIN_H__
#define __UI_MAIN_H__

#include "ui_faces.h"

/**
 * @brief   创建AI助手主界面 (标题 + 豆包卡通形象 + 回复字幕)
 * @note    必须在 lvgl_port_init() 之后、LVGL任务上下文或持锁状态下调用
 */
void ui_create_main(void);

/**
 * @brief   切换屏幕上的卡通形象表情
 * @param   face: 表情枚举(见 ui_faces.h), UI_FACE_NONE 表示忽略
 * @note    线程安全(内部自带LVGL互斥锁), 可在任意任务上下文调用; UI未创建时静默忽略
 */
void ui_set_expression(ui_face_t face);

/**
 * @brief   设置AI回复字幕 (线程安全, 内部自带互斥锁)
 * @param   text: UTF-8文本(需先过滤字体里没有的字形)
 * @note    可在任意任务上下文调用 (如websocket回调), UI未创建时静默忽略
 */
void ui_set_reply_text(const char *text);

/**
 * @brief   过滤并设置AI回复字幕 (一步到位, 供websocket回调直接使用)
 * @param   raw_text: 服务端原始UTF-8文本
 * @note    内部先过滤字体里没有字形的字符(emoji)和Markdown符号(*#`)再上屏,
 *          线程安全, 可在任意任务上下文调用
 */
void ui_set_reply_text_filtered(const char *raw_text);

#endif // __UI_MAIN_H__
