#include "nvs_flash.h"
#include "spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "wifi_manager.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "xiaozhi.h"
#include "nocodec_audio.h"
#include "key.h"
#include "freertos/ringbuf.h"
#include "board.h"
#include "lvgl_port.h"
#include "ui_main.h"
#include <string.h>

/*WIFI 账号密码*/
#define WIFI_SSID "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

static const char *TAG = "esp32_main";

/*音频参数(与hello声明的16k/1ch/60ms一致)*/
#define AUDIO_SAMPLE_RATE   16000
#define AUDIO_FRAME_MS      60
#define AUDIO_FRAME_SAMPLES (AUDIO_SAMPLE_RATE * AUDIO_FRAME_MS / 1000)   /* 960样本 */
#define AUDIO_FRAME_BYTES   (AUDIO_FRAME_SAMPLES * sizeof(int16_t))       /* 1920字节 */

#define TTS_RINGBUF_SIZE  (128 * 1024)    /*TTS音频缓冲区: 128k(存PSRAM, 约4s余量; 否则回退内部RAM)*/
static RingbufHandle_t s_tts_ringbuf = NULL;    /*TTS音频缓冲区句柄(生产者: ws回调, 消费者: 播放任务)*/

/*
 * v0.4 M2 最终架构: 设备 = "播报时闭嘴的全双工管道", 会话大脑全在服务端
 * ─────────────────────────────────────────────────────────────────
 *   休眠   : mic 全量上行 → 服务端 VAD切句+ASR → 文本含"小智" → 唤醒(播欢迎语)
 *   播报   : 设备关上行(说唤醒词也不听), 零打断可能; 按键 = 本地清缓冲+发abort打断
 *   对话   : mic 上行 → 服务端缓冲+判停(静音800ms→识别→回复); 唤醒词常开(纯唤醒→再问候)
 *   挽留   : 静音10s → 服务端播"你还在吗" → 2s应答窗(说"好的"→休眠/说别的→继续/无声→休眠)
 *   设备侧只剩三件事: 非播报期上行 / 播报中按键打断 / 播报结束沿清播放缓冲。
 *   会话生命周期(唤醒/判停/挽留/休眠切换)全部由服务端状态机管理。
 *   afe_sr/esp-sr 已移除(PDM+DAC无codec硬件做不了板端AEC); P3唤醒词时以WakeNet载体回归。
 */

/* ===== 屏幕表情联动: 播报中张嘴帧, 字幕命中情绪词时插播情绪帧 ===== */
#define FACE_HOLD_US   (1200 * 1000)     /* 情绪帧保持时长(us) */
static int64_t s_face_hold_until = 0;    /* 情绪帧到期时刻(0=当前没有情绪帧) */

/**
 * @brief 从回复句子猜情绪 (纯关键词匹配, 没命中返回 UI_FACE_NONE)
 * @param text 服务端下发的句子文本(UTF-8)
 */
static ui_face_t face_emotion_of(const char *text)
{
    /* 关键词按 UTF-8 字节直接匹配, 中文整字串不受编码影响 */
    static const char *const k_happy[] = {"开心", "高兴", "太好了", "好呀", "哈哈", "喜欢", "真棒", "不客气"};
    static const char *const k_sad[]   = {"抱歉", "难过", "伤心", "遗憾", "可惜", "没帮上", "对不住"};
    static const char *const k_angry[] = {"生气", "讨厌", "别烦", "不可以", "警告"};
    static const char *const k_surp[]  = {"哇", "居然", "竟然", "没想到", "天啊", "不会吧"};
    size_t i;

    if(text == NULL){
        return UI_FACE_NONE;
    }
    for(i = 0; i < sizeof(k_happy)/sizeof(k_happy[0]); i++){
        if(strstr(text, k_happy[i]) != NULL) return UI_FACE_HAPPY;
    }
    for(i = 0; i < sizeof(k_sad)/sizeof(k_sad[0]); i++){
        if(strstr(text, k_sad[i]) != NULL) return UI_FACE_SAD;
    }
    for(i = 0; i < sizeof(k_angry)/sizeof(k_angry[0]); i++){
        if(strstr(text, k_angry[i]) != NULL) return UI_FACE_ANGRY;
    }
    for(i = 0; i < sizeof(k_surp)/sizeof(k_surp[0]); i++){
        if(strstr(text, k_surp[i]) != NULL) return UI_FACE_SURPRISED;
    }
    return UI_FACE_NONE;
}

/**
 * @brief 服务端文本回调
 * @param type 消息类型
 * @param text 消息文本
 * @note 运行在 websocket 任务上下文, 不要阻塞
 */
static void on_xiaozhi_text(const char *type, const char *text)
{
    if(text == NULL) return;

    /* 回复句子: 命中情绪关键词就先插播情绪帧, 1.2s 后自动回到播报/待机帧 */
    if(strcmp(type, "tts") == 0){
        ui_face_t emo = face_emotion_of(text);
        if(emo != UI_FACE_NONE){
            ui_set_expression(emo);
            s_face_hold_until = esp_timer_get_time() + FACE_HOLD_US;
        }
    }

    /* 过滤字形/Markdown符号 + 更新字幕, 都在 ui 层完成(内部自带LVGL互斥锁, 跨任务安全) */
    ui_set_reply_text_filtered(text);
    ESP_LOGI(TAG, "text[%s] raw: %s", type, text);
}

/**
 * @brief wifi状态回调
 * @param state wifi状态
 * @note 连上后才发起小智连接(websocket依赖网路)
 */
static void on_wifi_state(WIFI_STATE state)
{
    switch(state){
        case WIFI_STATE_CONNECTED:
            ESP_LOGI(TAG, "wifi connected, start xiaozhi");
            xiaozhi_start();                    //wifi连上后才发起小智连接(websocket依赖网路)
            break;
        default:
            break;
    }
}

/**
 * @brief 小智状态回调
 * @param state 小智状态
 */
static void on_xiaozhi_state(XIAOZHI_STATE state)
{
    ESP_LOGI(TAG, "xiaozhi state: %s", state == XIAOZHI_STATE_CONNECTED ? "READY" : "DISCONNECTED");
    /* 连上/断开都回待机微笑, 避免停在半截播报表情 */
    s_face_hold_until = 0;
    ui_set_expression(UI_FACE_IDLE);
}

/**
 * 收到服务器音频(TTS PCM): 入队给播放任务
 */
static void on_xiaozhi_audio(const uint8_t *data, int len)
{
    if(s_tts_ringbuf == NULL){
        return;
    }
    if(xRingbufferSend(s_tts_ringbuf, data, len, pdMS_TO_TICKS(200)) != pdTRUE){
        ESP_LOGW(TAG, "tts ringbuf full, drop %d bytes", len);          /*满则丢帧, 不阻塞ws任务*/
    }
}

/**
 * @brief 清空TTS播放缓冲(打断时立即静音用)
 * @note  必须归还每一块, 否则缓冲空间泄露
 */
static void tts_ringbuf_flush(void)
{
    size_t item_size = 0;
    uint8_t *data;
    if(s_tts_ringbuf == NULL){
        return;
    }
    while((data = xRingbufferReceive(s_tts_ringbuf, &item_size, 0)) != NULL){
        vRingbufferReturnItem(s_tts_ringbuf, (void *)data);
    }
}

/**
 * @brief 播放TTS任务
 * @note  从环形缓冲区读取TTS音频送喇叭, 缓冲空时阻塞休眠, 不占用CPU
 */
void speaker_task(void *args)
{
    size_t item_size = 0;
    if(s_tts_ringbuf == NULL){                 /*缓冲创建失败, 任务自删, 防止NULL句柄assert崩溃*/
        ESP_LOGE(TAG, "speaker_task exit: tts ringbuf NULL");
        vTaskDelete(NULL);
    }
    while(1){
        uint8_t *data = (uint8_t *)xRingbufferReceive(s_tts_ringbuf, &item_size, portMAX_DELAY);
        if(data == NULL){
            continue;
        }
        audio_write((const int16_t *)data, item_size / sizeof(int16_t));
        vRingbufferReturnItem(s_tts_ringbuf, (void *)data);     /* 释放缓冲区, 必须归还, 否则缓冲空间泄露 */
    }
}

/**
 * @brief 音频泵任务: 7x24读mic, 非播报期上行 + 播报中按键打断
 * @note  上行闸门 = 非播报期(!tts_active):
 *          - 休眠期: 服务端拿上行音频做唤醒词识别(切句+ASR+匹配)
 *          - 对话期: 服务端缓冲做ASR + 判停VAD
 *        播报期关闸: 上行的只有喇叭回声, 服务端无打断VAD消费它, 传了有害无益
 *        audio_read阻塞等DMA攒够60ms音频, 本身就是真实节拍, 无数据时任务休眠让出CPU
 */
static void audio_pump_task(void *args)
{
    //1. 分配一个帧缓冲区, 用于mic采集和上行
    uint8_t *frame_buf = (uint8_t *)heap_caps_malloc(AUDIO_FRAME_BYTES, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if(frame_buf == NULL){
        ESP_LOGE(TAG, "audio pump buf malloc failed");
        vTaskDelete(NULL);
        return;
    }

    static bool prev_tts = false;                   /*播报状态: 上一帧 */
    static bool prev_key = false;                   /*按键状态: 上一帧 */
    while(1){
        // 2. 读mic帧
        int got = audio_read((int16_t *)frame_buf, AUDIO_FRAME_SAMPLES);
        if(got <= 0){
            continue;                               /*I2S超时无数据(罕见兜底), 直接下一轮*/
        }

        bool tts = xiaozhi_is_tts_active();         /*播报状态: 当前帧 */
        bool key = get_key_state();                 /*按键状态: 当前帧 */

        /*播报中按键(上升沿) = 打断: 立即清播放缓冲 + 发abort
         *服务端收到abort取消流水线, 并顺势进入对话收音态, 用户直接说新指令 */
        if(tts && key && !prev_key && xiaozhi_is_session_ready()){
            tts_ringbuf_flush();                    /*立即静音(不等服务端来回) */
            xiaozhi_send_abort();
            ESP_LOGI(TAG, "button abort during playback");
        }
        prev_key = key;

        /*按键(上升沿)且不在播报: 手动唤醒 / 手动结束收音
         *  休眠期  -> 服务端播欢迎语进对话, 不用喊唤醒词
         *  对话期  -> 说完按一下立即识别, 不用等VAD判停
         *  播报期  -> 走上面的打断分支(abort) */
        if(!tts && key && !prev_key && xiaozhi_is_session_ready()){
            if(xiaozhi_send_listen_state("detect") == ESP_OK){
                ESP_LOGI(TAG, "button: manual wake / end of speech");
            }
        }

        /*播报结束沿(tts stop): 清播放缓冲 —— 打断时清残余(按键路径已清过, 此处兜底
         *服务端tts stop与在途帧的窗口); 自然播完时缓冲已空, 清等于无操作 */
        if(prev_tts && !tts){
            tts_ringbuf_flush();
            ESP_LOGI(TAG, "tts stop, flush playback buffer");
            if(s_face_hold_until == 0){
                ui_set_expression(UI_FACE_IDLE);        /*播完回待机微笑(情绪帧没到期就先留着)*/
            }
        }
        if(!prev_tts && tts){
            ui_set_expression(UI_FACE_TALK);            /*开始播报: 切张嘴帧*/
        }
        /*情绪帧到期: 播报中回张嘴帧, 否则回待机微笑*/
        if(s_face_hold_until != 0 && esp_timer_get_time() >= s_face_hold_until){
            s_face_hold_until = 0;
            ui_set_expression(tts ? UI_FACE_TALK : UI_FACE_IDLE);
        }
        prev_tts = tts;

        /*上行闸门: 非播报期(休眠听唤醒词 / 对话期识别+判停) */
        if(!tts && xiaozhi_is_session_ready()){
            if(xiaozhi_send_audio(frame_buf, got * sizeof(int16_t)) != ESP_OK){
                /*发送失败只丢帧, 不中断采集*/
            }
        }
        /*播报期: 直接丢弃 */
    }
}

void app_main(void)
{
    /*1. nvs flash初始化 */
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    /*2. 板级初始化: XL9555/IO方向/LCD复位+面板+背光/按键 */
    board_init();

    /*3. 创建LVGL任务(UI创建/触摸/刷新都在任务里) */
    xTaskCreate(lvgl_task, "lvgl_task", 8192, NULL, 5, NULL);

    /*4. 板级音频外设(喇叭+麦克风), 采样率由应用决定 */
    board_audio_init(AUDIO_SAMPLE_RATE);

    /*5. 创建TTS环形缓冲(放PSRAM, 省内部RAM给WIFI/LVGL) + 播放任务 */
    s_tts_ringbuf = xRingbufferCreateWithCaps(TTS_RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM);
    if(s_tts_ringbuf == NULL){
        /* PSRAM不可用时回退内部RAM创建, 尽量保住功能 */
        ESP_LOGW(TAG, "PSRAM ringbuf create failed, fallback to internal RAM");
        s_tts_ringbuf = xRingbufferCreate(TTS_RINGBUF_SIZE, RINGBUF_TYPE_BYTEBUF);
    }
    if(s_tts_ringbuf == NULL){
        ESP_LOGE(TAG, "xRingbufferCreate failed");
    }
    xTaskCreatePinnedToCore(speaker_task, "speaker_task", 4096, NULL, 5, NULL, 1);

    /*6. 挂载spiffs文件系统 */
    spiffs_mount();

    /*7. 初始化小智(只注册回调, 不发起连接)*/
    xiaozhi_init(on_xiaozhi_state, on_xiaozhi_audio, on_xiaozhi_text);

    /*8. 初始化wifi并连接, 连上后由on_wifi_state触发xiaozhi_start*/
    wifi_manager_init(on_wifi_state);
    wifi_manager_connect(WIFI_SSID, WIFI_PASSWORD);

    /*9. 创建音频泵任务(7x24读mic: 非播报期上行+播报中按键打断, 绑核心1让开WIFI所在核心0) */
    xTaskCreatePinnedToCore(audio_pump_task, "audio_pump", 4096, NULL, 5, NULL, 1);

    while(1){
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
