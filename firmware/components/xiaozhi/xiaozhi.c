#include "xiaozhi.h"
#include <string.h>
#include <stdio.h>
#include "esp_log.h"
#include "cJSON.h"
#include "websocket_client.h"
#include "esp_mac.h"
#include "mcp_server.h"    /* ★ 新增 */

static const char *TAG = "XIAOZHI";

static bool s_initialized = false;                                      // 初始化标志位, 防止重复初始化
static volatile XIAOZHI_STATE s_state = XIAOZHI_STATE_DISCONNECTED;     // 当前状态
static volatile bool s_tts_active = false;                              // 服务端TTS播报中(tts start~stop之间), 供打断判断用
static char s_session_id[64] = {0};                                     // 服务器分配的会话ID, 重连时带上可续接会话

static p_xiaozhi_state_callback s_state_cb = NULL;                      // 状态回调函数指针
static p_xiaozhi_audio_callback s_audio_cb = NULL;                      // 音频回调函数指针
static p_xiaozhi_text_callback s_text_cb = NULL;                        // 文本回调函数指针

static esp_err_t xiaozhi_send_hello(void);                              // 发送hello握手消息
static void xiaozhi_handle_text(const char *data, int len);             // 处理文本消息

/**
 * @brief websocket 状态变化回调函数
 * @param state 状态
 */
static void ws_state_handler(WS_CLIENT_STATE state)
{
    if(state == WS_CLIENT_STATE_CONNECTED){
        // s_state = XIAOZHI_STATE_CONNECTED;
        // if(s_state_cb){
        //     s_state_cb(XIAOZHI_STATE_CONNECTED);
        // }
        // 握手成功之后, 才修改状态
        /*连接建立,立即发送hello握手(小智官方esp32工程同款做法,发送带超时不会卡死)*/
        ESP_LOGI(TAG, "websocket connected, send hello.....");
        xiaozhi_send_hello();
    }else{
        /*断开: 会话作废,通知应用层(底层自动重连, 重连成功会重新走hello握手)*/
        s_state = XIAOZHI_STATE_DISCONNECTED;
        s_tts_active = false;                /*断线复位播报状态, 防止卡在"播报中"误发abort*/
        if(s_state_cb){
            // 调用状态回调函数, 通知应用层
            s_state_cb(XIAOZHI_STATE_DISCONNECTED);
        }
    }
}

/**
 * @brief websocket 数据变化回调函数
 * @param data 数据
 * @param len 数据长度
 * @param op_code 操作码
 */
static void ws_data_handler(const char *data, int len, int op_code)
{
    if(op_code == 0x01){
        /*文本帧: JSON业务消息(hello应答/tts/stt等)*/
        xiaozhi_handle_text(data, len);
    }else if(op_code == 0x02){
        /*二进制帧: 服务器下发的音频数据, 交给应用层(M0阶段为服务器echo回来的音频) */
        if(s_audio_cb){
            s_audio_cb((const uint8_t *)data, len);
        }
    }
}

/**
 * @brief 发送hello握手消息(连接建立后调用)
 * @return ESP_OK 成功 ESP_FAIL 失败
 */
static esp_err_t xiaozhi_send_hello(void)
{
    /*1. 构造hello: 音频参数与服务端audio_params约定一致(opus/16000/1ch/60ms)*/
    cJSON *root = cJSON_CreateObject();
    cJSON *params = cJSON_CreateObject();
    if(root == NULL || params == NULL){
        ESP_LOGE(TAG, "cJSON_CreateObject failed");
        if (root!=NULL){
            cJSON_Delete(root);
        }
        if (params!=NULL){
            cJSON_Delete(params);
        }
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddStringToObject(root, "type", "hello");
    cJSON_AddNumberToObject(root, "version", 1);
    cJSON_AddStringToObject(root, "transport", "websocket");
    /* ★ 新增: 声明支持 MCP */
    cJSON *features = cJSON_CreateObject();
    cJSON_AddBoolToObject(features, "mcp", true);
    cJSON_AddItemToObject(root, "features", features);

    /*2. 有旧session_id则带上, 服务器可续接上次会话, 首次连接不带*/
    if(s_session_id[0] != '\0'){
        cJSON_AddStringToObject(root, "session_id", s_session_id);
    }
    cJSON_AddStringToObject(params, "format", "opus");
    cJSON_AddNumberToObject(params, "sample_rate", 16000);
    cJSON_AddNumberToObject(params, "channels", 1);
    cJSON_AddNumberToObject(params, "frame_duration", 60);
    cJSON_AddItemToObject(root, "audio_params", params);        // 添加audio_params子节点

    /*3. 序列化发送 */
    char *payload = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if(payload == NULL){
        ESP_LOGE(TAG, "cJSON_PrintUnformatted failed");
        return ESP_ERR_NO_MEM;
    }
    ESP_LOGI(TAG, "sending hello: %s", payload);
    esp_err_t ret = websocket_client_send_text(payload, -1);
    cJSON_free(payload);
    return ret;
}

/**
 * @brief 处理小智服务器文本消息(解析JSON后按type分发)
 * @param data 数据
 * @param len 数据长度
 */
static void xiaozhi_handle_text(const char *data, int len)
{
    /*1. websocket回调的数据不带'\0'结尾, 拷贝一份补结尾再解析*/
    char *text = malloc(len + 1);
    if(text == NULL){
        ESP_LOGE(TAG, "malloc failed");
        return;
    }
    memcpy(text, data, len);
    text[len] = '\0';

    /*2. 解析JSON */
    cJSON *root = cJSON_Parse(text);
    if(root == NULL){
        ESP_LOGE(TAG, "cJSON_Parse failed: %s", text);
        free(text);
        return;
    }

    cJSON *type_item = cJSON_GetObjectItem(root, "type");
    if(type_item == NULL || !cJSON_IsString(type_item)){
        ESP_LOGE(TAG, "msg without type field: %s", text);
        cJSON_Delete(root);
        free(text);
        return;
    }
    const char *type = type_item->valuestring;

    /*3. 按type分发处理 */
    if(strcmp(type, "hello") == 0){
        /* 服务器hello应答: 保存session_id, 会话就绪, 通知应用层 */
        cJSON *session_id = cJSON_GetObjectItem(root, "session_id");
        if(session_id != NULL && cJSON_IsString(session_id) && session_id->valuestring!= NULL){
            strlcpy(s_session_id, session_id->valuestring, sizeof(s_session_id));
        }
        s_state = XIAOZHI_STATE_CONNECTED;
        ESP_LOGI(TAG, "hello handshake done, session_id: %s", s_session_id);
        if(s_state_cb){
            // 调用状态回调函数通知应用层
            s_state_cb(XIAOZHI_STATE_CONNECTED);
        }
    }else if(strcmp(type, "tts") == 0){
        /*语音合成状态(start/stop), M1阶段接喇叭播放时再处理*/
        cJSON *state_item = cJSON_GetObjectItem(root, "state");
        cJSON *text_item  = cJSON_GetObjectItem(root, "text");
        const char *st = (state_item && cJSON_IsString(state_item)) ? state_item->valuestring : "?";
        ESP_LOGI(TAG, "tts state: %s", st);
        /* 跟踪服务端播报状态: start~stop之间为播报中(句子合成间隙本地缓冲排空时也成立) */
        if(strcmp(st, "start") == 0){
            s_tts_active = true;
        }else if(strcmp(st, "stop") == 0){
            s_tts_active = false;
        }
        /* sentence_start 携带本句回复文本, 送给应用层显示 */
        if(s_text_cb && text_item && cJSON_IsString(text_item) && text_item->valuestring){
            if(strcmp(st, "sentence_start") == 0){
                s_text_cb("tts", text_item->valuestring);
            }
        }
    }else if(strcmp(type, "stt") == 0){
        /* 识别中间结果也送给应用层(可选, 用于显示"你说: xxx") */
        cJSON *text_item = cJSON_GetObjectItem(root, "text");
        const char *text = (text_item != NULL && cJSON_IsString(text_item)) ? text_item->valuestring : "?";
        ESP_LOGI(TAG, "stt: %s", text);
        if(s_text_cb){
            s_text_cb("stt", text);
        }
    }else if(strcmp(type, "llm") == 0){
        /* 大模型回复情绪等, M1阶段再处理 */
        ESP_LOGI(TAG, "llm msg: %s", text);
    }else if(strcmp(type, "mcp") == 0){
        cJSON *payload_obj = cJSON_GetObjectItem(root, "payload");
        if(payload_obj != NULL && cJSON_IsObject(payload_obj)){
            ESP_LOGI(TAG, "receive mcp payload");
            /* mcp_server 接口约定收 JSON 字符串, 把已解析的 payload 序列化后传入 */
            char *payload_str = cJSON_PrintUnformatted(payload_obj);
            if(payload_str != NULL){
                mcp_server_handle_payload(payload_str);
                cJSON_free(payload_str);
            }else{
                ESP_LOGE(TAG, "mcp payload stringify failed");
            }
        }else{
            ESP_LOGE(TAG, "mcp msg missing payload or payload not object");
        }
    }else if(strcmp(type, "goodbye") == 0){
        /* 服务器主动结束会话: 丢弃session_id, 下次连接重新申请 */
        ESP_LOGI(TAG, "server said goodbye");
        s_session_id[0] = '\0';
        s_state = XIAOZHI_STATE_DISCONNECTED;
    }else{
        ESP_LOGW(TAG, "unknown msg: %s", text);
    }

    /*4. 释放资源 */
    cJSON_Delete(root);
    free(text);
}

/**
 * @brief 初始化小智
 * @param state_cb 状态回调函数
 * @param audio_cb 音频回调函数
 * @return ESP_OK 成功 ESP_FAIL 失败
 */
esp_err_t xiaozhi_init(
    p_xiaozhi_state_callback state_cb, 
    p_xiaozhi_audio_callback audio_cb, 
    p_xiaozhi_text_callback text_cb)
{
    /*1. 防止重复初始化 */
    if(s_initialized){
        ESP_LOGI(TAG, "xiaozhi already initialized");
        return ESP_ERR_INVALID_STATE;
    }

    /*2. 保存应用回调函数 */
    s_state_cb = state_cb;                  // 状态回调函数
    s_audio_cb = audio_cb;                  // 音频回调函数
    s_text_cb  = text_cb;                   // 文本回调函数
    
    /*3. 用WIFI MAC生成设备标识(读eFuse, 不依赖wifi是否已连接)*/
    //按服务端_extract_device_id()的取法拼到URL查询参数: ?device_id=xxx
    uint8_t mac[6];
    esp_read_mac(mac, ESP_MAC_WIFI_STA);
    char device_id[13];
    snprintf(device_id, sizeof(device_id), "%02x%02x%02x%02x%02x%02x", 
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    char uri[192];
    snprintf(uri, sizeof(uri), "%s?device_id=%s", XIAOZHI_WS_SERVER, device_id);
    
    /*4. 初始化websocket客户端, 连接/数据事件转到上面的两个handler处理 */
    esp_err_t ret = websocket_client_init(uri, ws_state_handler, ws_data_handler);
    if(ret != ESP_OK){
        ESP_LOGE(TAG, "websocket_client_init failed, ret=%d", ret);
        return ret;
    }
    
    mcp_server_init();    /* ★ 注册工具表 */

    /*5. 初始化完成 */
    s_initialized = true;
    ESP_LOGI(TAG, "xiaozhi init ok, device_id: %s, server: %s", device_id, uri);
    return ESP_OK;
}

/**
 * @brief 启动小智
 * @return ESP_OK 成功 ESP_FAIL 失败
 */
esp_err_t xiaozhi_start(void)
{
    if(!s_initialized){
        ESP_LOGE(TAG, "xiaozhi not initialized, please init first");
        return ESP_ERR_INVALID_STATE;
    }
    
    /* 启动websocket, 发起连接*/
    return websocket_client_start();
}

/**
 * @brief 停止小智, 主动断开会话
 * @return ESP_OK 成功 ESP_FAIL 失败
 */
esp_err_t xiaozhi_stop(void)
{
    if(!s_initialized){
        ESP_LOGE(TAG, "xiaozhi not initialized, please init first");
        return ESP_ERR_INVALID_STATE;
    }
    s_state = XIAOZHI_STATE_DISCONNECTED;
    return websocket_client_stop();
}

/**
 * @brief 查询会话是否就绪(连接且hello握手完成)
 */
bool xiaozhi_is_session_ready(void)
{
    /* 双重校验: hello握手完成 且 websocket底层真实在线
     * (库内状态与事件标志会脱同步: 服务端被杀后底层已断, 事件却没及时更新) */
    return s_state == XIAOZHI_STATE_CONNECTED && websocket_client_is_connected();
}

/**
 * @brief 查询服务端是否正在播报TTS(收到tts start到tts stop之间)
 * @return true 播报中(句子合成间隙也返回true) false 空闲
 * @note 供应用层打断判断: 只看本地音频缓冲会在句子间隙误判为空闲而漏发abort
 */
bool xiaozhi_is_tts_active(void)
{
    return s_tts_active;
}

/**
 * @brief 获取会话ID
 */
const char *xiaozhi_get_session_id(void)
{
    return s_session_id;
}

/**
 * @brief 发送音频数据(二进制帧)
 */
esp_err_t xiaozhi_send_audio(const uint8_t *data, int len)
{
    //TODO: 检查会话是否就绪
    if(!xiaozhi_is_session_ready()){
        ESP_LOGE(TAG, "xiaozhi not ready, please wait");
        return ESP_ERR_INVALID_STATE;
    }
    return websocket_client_send_binary(data, len);
}

/**
 * @brief 发送监听状态消息
 * @param state listen/stop
 */
esp_err_t xiaozhi_send_listen_state(const char *state)
{
    if(state == NULL){
        return ESP_ERR_INVALID_ARG;
    }
    if(!xiaozhi_is_session_ready()){
        ESP_LOGE(TAG, "xiaozhi not ready, please wait");
        return ESP_ERR_INVALID_STATE;
    }
    char payload[64];
    snprintf(payload, sizeof(payload), "{\"type\":\"listen\",\"state\":\"%s\"}", state);
    return websocket_client_send_text(payload, -1);
}

/**
 * @brief 发送打断消息
 * @return ESP_OK 成功 ESP_FAIL 失败
 */
esp_err_t xiaozhi_send_abort(void)
{
    if(!xiaozhi_is_session_ready()){
        ESP_LOGE(TAG, "xiaozhi not ready, please wait");
        return ESP_ERR_INVALID_STATE;
    }
    return websocket_client_send_text("{\"type\":\"abort\"}", -1);
}

/**
 * @brief 反初始化小智, 释放所有资源
 */
void xiaozhi_deinit(void)
{
    if (!s_initialized)
    {
        return;
    }
    websocket_client_deinit();
    s_initialized = false;
    s_state = XIAOZHI_STATE_DISCONNECTED;
    s_session_id[0] = '\0';
    s_state_cb = NULL;
    s_audio_cb = NULL;
    s_text_cb = NULL;
    ESP_LOGI(TAG, "xiaozhi deinit ok");
}