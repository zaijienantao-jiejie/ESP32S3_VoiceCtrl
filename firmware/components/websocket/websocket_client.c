#include "websocket_client.h"
#include <string.h>
#include <stdlib.h>
#include "esp_log.h"
#include "esp_websocket_client.h"
#include "esp_timer.h"

static const char *TAG = "WS_CLIENT";

/* ==================== 组件内部状态 ==================== */
static esp_websocket_client_handle_t s_client = NULL;  /* websocket客户端句柄 */
static p_ws_state_callback s_state_cb = NULL;          /* 状态回调函数指针, 上层注册用于接收连接/断开事件 */
static p_ws_data_callback s_data_cb = NULL;            /* 数据回调函数指针, 收到服务器数据时通知上层 */
static bool s_is_connected = false;                    /* 连接标志位, true:已连接, false:未连接 */
static bool s_started = false;                         /* start/stop状态(重连看门狗只在此之间工作) */
static int64_t s_disconnect_us = 0;                    /* 最近一次断开/启动的时刻(重连看门狗锚点) */
static esp_timer_handle_t s_reconn_timer = NULL;       /* 重连看门狗定时器 */

/* 大消息分片重组缓冲: 消息超过buffer_size时底层拆成多个DATA事件, 这里重新拼回完整消息 */
static char *s_rx_buf = NULL;      /* 分片数据暂存缓冲 */
static int s_rx_total = 0;         /* 消息总长度 */
static int s_rx_op = 0;            /* 首片的帧类型(文本/二进制) */

/**
 * @brief websocket系统事件回调处理函数
 * @param arg        用户自定义参数, 本工程未使用, 传NULL
 * @param event_base 事件基础类型
 * @param event_id   事件ID, 区分具体事件
 * @param event_data 事件携带的数据结构体指针
 * @note 该函数运行在websocket客户端任务上下文, 回调内不要执行阻塞、延时、长时间运算
 */
static void ws_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    esp_websocket_event_data_t *data = (esp_websocket_event_data_t *)event_data;

    switch (event_id)
    {
        case WEBSOCKET_EVENT_CONNECTED: // 与服务器完成websocket握手
            s_is_connected = true;
            ESP_LOGI(TAG, "connected to server");
            /* 通知上层已连接(上层收到后在hello握手等业务) */
            if (s_state_cb != NULL)
            {
                s_state_cb(WS_CLIENT_STATE_CONNECTED);
            }
            break;

        case WEBSOCKET_EVENT_DISCONNECTED: // 连接断开: 服务器主动断开/网络异常/wifi断开都会触发
            s_is_connected = false;
            s_disconnect_us = esp_timer_get_time();    /* 重连看门狗计时起点 */
            ESP_LOGW(TAG, "disconnected from server, auto reconnecting...");
            /* 通知上层已断开(上层收到后做清理, 如丢弃会话状态) */
            if (s_state_cb != NULL)
            {
                s_state_cb(WS_CLIENT_STATE_DISCONNECTED);
            }
            /* 丢弃未完成的分片重组数据, 防止下次连接复用脏数据 */
            if (s_rx_buf != NULL)
            {
                free(s_rx_buf);
                s_rx_buf = NULL;
            }
            break;

        case WEBSOCKET_EVENT_DATA: // 收到数据(或心跳帧)
            /* data_len为0的是心跳/空帧(ping/pong自动应答产生的空事件), 直接忽略 */
            if (data->data_len <= 0)
            {
                break;
            }
            /* 只处理文本(0x01)/二进制(0x02)/续帧(0x00), 过滤ping(0x9)/pong(0xA)/close(0x8)等控制帧 */
            if (data->op_code != 0x00 && data->op_code != 0x01 && data->op_code != 0x02)
            {
                break;
            }

            if (data->payload_len <= data->data_len)
            {
                /* 情况1: 整条消息在一个DATA事件内收完(未超过接收缓冲区), 直接回调上层 */
                if (s_data_cb != NULL)
                {
                    s_data_cb(data->data_ptr, data->data_len, data->op_code);
                }
            }
            else
            {
                /* 情况2: 消息超过接收缓冲区被底层分片, 先重组再回调 */
                if (data->payload_offset == 0)
                {
                    /* 首片: 申请重组缓冲, 记录消息总长和帧类型 */
                    free(s_rx_buf);
                    s_rx_buf = malloc(data->payload_len);
                    s_rx_total = data->payload_len;
                    s_rx_op = data->op_code;
                }
                if (s_rx_buf == NULL)
                {
                    ESP_LOGE(TAG, "rx buffer malloc failed");
                    break;
                }
                /* 把本片数据拷贝到重组缓冲的对应位置 */
                memcpy(s_rx_buf + data->payload_offset, data->data_ptr, data->data_len);
                if (data->payload_offset + data->data_len >= s_rx_total)
                {
                    /* 末片: 数据已拼完整, 回调上层并释放缓冲 */
                    if (s_data_cb != NULL)
                    {
                        s_data_cb(s_rx_buf, s_rx_total, s_rx_op);
                    }
                    free(s_rx_buf);
                    s_rx_buf = NULL;
                }
            }
            break;

        case WEBSOCKET_EVENT_ERROR: // 组件内部报错(网络超时/握手失败等)
            ESP_LOGE(TAG, "websocket error event");
            break;

        case WEBSOCKET_EVENT_CLOSED: // 连接彻底关闭
            ESP_LOGI(TAG, "websocket closed");
            break;

        default:
            break;
    }
}

/**
 * @brief 重连看门狗(5s周期): 断线15s仍未连上 → close+start 强制重建客户端
 * @note  esp_websocket_client 自带3s自动重连, 但个别断开序列(如服务端进程被杀)
 *        会让库内状态机卡住不再重试(已知问题类); 应用层兜底: 每15s强制整轮重连,
 *        直到连上为止。close+start 会完整重建状态机, 任何卡死都能救活。
 */
static void reconn_watchdog_cb(void *arg)
{
    if (!s_started || websocket_client_is_connected() || s_disconnect_us == 0)
    {
        return;                                     /* 已停止/已连上/尚未开始过: 不介入 */
    }
    int64_t elapsed_us = esp_timer_get_time() - s_disconnect_us;
    if (elapsed_us < 15000LL * 1000)
    {
        return;                                     /* 断开后15s内: 让底层自带的3s重连先跑 */
    }
    ESP_LOGW(TAG, "no reconnect for 15s, force restart websocket client");
    s_disconnect_us = esp_timer_get_time();         /* 重置锚点: 下一轮15s后再试 */
    esp_websocket_client_close(s_client, pdMS_TO_TICKS(1000));
    esp_websocket_client_start(s_client);
}

/**
 * @brief 初始化websocket客户端
 * @param uri      服务器地址, 如 "ws://192.168.1.100:8080"
 * @param state_cb 状态变化回调函数
 * @param data_cb  数据接收回调函数
 * @return 成功/失败
 * @note 仅创建客户端+注册事件, 不会立即发起连接; 上电仅调用一次
 */
esp_err_t websocket_client_init(const char *uri, p_ws_state_callback state_cb, p_ws_data_callback data_cb)
{
    /*1. 参数合法性检查: 空值校验 + 防止重复初始化*/
    if (uri == NULL)
    {
        ESP_LOGE(TAG, "uri is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    if (s_client != NULL)
    {
        ESP_LOGE(TAG, "already initialized, do not re-init");
        return ESP_ERR_INVALID_STATE;
    }
    /*2. 客户端配置*/
    esp_websocket_client_config_t config = {
        .uri = uri,                       /* 服务器地址 */
        .buffer_size = 2048,              /* 收发缓冲区, 决定单帧最大接收长度(超过会分片) */
        .network_timeout_ms = 5000,       /* 网络读写超时 */
        .reconnect_timeout_ms = 3000,     /* 断线后自动重连间隔 */
    };
    /*3. 创建客户端(未设置disable_auto_reconnect, 默认已开启自动重连)*/
    s_client = esp_websocket_client_init(&config);
    if (s_client == NULL)
    {
        ESP_LOGE(TAG, "esp_websocket_client_init failed");
        return ESP_FAIL;
    }
    /*4. 注册事件回调, WEBSOCKET_EVENT_ANY表示监听所有事件 */
    esp_websocket_register_events(s_client, WEBSOCKET_EVENT_ANY, ws_event_handler, NULL);
    /*5. 保存上层回调函数指针 */
    s_state_cb = state_cb;
    s_data_cb = data_cb;
    /*6. 创建重连看门狗(5s周期检查, 断线15s未恢复就强制重建连接) */
    esp_timer_create_args_t timer_cfg = {
        .callback = reconn_watchdog_cb,
        .name = "ws_reconn",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_cfg, &s_reconn_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(s_reconn_timer, 5000000));
    ESP_LOGI(TAG, "websocket client init ok: %s", uri);
    return ESP_OK;
}

/**
 * @brief 发起连接(内部已开启断线自动重连, wifi恢复后自动重连)
 * @return 成功/失败
 */
esp_err_t websocket_client_start(void)
{
    if (s_client == NULL)
    {
        ESP_LOGE(TAG, "please init first");
        return ESP_ERR_INVALID_STATE;
    }
    s_started = true;
    s_disconnect_us = esp_timer_get_time();     /* 锚点: 若15s仍未连上(如wifi未就绪), 看门狗介入重试 */
    return esp_websocket_client_start(s_client);
}

/**
 * @brief 主动停止连接(停止后不再自动重连, 需重新start才会再连)
 * @return 成功/失败
 */
esp_err_t websocket_client_stop(void)
{
    if (s_client == NULL)
    {
        ESP_LOGE(TAG, "please init first");
        return ESP_ERR_INVALID_STATE;
    }
    s_started = false;                          /* 停止后看门狗不再介入(需重新start) */
    return esp_websocket_client_stop(s_client);
}

/**
 * @brief 查询连接状态
 * @return true: 已连接服务器, false: 未连接
 */
bool websocket_client_is_connected(void)
{
    /* 以库内真实状态为准: 事件驱动的本地标志在个别断开序列下会与库内状态脱同步
     * (脱同步时pump每60ms撞一次墙, 刷"Websocket client is not connected") */
    if (s_client == NULL)
    {
        return false;
    }
    return esp_websocket_client_is_connected(s_client);
}

/**
 * @brief 发送文本数据
 * @param data 数据(字符串)
 * @param len  长度(字节), 传-1自动按字符串长度计算
 * @return 成功/失败
 */
esp_err_t websocket_client_send_text(const char *data, int len)
{
    /*1. 状态检查: 未初始化/未连接直接返回失败 */
    if (s_client == NULL)
    {
        ESP_LOGE(TAG, "please init first");
        return ESP_ERR_INVALID_STATE;
    }
    if (!websocket_client_is_connected())
    {
        ESP_LOGW(TAG, "not connected, send aborted");
        return ESP_ERR_INVALID_STATE;
    }
    /*2. len为-1时自动计算字符串长度 */
    if (len < 0)
    {
        len = strlen(data);
    }
    /*3. 底层发送, 阻塞超时2秒 */
    int sent = esp_websocket_client_send_text(s_client, data, len, pdMS_TO_TICKS(2000));
    return (sent > 0) ? ESP_OK : ESP_FAIL;
}

/**
 * @brief 发送二进制数据
 * @param data 数据
 * @param len  长度(字节)
 * @return 成功/失败
 */
esp_err_t websocket_client_send_binary(const uint8_t *data, int len)
{
    /*1. 状态检查 */
    if (s_client == NULL)
    {
        ESP_LOGE(TAG, "please init first");
        return ESP_ERR_INVALID_STATE;
    }
    if (!websocket_client_is_connected())
    {
        ESP_LOGW(TAG, "not connected, send aborted");
        return ESP_ERR_INVALID_STATE;
    }
    /*2. 底层发送二进制帧, 阻塞超时2秒 */
    int sent = esp_websocket_client_send_bin(s_client, (const char *)data, len, pdMS_TO_TICKS(2000));
    return (sent > 0) ? ESP_OK : ESP_FAIL;
}

/**
 * @brief websocket客户端反初始化, 释放所有资源
 * @note 调用后需重新init才能再次使用
 */
void websocket_client_deinit(void)
{
    if (s_client == NULL)
    {
        return;
    }
    /*0. 停掉重连看门狗 */
    s_started = false;
    if (s_reconn_timer != NULL)
    {
        esp_timer_stop(s_reconn_timer);
        esp_timer_delete(s_reconn_timer);
        s_reconn_timer = NULL;
    }
    /*1. 先停止客户端(内部会置位不重连标志) */
    esp_websocket_client_close(s_client, pdMS_TO_TICKS(2000));
    /*2. 销毁客户端, 释放socket与任务资源 */
    esp_websocket_client_destroy(s_client);
    s_client = NULL;
    /*3. 重置标志位 */
    s_is_connected = false;
    s_state_cb = NULL;
    s_data_cb = NULL;
    /*4. 释放分片重组缓冲 */
    if (s_rx_buf != NULL)
    {
        free(s_rx_buf);
        s_rx_buf = NULL;
    }
    ESP_LOGI(TAG, "websocket client deinit ok");
}
