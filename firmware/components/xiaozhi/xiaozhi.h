#ifndef __XIAOZHI_H__
#define __XIAOZHI_H__

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

/*websocket服务器地址*/
#define XIAOZHI_WS_SERVER "ws://192.168.111.103:8000/xiaozhi/v1"

/* 定义一个枚举类型,会话状态(比websocket连接多一层hello握手完成的含义) */
typedef enum
{
    XIAOZHI_STATE_DISCONNECTED = 0, /* 未就绪(未连接或hello握手未完成) */
    XIAOZHI_STATE_CONNECTED,       /* 已连接且hello握手完成, 可收发业务数据 */
}XIAOZHI_STATE;

/** 
 * 会话状态变化回调函数, state为当前状态 
 * @note 运行在websocket任务上下文, 回调内不要执行阻塞、延时、长时间运算 
 */
typedef void (*p_xiaozhi_state_callback)(XIAOZHI_STATE state);

/*收到服务器音频数据回调函数(二进制opus帧, M0阶段为服务器echo回来的音频)
 * @note 运行在websocket任务上下文, 回调内不要执行阻塞、延时、长时间运算
 */
typedef void (*p_xiaozhi_audio_callback)(const uint8_t *data, int len);

/* 新增: 服务端文本消息回调
 * type: "tts" / "stt" / "llm"
 * text: 消息中的 text 字段(可能为 NULL)
 * @note 运行在 websocket 任务上下文, 不要阻塞 */
 typedef void (*p_xiaozhi_text_callback)(const char *type, const char *text);

/**
 * @brief 初始化小智会话(内部完成websocket客户端初始化, 不发起连接)
 * @param state_cb 会话状态变化回调, 不需要传NULL
 * @param audio_cb 音频数据接收回调, 不需要传NULL
 * @return 成功/失败
 * @note 【重要】上电**仅调用一次**；需配合xiaozhi_start()发起连接
 */
esp_err_t xiaozhi_init(p_xiaozhi_state_callback state_cb,
                       p_xiaozhi_audio_callback audio_cb,
                       p_xiaozhi_text_callback text_cb);

/**
 * @brief 发起连接(连接建立后自动发hello握手, 内部已开启断线自动重连)
 * @note 需等wifi连接成功后再调用
 * @return 成功/失败
 */
esp_err_t xiaozhi_start(void);

/**
 * @brief 主动断开会话(停止后不再自动重连, 需重新start才会再连)
 * @return 成功/失败
 */
esp_err_t xiaozhi_stop(void);

/**
 * @brief 查询会话是否就绪(websocket已连接且hello握手完成)
 * @return true: 就绪, false: 未就绪
 */
bool xiaozhi_is_session_ready(void);

/**
 * @brief 查询服务端是否正在播报TTS(收到tts start~tts stop之间)
 * @return true: 播报中(句子合成间隙也返回true), false: 空闲
 * @note 供打断判断用: 只看本地音频缓冲会在句子间隙误判为空闲而漏发abort
 */
bool xiaozhi_is_tts_active(void);

/**
 * @brief 获取当前会话ID(hello握手完成后由服务器分配)
 * @return session_id字符串, 未握手成功时为空串
 */
const char *xiaozhi_get_session_id(void);

/**
 * @brief 发送音频数据(二进制帧, M1阶段麦克风采集数据走这里)
 * @param data 音频数据
 * @param len  长度(字节)
 * @return 成功/失败
 */
esp_err_t xiaozhi_send_audio(const uint8_t *data, int len);

/**
 * @brief 发送监听状态消息 {"type":"listen","state":"..."}
 * @param state 状态: "start"开始说话 / "stop"结束说话 / "detect"唤醒
 * @return 成功/失败
 */
esp_err_t xiaozhi_send_listen_state(const char *state);

/**
 * @brief 发送打断消息 {"type":"abort"}
 * @return 成功/失败
 */
esp_err_t xiaozhi_send_abort(void);

/**
 * @brief 反初始化, 释放所有资源; 调用后需重新init才能再次使用
 */
void xiaozhi_deinit(void);

#endif // __XIAOZHI_H__