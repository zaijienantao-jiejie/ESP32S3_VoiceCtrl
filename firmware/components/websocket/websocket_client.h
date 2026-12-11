#ifndef __WEBSOCKET_CLIENT_H__
#define __WEBSOCKET_CLIENT_H__

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/*定义一个枚举类型, 用来记录websocket客户端的连接状态*/
typedef enum
{
    WS_CLIENT_STATE_DISCONNECTED = 0,   /*已断开连接(组件内部会自动重连)*/
    WS_CLIENT_STATE_CONNECTED,          /*已连接到服务器*/
}WS_CLIENT_STATE;

/*websocket连接状态变化回调函数, state为当前状态*/
typedef void (*p_ws_state_callback)(WS_CLIENT_STATE state);

/*收到服务器数据回调函数
 * @note 运行在websocket客户端任务上下文, 回调内不要执行阻塞、延时、长时间运算
 * @param data    收到的数据(大于缓冲区的消息已自动重组完成)
 * @param len     本条消息长度(字节)
 * @param op_code 帧类型: 0x01文本, 0x02二进制
 */
typedef void (*p_ws_data_callback)(const char *data, int len, int op_code);

/**
 * @brief 初始化websocket客户端(仅创建客户端+注册事件, 不发起连接)
 * @param uri      服务器地址, 如 "ws://192.168.1.100:8080"
 * @param state_cb 状态变化回调函数, 不需要传NULL
 * @param data_cb  数据接收回调函数, 不需要传NULL
 * @return 成功/失败 esp_err_t ESP_OK成功，其他值为错误码
 * @note 【重要】上电**仅调用一次**；需配合websocket_client_start()发起连接
 */
esp_err_t websocket_client_init(const char *uri, p_ws_state_callback state_cb, p_ws_data_callback data_cb);

/**
 * @brief 发起连接, 内部已开启断线自动重连(wifi恢复后也会自动重连)
 * @return 成功/失败
 */
esp_err_t websocket_client_start(void);

/**
 * @brief 主动停止连接(停止后不再自动重连, 需重新start才会再连)
 * @return 成功/失败
 */
esp_err_t websocket_client_stop(void);

/**
 * @brief 查询websocket连接状态
 * @return true: 已连接服务器, false: 未连接
 */
bool websocket_client_is_connected(void);

/**
 * @brief 发送文本数据
 * @param data 数据(字符串)
 * @param len  长度(字节), 传-1则自动按字符串长度计算
 * @return 成功/失败
 */
esp_err_t websocket_client_send_text(const char *data, int len);

/**
 * @brief 发送二进制数据
 * @param data 数据
 * @param len  长度(字节)
 * @return 成功/失败
 */
esp_err_t websocket_client_send_binary(const uint8_t *data, int len);

/**
 * @brief websocket客户端反初始化, 释放所有资源; 调用后需重新init才能再次使用
 */
void websocket_client_deinit(void);

#endif // __WEBSOCKET_CLIENT_H__
