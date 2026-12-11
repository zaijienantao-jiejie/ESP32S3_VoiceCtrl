"""core/mcp.py - 设备端 MCP 桥 (每连接一个实例)

角色: 服务端作为 MCP Client, 把 LLM 的工具调用翻译成 JSON-RPC 2.0,
经 websocket 的 {"type":"mcp","payload":{...}} 信封发给设备(板端 MCP Server),
并按请求 id 等待应答。

消息流向:
  服务端 → 板端:  {"type":"mcp","payload":{jsonrpc,id,method,params}}
  板端 → 服务端:  {"type":"mcp","payload":{jsonrpc,id,result/error}}
"""
import asyncio
import itertools
import json
import re
from utils.logger import get_logger

logger = get_logger("DeviceMCP")

CALL_TIMEOUT = 5.0   # 单次工具调用超时(秒), 覆盖板端执行 + 网络往返

# DeepSeek等严格API要求工具名匹配 ^[a-zA-Z0-9_-]+$, 点号等非法字符净化成下划线
_TOOL_NAME_ILLEGAL = re.compile(r'[^a-zA-Z0-9_-]')

class DeviceMCP:
    def __init__(self, websocket):
        self.websocket = websocket
        self._pending = {}                       # 请求id -> Future(等应答)
        self._id_gen = itertools.count(1)        # JSON-RPC 请求id生成器
        self._tools = None                       # 缓存的设备工具清单(tools/list 结果)
        self._initialized = False
        self._name_map = {}                      # 净化名 -> 设备原始工具名

    @property
    def available(self) -> bool:
        """设备 MCP 是否就绪(握手完成且拿到工具清单)"""
        return self._initialized and self._tools is not None

    # ---------- 底层: JSON-RPC 收发 ----------
    async def _send_rpc(self, payload: dict):
        # websockets 库的连接对象只有 .send(): 传 str 即文本帧, 传 bytes 即二进制帧
        await self.websocket.send(json.dumps({"type": "mcp", "payload": payload}))

    async def _request(self, method: str, params: dict = None,
                       timeout: float = CALL_TIMEOUT) -> dict:
        """发一个 JSON-RPC 请求并等待同 id 应答"""
        rid = next(self._id_gen)
        fut = asyncio.get_running_loop().create_future()
        self._pending[rid] = fut
        req = {"jsonrpc": "2.0", "id": rid, "method": method}
        if params is not None:
            req["params"] = params
        try:
            await self._send_rpc(req)
            return await asyncio.wait_for(fut, timeout)
        finally:
            self._pending.pop(rid, None)         # 超时/完成后清理挂起表

    def on_message(self, payload: dict):
        """connection.py 收到 type=="mcp" 时调入(应答在这里唤醒等待者)"""
        rid = payload.get("id")
        fut = self._pending.get(rid)
        if fut is not None and not fut.done():
            fut.set_result(payload)
        else:
            # 通知类消息或不认识的id, 记日志即可
            logger.info(f"mcp message (no pending): {payload.get('method', 'response')}")

    # ---------- 上层: MCP 语义 ----------
    async def initialize(self):
        """连接建立后调一次: initialize 握手 + 拉取工具清单并缓存"""
        try:
            resp = await self._request("initialize", {
                "protocolVersion": "2024-11-05",
                "capabilities": {},
                "clientInfo": {"name": "xiaozhi-mini", "version": "0.2"},
            })
            if resp.get("error"):
                logger.warning(f"mcp initialize 被拒: {resp['error']}")
                return
            # 注: 完整 MCP 规范这里还应发 notifications/initialized 通知,
            #     板端 v1 未处理该通知, 两端都是我们的代码, 省略不影响
            resp = await self._request("tools/list")
            self._tools = (resp.get("result") or {}).get("tools") or []
            self._initialized = True
            logger.info(f"mcp ready, 设备工具: {[t.get('name') for t in self._tools]}")
        except Exception as e:
            logger.warning(f"mcp 初始化失败(设备可能不支持): {e}")

    def get_openai_tools(self) -> list:
        """把设备工具定义转成 OpenAI function-calling 的 tools 格式

        注: 在设备原始描述后追加服务端约束 —— 防止 LLM 凭对话记忆跳过工具
        直接"脑补"操作结果(实测千问会在多轮对话后出现这种行为)"""
        if not self.available:
            return []
        self._name_map = {}                      # 每次重建映射
        out = []
        for t in self._tools:
            raw_name = t.get("name", "")
            safe_name = _TOOL_NAME_ILLEGAL.sub('_', raw_name)   # self.led_control -> self_led_control
            self._name_map[safe_name] = raw_name
            out.append({
                "type": "function",
                "function": {
                    "name": safe_name,
                    "description": (t.get("description", "") +
                                    " [注意: 每次执行该操作都必须实际调用本工具,"
                                    " 不允许不调用工具而直接回复操作结果]"),
                    "parameters": t.get("inputSchema") or {"type": "object", "properties": {}},
                },
            })
        return out

    async def call_tool(self, name: str, arguments: dict) -> str:
        """执行设备工具, 返回给 LLM 看的文本结果"""
        # LLM 用的是净化名(self_led_control), 发给设备前映射回原始名(self.led_control)
        name = self._name_map.get(name, name)
        try:
            resp = await self._request("tools/call",
                                       {"name": name, "arguments": arguments})
        except asyncio.TimeoutError:
            return f"工具 {name} 执行超时({CALL_TIMEOUT}s)"

        if resp.get("error"):
            return f"工具 {name} 执行失败: {resp['error'].get('message', 'unknown')}"

        result = resp.get("result") or {}
        content = result.get("content") or []
        texts = [c.get("text", "") for c in content
                 if isinstance(c, dict) and c.get("type") == "text"]
        text = "\n".join(t for t in texts if t)
        if result.get("isError"):
            return f"执行出错: {text or 'unknown error'}"   # 板端工具级错误(isError=true)
        return text or "执行完成"
