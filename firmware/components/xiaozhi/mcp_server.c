/**
 * @file mcp_server.c
 * @brief 板端 MCP (Model Context Protocol) Server 实现
 *
 * === 整体架构 ===
 *
 *  ┌─────────────────────────────────────────────────────────────┐
 *  │  websocket 收到 {"type":"mcp","payload":{...}}              │
 *  │       │                                                    │
 *  │       ▼                                                    │
 *  │  xiaozhi_handle_text() 路由                                 │
 *  │       │ type=="mcp"                                        │
 *  │       ▼                                                    │
 *  │  mcp_server_handle_payload(payload_json)                   │
 *  │       │                                                    │
 *  │       ├── cJSON_Parse(payload)                              │
 *  │       ├── 根据 method 分发:                                 │
 *  │       │     "initialize"  → 回 capabilities                 │
 *  │       │     "tools/list"  → 遍历工具表, 生成 JSON schema    │
 *  │       │     "tools/call"  → 查工具表, 调 handler, 包结果    │
 *  │       │                                                    │
 *  │       └── 组装 {"type":"mcp","payload":{...}} → websocket  │
 *  └─────────────────────────────────────────────────────────────┘
 *
 * === JSON-RPC 2.0 三个核心方法 ===
 *
 *  1) initialize
 *     请求: {"jsonrpc":"2.0","id":1,"method":"initialize",
 *            "params":{"protocolVersion":"2024-11-05","clientInfo":{...}}}
 *     应答: {"jsonrpc":"2.0","id":1,"result":{
 *              "protocolVersion":"2024-11-05",
 *              "capabilities":{"tools":{}},
 *              "serverInfo":{"name":"xiaozhi-esp32","version":"0.2"}
 *            }}
 *
 *  2) tools/list
 *     请求: {"jsonrpc":"2.0","id":2,"method":"tools/list"}
 *     应答: {"jsonrpc":"2.0","id":2,"result":{
 *              "tools":[{"name":"self.led_control",
 *                        "description":"...",
 *                        "inputSchema":{"type":"object","properties":{...},
 *                                       "required":[...]}}, ...]
 *            }}
 *
 *  3) tools/call
 *     请求: {"jsonrpc":"2.0","id":3,"method":"tools/call",
 *            "params":{"name":"self.led_control","arguments":{"power":"on"}}}
 *     应答: {"jsonrpc":"2.0","id":3,"result":{
 *              "content":[{"type":"text","text":"LED turned on"}]
 *            }}
 *     或错误: {"jsonrpc":"2.0","id":3,"error":{"code":-32000,"message":"..."}}
 *
 * === 设计约束 ===
 *  - 工具 handler 跑在 websocket 任务上下文, 禁止阻塞 >10ms 的操作
 *  - 应答 JSON 通过 cJSON 构建后整体发送, 单帧 < 2KB
 *  - 所有字符串字面量用静态常量, 避免堆碎片
 */

#include "mcp_server.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"          /* esp_timer_get_time() for uptime */

/* ---- 你项目里的现有模块: 按需调整 include 路径 ---- */
#include "websocket_client.h"   /* websocket_client_send_text() */
#include "led.h"                /* LED_ON / LED_OFF / led_breath */

static const char *TAG = "mcp_server";

/* ============================================================
 *  工具表定义
 * ============================================================ */

/** 工具 handler 返回码 */
typedef enum {
    MCP_TOOL_OK = 0,
    MCP_TOOL_ERR_PARAM,    /* 参数错误 */
    MCP_TOOL_ERR_EXEC,     /* 执行失败 */
} mcp_tool_ret_t;

/**
 * @brief 工具 handler 函数原型
 * @param args  cJSON 对象, 即 tools/call 的 params.arguments
 * @param out_msg  输出: 执行结果文本(写入 caller 提供的缓冲区)
 * @param out_sz   输出缓冲区大小
 * @return MCP_TOOL_OK 或错误码
 */
typedef mcp_tool_ret_t (*mcp_tool_handler_t)(const cJSON *args,
                                             char *out_msg, size_t out_sz);

/** 工具表项 */
typedef struct {
    const char *name;           /* 工具名, 如 "self.led_control" */
    const char *description;    /* 给 LLM 看的描述 */
    const char *input_schema;   /* JSON Schema 字符串(静态) */
    mcp_tool_handler_t handler;  /* 执行函数 */
} mcp_tool_t;

/* ---- 前向声明各工具 handler ---- */
static mcp_tool_ret_t tool_led_control(const cJSON *args,
                                       char *out_msg, size_t out_sz);
static mcp_tool_ret_t tool_get_device_status(const cJSON *args,
                                             char *out_msg, size_t out_sz);

/* ============================================================
 *  v1 工具注册表
 *  新增工具: 在下面加一行 + 实现 handler + 加 input_schema 字符串
 * ============================================================ */
static const mcp_tool_t s_tool_table[] = {
    {
        .name = "self.led_control",
        .description = "控制板载蓝色LED灯。power参数可选: on(常亮), off(熄灭), breath(呼吸闪烁)",
        /*
         * inputSchema 等价于:
         * {
         *   "type": "object",
         *   "properties": {
         *     "power": {"type":"string", "enum":["on","off","breath"],
         *               "description":"LED状态: on=亮 off=灭 breath=呼吸"}
         *   },
         *   "required": ["power"]
         * }
         */
        .input_schema =
            "{\"type\":\"object\",\"properties\":{"
            "\"power\":{\"type\":\"string\",\"enum\":[\"on\",\"off\",\"breath\"],"
            "\"description\":\"LED状态: on=常亮 off=熄灭 breath=呼吸闪烁\"}},"
            "\"required\":[\"power\"]}",
        .handler = tool_led_control,
    },
    {
        .name = "self.get_device_status",
        .description = "查询设备当前运行状态: 已运行时长、LED灯状态",
        /*
         * inputSchema: 无参数
         * {"type":"object","properties":{}}
         */
        .input_schema = "{\"type\":\"object\",\"properties\":{}}",
        .handler = tool_get_device_status,
    },
};

#define MCP_TOOL_COUNT  (sizeof(s_tool_table) / sizeof(s_tool_table[0]))

/* ============================================================
 *  工具 handler 实现
 * ============================================================ */

/**
 * tool: self.led_control
 * 参数: {"power": "on" | "off" | "breath"}
 */
static mcp_tool_ret_t tool_led_control(const cJSON *args,
                                       char *out_msg, size_t out_sz)
{
    /* 从 arguments 里取 "power" 字段 */
    const cJSON *power = cJSON_GetObjectItemCaseSensitive(args, "power");
    if (!cJSON_IsString(power) || power->valuestring == NULL) {
        snprintf(out_msg, out_sz, "missing or invalid 'power' parameter");
        return MCP_TOOL_ERR_PARAM;
    }

    const char *p = power->valuestring;

    /*
     * 映射到你 led.h 里的函数。
     * 如果你的实际函数名/签名不同, 改这里:
     *   - LED_ON()  / LED_OFF()  → 假设是无参宏或函数
     *   - led_breath(bool enable) → 假设 true=开始呼吸, false=停止
     */
    if (strcmp(p, "on") == 0) {
        ESP_LOGI(TAG, "准备开灯......");
        led_set(true);      /* 常亮: 引脚归LEDC管, 必须走占空比(100%) */
        snprintf(out_msg, out_sz, "LED is now ON (solid)");
    } else if (strcmp(p, "off") == 0) {
        ESP_LOGI(TAG, "准备关灯.....");
        led_set(false);     /* 熄灭: 0%占空比 */
        snprintf(out_msg, out_sz, "LED is now OFF");
    } else if (strcmp(p, "breath") == 0) {
        led_breath(true);
        snprintf(out_msg, out_sz, "LED breathing animation started");
    } else {
        snprintf(out_msg, out_sz,
                 "invalid power value '%s', expected on/off/breath", p);
        return MCP_TOOL_ERR_PARAM;
    }
    return MCP_TOOL_OK;
}

/**
 * tool: self.get_device_status
 * 无参数。返回运行时长(秒)和 LED 状态。
 */
static mcp_tool_ret_t tool_get_device_status(const cJSON *args,
                                             char *out_msg, size_t out_sz)
{
    (void)args;  /* 无参数 */

    /*
     * 运行时长: 用 esp_timer_get_time() 获取上电后的微秒数
     * 需要 #include "esp_timer.h" —— 下面统一在文件顶部加, 这里先算好秒数
     */
    int64_t now_us = esp_timer_get_time();
    int64_t up_s   = now_us / 1000000;
    int64_t up_min = up_s / 60;
    int64_t up_h   = up_min / 60;

    /*
     * LED 状态: 如果 led.c 里有 led_is_on() 之类的查询函数就调,
     * 没有的话这里只能返回"未知"。v1 简化: 直接返回运行时长。
     * TODO: 后续在 led.c 加一个 led_get_state() 返回枚举。
     */
    snprintf(out_msg, out_sz,
             "device uptime: %lldh %lldm %llds; LED state: query not available",
             (long long)up_h, (long long)(up_min % 60), (long long)(up_s % 60));
    return MCP_TOOL_OK;
}

/* ============================================================
 *  JSON-RPC 应答构建 & 发送
 * ============================================================ */

/**
 * @brief 把一个 result 对象包装成 MCP 信封, 发出去。
 *
 * 发出格式:
 *   {"type":"mcp","payload":{"jsonrpc":"2.0","id":<id>,"result":<result>}}
 */
static void send_result(int id, cJSON *result)
{
    /* 外层信封: {"type":"mcp","payload":{...}} */
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "mcp");

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "jsonrpc", "2.0");
    cJSON_AddNumberToObject(payload, "id", id);
    cJSON_AddItemToObject(payload, "result", result);  /* 转移所有权 */

    cJSON_AddItemToObject(root, "payload", payload);

    char *str = cJSON_PrintUnformatted(root);
    if (str) {
        ESP_LOGI(TAG, "→ MCP reply: %s", str);
        websocket_client_send_text(str, strlen(str));
        free(str);
    }
    cJSON_Delete(root);
}

/**
 * @brief 发送 JSON-RPC 错误应答。
 *
 * 格式:
 *   {"type":"mcp","payload":{"jsonrpc":"2.0","id":<id>,
 *     "error":{"code":<code>,"message":"<msg>"}}}
 */
static void send_error(int id, int code, const char *message)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "type", "mcp");

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddStringToObject(payload, "jsonrpc", "2.0");
    cJSON_AddNumberToObject(payload, "id", id);

    cJSON *err = cJSON_CreateObject();
    cJSON_AddNumberToObject(err, "code", code);
    cJSON_AddStringToObject(err, "message", message ? message : "unknown error");
    cJSON_AddItemToObject(payload, "error", err);

    cJSON_AddItemToObject(root, "payload", payload);

    char *str = cJSON_PrintUnformatted(root);
    if (str) {
        ESP_LOGW(TAG, "→ MCP error: %s", str);
        websocket_client_send_text(str, strlen(str));
        free(str);
    }
    cJSON_Delete(root);
}

/* ============================================================
 *  JSON-RPC 方法分发
 * ============================================================ */

/**
 * method: initialize
 * 返回 server capabilities
 */
static void handle_initialize(int id, const cJSON *params)
{
    (void)params;

    cJSON *result = cJSON_CreateObject();
    cJSON_AddStringToObject(result, "protocolVersion", "2024-11-05");

    /* capabilities: 声明我们支持 tools */
    cJSON *caps = cJSON_CreateObject();
    cJSON *tools = cJSON_CreateObject();
    cJSON_AddItemToObject(caps, "tools", tools);
    cJSON_AddItemToObject(result, "capabilities", caps);

    /* serverInfo */
    cJSON *info = cJSON_CreateObject();
    cJSON_AddStringToObject(info, "name", "xiaozhi-esp32");
    cJSON_AddStringToObject(info, "version", "0.2");
    cJSON_AddItemToObject(result, "serverInfo", info);

    send_result(id, result);
}

/**
 * method: tools/list
 * 遍历 s_tool_table, 生成 tools 数组
 */
static void handle_tools_list(int id, const cJSON *params)
{
    (void)params;

    cJSON *result = cJSON_CreateObject();
    cJSON *tools_arr = cJSON_CreateArray();

    for (size_t i = 0; i < MCP_TOOL_COUNT; i++) {
        const mcp_tool_t *t = &s_tool_table[i];

        cJSON *tool_obj = cJSON_CreateObject();
        cJSON_AddStringToObject(tool_obj, "name", t->name);
        cJSON_AddStringToObject(tool_obj, "description", t->description);

        /* input_schema 是预拼好的 JSON 字符串, 用 cJSON_Parse 转成对象 */
        cJSON *schema = cJSON_Parse(t->input_schema);
        if (schema) {
            cJSON_AddItemToObject(tool_obj, "inputSchema", schema);
        } else {
            /* schema 解析失败兜底: 空 object */
            cJSON_AddItemToObject(tool_obj, "inputSchema",
                                  cJSON_CreateObject());
        }

        cJSON_AddItemToArray(tools_arr, tool_obj);
    }

    cJSON_AddItemToObject(result, "tools", tools_arr);
    send_result(id, result);
}

/**
 * method: tools/call
 * params: {"name":"...", "arguments":{...}}
 */
static void handle_tools_call(int id, const cJSON *params)
{
    if (!cJSON_IsObject(params)) {
        send_error(id, -32602, "invalid params: expected object");
        return;
    }

    const cJSON *name = cJSON_GetObjectItemCaseSensitive(params, "name");
    const cJSON *args = cJSON_GetObjectItemCaseSensitive(params, "arguments");

    if (!cJSON_IsString(name) || name->valuestring == NULL) {
        send_error(id, -32602, "missing 'name' in params");
        return;
    }

    /* 在工具表里查找 */
    const mcp_tool_t *found = NULL;
    for (size_t i = 0; i < MCP_TOOL_COUNT; i++) {
        if (strcmp(s_tool_table[i].name, name->valuestring) == 0) {
            found = &s_tool_table[i];
            break;
        }
    }
    if (!found) {
        send_error(id, -32601, "method not found: unknown tool name");
        return;
    }

    /* arguments 可能缺省(无参工具), 传空对象 */
    const cJSON *call_args = cJSON_IsObject(args) ? args : cJSON_CreateObject();
    bool args_created_here = !cJSON_IsObject(args);

    /* 执行 handler */
    char msg[256];
    msg[0] = '\0';
    mcp_tool_ret_t rc = found->handler(call_args, msg, sizeof(msg));

    if (args_created_here) {
        cJSON_Delete((cJSON *)call_args);
    }

    /* 组装结果:
     * result: {
     *   "content": [{"type":"text","text":"<msg>"}],
     *   "isError": false/true
     * }
     */
    cJSON *result = cJSON_CreateObject();
    cJSON *content_arr = cJSON_CreateArray();
    cJSON *item = cJSON_CreateObject();
    cJSON_AddStringToObject(item, "type", "text");
    cJSON_AddStringToObject(item, "text", msg);
    cJSON_AddItemToArray(content_arr, item);
    cJSON_AddItemToObject(result, "content", content_arr);
    cJSON_AddBoolToObject(result, "isError", (rc != MCP_TOOL_OK));

    send_result(id, result);
}

/* ============================================================
 *  对外接口
 * ============================================================ */
void mcp_server_init(void)
{
    ESP_LOGI(TAG, "MCP server initialized, %d tools registered",
             (int)MCP_TOOL_COUNT);
    for (size_t i = 0; i < MCP_TOOL_COUNT; i++) {
        ESP_LOGI(TAG, "  tool[%d]: %s", (int)i, s_tool_table[i].name);
    }
}

bool mcp_server_is_enabled(void)
{
    return true;  /* v1 恒启用 */
}

void mcp_server_handle_payload(const char *payload_json)
{
    if (!payload_json) return;

    /* 解析整个 payload */
    cJSON *payload = cJSON_Parse(payload_json);
    if (!payload) {
        ESP_LOGE(TAG, "failed to parse payload: %s", payload_json);
        return;
    }

    /* 取 jsonrpc 版本(目前不校验, 预留) */
    /* const cJSON *jrpc = cJSON_GetObjectItemCaseSensitive(payload, "jsonrpc"); */

    /* 取 id —— 应答必须带回同一个 id */
    const cJSON *id_item = cJSON_GetObjectItemCaseSensitive(payload, "id");
    int id = 0;
    if (cJSON_IsNumber(id_item)) {
        id = id_item->valueint;
    } else if (cJSON_IsString(id_item)) {
        /* id 也可能是字符串, 简单起见用 atoi */
        id = atoi(id_item->valuestring);
    }

    /* 取 method */
    const cJSON *method = cJSON_GetObjectItemCaseSensitive(payload, "method");
    const cJSON *params = cJSON_GetObjectItemCaseSensitive(payload, "params");

    if (!cJSON_IsString(method) || method->valuestring == NULL) {
        send_error(id, -32600, "invalid request: missing 'method'");
        cJSON_Delete(payload);
        return;
    }

    ESP_LOGI(TAG, "← MCP request: id=%d method=%s", id, method->valuestring);

    /* 方法分发 */
    if (strcmp(method->valuestring, "initialize") == 0) {
        handle_initialize(id, params);
    } else if (strcmp(method->valuestring, "tools/list") == 0) {
        handle_tools_list(id, params);
    } else if (strcmp(method->valuestring, "tools/call") == 0) {
        handle_tools_call(id, params);
    } else {
        ESP_LOGW(TAG, "unknown method: %s", method->valuestring);
        send_error(id, -32601, "method not found");
    }

    cJSON_Delete(payload);
}
