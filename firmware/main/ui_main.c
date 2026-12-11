#include "lvgl.h"
#include "ui_main.h"
#include "lvgl_port.h"
#include <string.h>
#include <stdint.h>

/* 自定义 GB2312 全字字体(7539字, bpp1, 由 lv_font_conv 生成), 定义在 my_font_16.c */
LV_FONT_DECLARE(my_font_16);

/* ===== UI 内部对象句柄 (仅本文件使用) ===== */
static lv_obj_t *s_face_img = NULL;      /* 豆包卡通形象(表情图) */
static lv_obj_t *s_reply_label = NULL;   /* AI回复字幕 */
static ui_face_t s_face_cur = UI_FACE_NONE;  /* 当前显示的表情帧 */

/**
 * @brief 创建豆包卡通形象 (默认待机微笑帧)
 * @param parent 父对象
 * @note  表情帧由 ui_set_expression() 切换, 不再有眨眼/嘴巴动画
 */
static void create_face(lv_obj_t *parent)
{
    s_face_img = lv_image_create(parent);
    lv_image_set_src(s_face_img, ui_face_get(UI_FACE_IDLE));
    lv_obj_align(s_face_img, LV_ALIGN_CENTER, 0, -12);
    lv_obj_set_clickable(s_face_img, false);
    s_face_cur = UI_FACE_IDLE;
}

void ui_create_main(void)
{
    /* 屏幕底色: 纯白 —— 表情帧本身是白底, 同色才不会看出一块方形底 */
    lv_obj_set_style_bg_color(lv_screen_active(), lv_color_white(), 0);
    lv_obj_set_style_bg_opa(lv_screen_active(), LV_OPA_COVER, 0);

    /* 标题 (中文字体) */
    lv_obj_t *label_title = lv_label_create(lv_screen_active());
    lv_label_set_text(label_title, "凯伦");
    lv_obj_set_style_text_font(label_title, &my_font_16, 0);
    lv_obj_align(label_title, LV_ALIGN_TOP_MID, 0, 15);

    /* 中央豆包卡通形象 (表情帧可切换) */
    create_face(lv_screen_active());

    /* 底部AI回复字幕 (滚动显示) */
    s_reply_label = lv_label_create(lv_screen_active());
    lv_label_set_long_mode(s_reply_label, LV_LABEL_LONG_MODE_SCROLL_CIRCULAR);
    lv_obj_set_width(s_reply_label, 280);
    lv_obj_set_style_text_font(s_reply_label, &my_font_16, 0);
    lv_obj_set_style_text_align(s_reply_label, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_reply_label, LV_ALIGN_BOTTOM_MID, 0, -20);
    lv_label_set_text(s_reply_label, "等待中...");
}

void ui_set_reply_text(const char *text)
{
    if (text == NULL || s_reply_label == NULL) return;   /* UI未创建时静默忽略 */

    /* 加锁更新 label, lv_label_set_text 内部会拷贝 */
    if (lvgl_port_lock(0)) {
        lv_label_set_text(s_reply_label, text);
        lvgl_port_unlock();
    }
}

/**
 * @brief 解码一个UTF-8码点
 * @param s 字节流指针
 * @param len 输出该字符占用的字节数(1~4, 非法序列时为0)
 * @return 码点值
 */
static uint32_t utf8_decode(const uint8_t *s, uint32_t *len)
{
    uint8_t c = s[0];
    uint32_t cp = c;
    uint32_t n = 1;

    if((c & 0xE0) == 0xC0){                 /*110xxxxx: 2字节序列*/
        cp = c & 0x1F; n = 2;
    }else if((c & 0xF0) == 0xE0){           /*1110xxxx: 3字节序列(常用汉字在此区间)*/
        cp = c & 0x0F; n = 3;
    }else if((c & 0xF8) == 0xF0){           /*11110xxx: 4字节序列(emoji在此区间)*/
        cp = c & 0x07; n = 4;
    }

    /*后续字节必须是10xxxxxx, 否则视为非法序列*/
    for(uint32_t i = 1; i < n; i++){
        if((s[i] & 0xC0) != 0x80){
            *len = 0;
            return 0;
        }
        cp = (cp << 6) | (s[i] & 0x3F);
    }

    *len = n;
    return cp;
}

void ui_set_reply_text_filtered(const char *raw_text)
{
    if (raw_text == NULL) return;

    /* 过滤字体里没有的字形(emoji)和Markdown符号, 防止乱码/星号上屏 */
    static char buf[1024];
    const uint8_t *p = (const uint8_t *)raw_text;
    size_t o = 0;

    buf[0] = '\0';
    while(*p && o + 4 < sizeof(buf)){       /*一个字符最多4字节, 预留'\0'*/
        uint32_t len = 0;
        uint32_t cp = utf8_decode(p, &len);
        if(len == 0){                       /*非法字节, 跳过*/
            p++;
            continue;
        }
        bool keep = (cp == '\n');           /*换行符无字形但必须保留*/
        if(!keep){
            /* Markdown格式符号(*#`)直接丢弃, 避免大模型回复里的**加粗**符号原样上屏 */
            keep = (cp != '*' && cp != '#' && cp != '`');
        }
        if(keep){
            lv_font_glyph_dsc_t dsc;
            keep = lv_font_get_glyph_dsc(&my_font_16, &dsc, cp, 0);  /*字体里有字形才保留*/
        }
        if(keep){
            memcpy(buf + o, p, len);
            o += len;
        }
        p += len;
    }
    buf[o] = '\0';

    if(buf[0] == '\0') return;              /*过滤后没内容, 不动字幕*/
    ui_set_reply_text(buf);
}

void ui_set_expression(ui_face_t face)
{
    if (s_face_img == NULL) return;         /* UI未创建时静默忽略 */
    if (face == UI_FACE_NONE || face == s_face_cur) return;   /* 同帧不重复刷新 */

    if (lvgl_port_lock(0)) {
        lv_image_set_src(s_face_img, ui_face_get(face));
        s_face_cur = face;
        lvgl_port_unlock();
    }
}
