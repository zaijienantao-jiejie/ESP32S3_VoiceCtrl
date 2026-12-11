#include "wifi_manager.h"
#include <stdio.h>
#include <string.h>
#include "esp_event.h"
#include "esp_wifi.h"
#include "esp_netif.h"
#include "esp_log.h"
// #include "ip_addr.h"

static const char *TAG = "WIFI";
// 重连次数
#define MAX_CONNECT_RETRY 6        //wifi断开后最大自动重连次数，超过次数后停止重连

static int sta_connect_count = 0;   // wifi重连计数器, 记录当前重试次数
static p_wifi_state_callback wifi_state_cb = NULL; // wifi状态回调函数指针, 上层注册用于接收联网/断网事件
static bool is_sta_connected = false; // 联网状态标志位，true:已联网, false:未联网
static char s_ssid[32] = {0};        // 当前连接的wifi名称
static char s_password[64] = {0};    // 当前连接的wifi密码

/**
 * @brief WiFi系统事件回调处理函数
 * @param arg       用户自定义参数，本工程未使用，传NULL
 * @param event_base 事件基础类型：WIFI_EVENT / IP_EVENT
 * @param event_id  事件ID，区分具体事件
 * @param event_data事件携带的数据结构体指针
 * @note 该函数运行在esp_event系统任务，回调内不要执行阻塞、延时、长时间运算
 */
static void wifi_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    /*1. wifi底层相关事件 */
    if(event_base == WIFI_EVENT){
        switch(event_id){
            case WIFI_EVENT_STA_START: // STA模式启动
                // STA模式启动后，会自动连接上次连接的wifi
                wifi_mode_t wifi_mode;
                esp_wifi_get_mode(&wifi_mode);
                if (wifi_mode == WIFI_MODE_STA){
                    ESP_LOGI(TAG, "STA interface ready, wait for wifi_manager_connect to start connect");
                    // esp_wifi_connect();         // 发起wifi接入点连接请求，这里不主动发起，由系统自动发起
                }
                break;
            case WIFI_EVENT_STA_CONNECTED: // STA模式连接成功
                //wifi链路层关联成功（仅代表和路由器完成握手，还没有拿到ip, 不算真正联网）
                ESP_LOGI(TAG, "WiFi associated to AP");
                break;
            case WIFI_EVENT_STA_DISCONNECTED: // STA模式断开连接
                // WiFi断开事件：密码错误、路由器断电、信号丢失都会触发
                // 防止重复上报断开回调：只有当前标记为已连接状态，才通知上层断开
                if (is_sta_connected){
                    if(wifi_state_cb!= NULL){
                        wifi_state_cb(WIFI_STATE_DISCONNECTED);
                    }
                    is_sta_connected = false;
                }
                ESP_LOGI(TAG, "Disconnected from SSID: %s", s_ssid);
                // 判断是否还允许重试
                if (sta_connect_count < MAX_CONNECT_RETRY){
                    wifi_mode_t wifi_mode;
                    esp_wifi_get_mode(&wifi_mode);
                    if (wifi_mode == WIFI_MODE_STA){
                        ESP_LOGI(TAG, "Retry connect, count=%d", sta_connect_count+1);
                        esp_wifi_connect();         // 发起wifi接入点连接请求
                    }
                    sta_connect_count++;            // 重连计数器+1
                }else{
                   // 达到最大重试次数，停止自动重连
                    ESP_LOGW(TAG,"Reach max retry %d, stop retry", MAX_CONNECT_RETRY);
                }
                break;
            default:
                break;
        }
    }
    /*2. IP事件 */
    if(event_base == IP_EVENT){
        switch(event_id){
            case IP_EVENT_STA_GOT_IP: // 获取到IP
                // 获取到IP后，表示已联网
                ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
                ESP_LOGI(TAG, "Connected to SSID: %s", s_ssid);
                ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
                is_sta_connected = true;
                sta_connect_count = 0; // 联网成功, 重置重连计数器
                if(wifi_state_cb!= NULL){
                    wifi_state_cb(WIFI_STATE_CONNECTED);        // 通知上层联网成功
                }
                break;
            default:
                break;
        }    
    }
}

/**
 * 初始化wifi, 默认进入STA模式
 * @param func 上层状态回调函数指针，不需要回调可以传入NULL
 * @return 成功/失败 esp_err_t ESP_OK成功，其他值为错误码
 * @note 【重要】上电**仅调用一次**，内部初始化tcpip协议栈、事件循环、wifi驱动；禁止多次调用
 */
void wifi_manager_init(p_wifi_state_callback func)
{
    ESP_ERROR_CHECK(esp_netif_init());                  // 用于初始化tcpip协议栈
    ESP_ERROR_CHECK(esp_event_loop_create_default());   // 用于创建事件循环
    esp_netif_create_default_wifi_sta();                // 使用默认配置创建STA对象

    // 初始化wifi
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();    // 加载wifi默认初始化参数
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));                   // 初始化wifi

    // 注册事件
    //1. wifi连接事件
    ESP_ERROR_CHECK(esp_event_handler_register(
                    WIFI_EVENT, 
                    ESP_EVENT_ANY_ID, 
                    &wifi_event_handler, 
                    NULL
    ));
    //2. 获取ip事件
    ESP_ERROR_CHECK(esp_event_handler_register(
                    IP_EVENT,
                    IP_EVENT_STA_GOT_IP,
                    &wifi_event_handler,
                    NULL
    ));

    // 回调函数
    wifi_state_cb = func;
    
    // 启动wifi
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));         // 设置wifi模式为STA
    ESP_ERROR_CHECK(esp_wifi_start());                         // 启动wifi
}

/**
 * 连接wifi
 * @param ssid wifi名称
 * @param password wifi密码
 * @return 成功/失败
 */
esp_err_t wifi_manager_connect(const char *ssid, const char *password)
{
    /*1. 参数合法性检查: 空值校验*/
    if(ssid == NULL || password == NULL){
        ESP_LOGE(TAG, "ssid or password is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    /*2. 保存当前wifi账号信息, 用于日志打印*/
    strncpy(s_ssid, ssid, sizeof(s_ssid)-1);
    strncpy(s_password, password, sizeof(s_password)-1);
    /*3. 切换wifi时, 重置重连计数器*/
    sta_connect_count = 0;
    /*4. wifi STA配置结构体*/
    wifi_config_t wifi_config = {
        .sta = {
            .threshold.authmode = WIFI_AUTH_WPA2_PSK,       // 最低允许的加密方式WPA2_PSK
            .pmf_cfg = {
                .capable = true,                            // 启用PMF保护管理帧, 兼容WPA3路由器
                .required = false                           // 不强制要求AP必须支持PMF,保持WPA2兼容
            }
        },
    };
    /*5. 将ssid,密码拷贝到wifi配置结构体*/
    snprintf((char *)wifi_config.sta.ssid, sizeof(wifi_config.sta.ssid), "%s", ssid);
    snprintf((char *)wifi_config.sta.password, sizeof(wifi_config.sta.password), "%s", password);
    /*6. 先断开当前已有连接*/
    ESP_ERROR_CHECK(esp_wifi_disconnect());
    /*7. 获取wifi模式*/
    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    /*8. 检查当前wifi模式*/
    if(mode != WIFI_MODE_STA){
        //当前不是STA模式: 停止wifi，切换到STA模式, 写入配置, 启动wifi
        ESP_ERROR_CHECK(esp_wifi_stop());
        ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK(esp_wifi_set_config(ESP_IF_WIFI_STA, &wifi_config));
        ESP_ERROR_CHECK(esp_wifi_start());
    }else{
        //当前是STA模式: 直接更新配置, 发起连接, 无需stop/start wifi
        ESP_ERROR_CHECK(esp_wifi_set_config(ESP_IF_WIFI_STA, &wifi_config));
        ESP_ERROR_CHECK(esp_wifi_connect());
    }
    return ESP_OK;
}

/**
 * @brief 查询wifi连接状态
 * @return 连接状态， true: 已获取IP，联网成功，false: 未获取IP，联网失败
 */
bool wifi_manager_is_connected(void)
{
    return is_sta_connected;
}

/**
 * @brief wifi组件反初始化，释放所有资源
 * @note 一般产品很少调用，测试/需要关闭wifi省电场景使用；调用后需要重新wifi_manager_init才能再次使用wifi
 */
void wifi_manager_deinit(void)
{
    /*1. 注销事件回调函数, 防止deinit后收到事件触发野指针*/
    esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler);
    esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler);
    /*2. 停止wifi*/
    esp_wifi_stop();
    esp_wifi_deinit();
    /*3. 重置标志位*/
    is_sta_connected = false;
    sta_connect_count = 0;
    wifi_state_cb = NULL;
    memset(s_ssid, 0, sizeof(s_ssid));
    memset(s_password, 0, sizeof(s_password));
    ESP_LOGI(TAG, "wifi deinit success");
}
