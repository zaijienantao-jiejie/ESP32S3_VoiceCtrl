#ifndef __UI_FACES_H__
#define __UI_FACES_H__

#include "lvgl.h"

/* 豆包卡通形象的 6 帧表情 (见 ui_faces.c, 140x140 RGB565 白底) */
typedef enum {
    UI_FACE_IDLE = 0,       /* 待机: 微笑 */
    UI_FACE_TALK,           /* 说话: 张嘴 */
    UI_FACE_HAPPY,          /* 开心: 月牙眼大笑 */
    UI_FACE_SAD,            /* 难过: 含泪下撇 */
    UI_FACE_ANGRY,          /* 生气: 皱眉鼓腮 */
    UI_FACE_SURPRISED,      /* 惊讶: 瞪眼小圆嘴 */
    UI_FACE_NONE,           /* 无效值(仅用于"没匹配到情绪"的判断) */
} ui_face_t;

/* 每帧的图像描述符 */
extern const lv_image_dsc_t ui_face_idle;
extern const lv_image_dsc_t ui_face_talk;
extern const lv_image_dsc_t ui_face_happy;
extern const lv_image_dsc_t ui_face_sad;
extern const lv_image_dsc_t ui_face_angry;
extern const lv_image_dsc_t ui_face_surprised;

/**
 * @brief   按表情枚举取图像描述符 (非法值回退待机)
 * @param   face: 表情枚举
 * @return  可直接传给 lv_image_set_src 的描述符指针
 */
const lv_image_dsc_t *ui_face_get(ui_face_t face);

#endif // __UI_FACES_H__
