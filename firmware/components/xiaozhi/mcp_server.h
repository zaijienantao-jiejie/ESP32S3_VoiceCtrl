/**
 * @file mcp_server.h
 * @brief 板端 MCP (Model Context Protocol) Server
 *
 * 角色：板端作为 MCP Server，向 LLM 暴露设备操作工具。
 * 协议：JSON-RPC 2.0，封装在 xiaozhi websocket 的 type:"mcp" 信封里。
 *
 * 对外接口：
 *   mcp_server_init()           —— 注册工具表（启动时调一次）
 *   mcp_server_handle_payload()  —— 收到 {"type":"mcp","payload":{...}} 时调入
 *
 * 消息流向：
 *   服务端 → 板端:  {"type":"mcp","payload":{jsonrpc,id,method,params}}
 *   板端 → 服务端:  {"type":"mcp","payload":{jsonrpc,id,result/error}}
 */
#ifndef MCP_SERVER_H
#define MCP_SERVER_H

#include <stddef.h>
#include <stdbool.h>

/**
 * @brief 初始化 MCP server，注册所有内置工具。
 *        在 xiaozhi 会话启动前调用一次即可。
 */
void mcp_server_init(void);

/**
 * @brief 处理一条来自服务端的 MCP payload（已解出 payload 字段的 JSON 字符串）。
 *
 * 调用上下文：websocket 接收任务。工具执行必须是毫秒级非阻塞操作。
 * 本函数内部完成 JSON-RPC 解析、分发、执行、组装应答并通过 websocket 发出。
 *
 * @param payload_json  payload 对象的 JSON 字符串（以 '{' 开头，以 '}' 结尾）
 */
void mcp_server_handle_payload(const char *payload_json);

/**
 * @brief 查询设备是否已在 hello 中声明了 mcp 特性。
 *        当前固定返回 true（v1 全部启用），预留以便后续动态开关。
 */
bool mcp_server_is_enabled(void);

#endif /* MCP_SERVER_H */
