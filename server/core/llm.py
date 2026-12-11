"""core/llm.py - 大模型对话(LLM)
文本 -> chat completion -> 回复(支持流式)
"""
import json
import sys
sys.path.append(r"F:\project\ESP32\esp32-project-development\esp32_xiaozhi_v0.2\xiaozhi_mini")
from typing import AsyncIterator
from openai import AsyncOpenAI
from config import config
from utils.logger import get_logger

logger = get_logger("LLM")


class LLM:
    def __init__(self):
        self.client = AsyncOpenAI(
            api_key=config.llm_api_key,
            base_url=config.llm_base_url,
        )
        self.model = config.llm_model
        self.system_prompt = config.llm_system_prompt
        # 简单的多轮对话历史(按连接隔离, ConnectionHandler 每连接一个 LLM 实例)
        self._history: list[dict] = []

    async def chat(self, user_text: str) -> str:
        """非流式: 一次性返回完整回复。维护对话历史。"""
        if not user_text:
            return ""

        self._history.append({"role": "user", "content": user_text})
        messages = [{"role": "system", "content": self.system_prompt}] + self._history
        try:
            resp = await self.client.chat.completions.create(
                model=self.model,
                messages=messages,
            )
            reply = resp.choices[0].message.content.strip()
            self._history.append({"role": "assistant", "content": reply})
            logger.info(f"LLM 回复: {reply!r}")
            return reply
        except Exception as e:
            logger.exception(f"LLM 调用失败: {e}")
            if self._history and self._history[-1]["role"] == "user":
                self._history.pop()
            return ""

    async def chat_stream(self, user_text: str,
                          tools: list = None,
                          execute_tool=None,
                          force_tool: bool = False) -> AsyncIterator[str]:
        """流式对话(支持设备工具调用循环).

        - tools 为空时行为与旧版完全一致(纯文本流式).
        - 有 tools 时: LLM 若决定调工具 -> execute_tool(name,args) 执行 ->
          结果回填 messages -> 再问 LLM(最多 3 轮) -> 最终文本流式 yield.
        - force_tool=True: 第一轮加 tool_choice="required" 强制模型必须调工具
          (提示词约束是概率性的, 实测模型会概率性跳过工具直接"脑补"结果;
          该参数由调用方根据意图判断传入, 只加在第一轮, 后续轮靠工具结果自然收尾).
        - 对话历史只存最终文本回复, 工具交互过程不入历史(保持历史干净).
        """
        if not user_text:
            return

        # 防御: 上一轮被 abort 打断(任务取消)时, CancelledError 是 BaseException,
        # 下面 except Exception 的兜底回滚接不住, 历史里会残留一条没有配对回复的
        # user 消息 —— 下轮 LLM 看到"悬空提问"会补答(实测: 讲笑话被打断后再控灯,
        # 下轮回复里会再讲一个笑话)。取消传播/生成器关闭的时序不保证旧轮先完成
        # 回滚, 所以每轮开始先自愈, 保证进模型的对话历史永远成对
        if self._history and self._history[-1]["role"] == "user":
            logger.warning(f"移除上一轮未配对的 user 消息: {self._history[-1]['content']!r}")
            self._history.pop()

        self._history.append({"role": "user", "content": user_text})
        messages = [{"role": "system", "content": self.system_prompt}] + self._history

        MAX_TOOL_ROUNDS = 3
        try:
            for _round in range(MAX_TOOL_ROUNDS):
                collected = []
                tool_calls = {}          # index -> {id,name,arguments} (流式分片累积)
                kwargs = {
                    "model": self.model,
                    "messages": messages,
                    "stream": True,                 # 关键: 开流式
                    "stream_options": {"include_usage": False},
                    # 注意: 不要传 DeepSeek 专属的 extra_body={"thinking": ...},
                    # 千问不认这个参数, 会直接 400 报错.
                }
                if tools:
                    kwargs["tools"] = tools
                # 第一轮强制调工具(仅第一轮! 后续轮要靠纯文本收尾, 强制会死循环到轮数上限)
                if force_tool and tools and _round == 0:
                    kwargs["tool_choice"] = "required"
                try:
                    stream = await self.client.chat.completions.create(**kwargs)
                except Exception as e:
                    # 个别兼容端不支持 tool_choice="required"(400), 退回auto重试一次
                    if kwargs.get("tool_choice") and "400" in str(e):
                        logger.warning(f"tool_choice=required 不被支持, 退回auto: {e}")
                        kwargs.pop("tool_choice", None)
                        stream = await self.client.chat.completions.create(**kwargs)
                    else:
                        raise

                async for chunk in stream:
                    if not chunk.choices:
                        continue
                    delta = chunk.choices[0].delta
                    # DeepSeek/OpenAI 兼容: content 可能为 None(首个 chunk 通常只有 role)
                    piece = getattr(delta, "content", None)
                    if piece:                       # 文本增量, 照旧 yield
                        collected.append(piece)
                        yield piece
                    # 工具调用增量(流式下分片到达, 按 index 累积拼装)
                    for tc in (getattr(delta, "tool_calls", None) or []):
                        idx = tc.index if tc.index is not None else 0
                        slot = tool_calls.setdefault(
                            idx, {"id": "", "name": "", "arguments": ""})
                        if tc.id:
                            slot["id"] = tc.id
                        if tc.function and tc.function.name:
                            slot["name"] += tc.function.name
                        if tc.function and tc.function.arguments:
                            slot["arguments"] += tc.function.arguments

                if not tool_calls:
                    # 纯文本回复: 入历史, 结束
                    reply = "".join(collected).strip()
                    if reply:
                        self._history.append({"role": "assistant", "content": reply})
                        print()   # 流式打印完换行
                        logger.info(f"LLM 流式回复完成, 共 {len(reply)} 字: {reply!r}")
                    elif self._history and self._history[-1]["role"] == "user":
                        self._history.pop()
                    return

                # 本轮有工具调用: 组装 assistant 消息(含tool_calls), 逐个执行, 结果回填
                tc_msgs = [{
                    "id": s["id"],
                    "type": "function",
                    "function": {"name": s["name"],
                                 "arguments": s["arguments"] or "{}"},
                } for s in tool_calls.values()]
                messages.append({"role": "assistant",
                                 "content": "".join(collected) or None,
                                 "tool_calls": tc_msgs})

                for s in tool_calls.values():
                    try:
                        args = json.loads(s["arguments"] or "{}")
                    except json.JSONDecodeError:
                        args = {}
                    result = (await execute_tool(s["name"], args)
                              if execute_tool else "no tool executor")
                    logger.info(f"工具 {s['name']}({args}) -> {result!r}")
                    messages.append({"role": "tool",
                                     "tool_call_id": s["id"],
                                     "content": result})
                # 继续下一轮: LLM 看到工具结果后生成最终回复
            logger.warning("工具调用轮数用尽(3轮), 强制结束")
        except Exception as e:
            logger.exception(f"LLM 流式调用失败: {e}")
            # 失败时弹掉刚加的 user 消息, 避免历史污染
            if self._history and self._history[-1]["role"] == "user":
                self._history.pop()
            return

async def main():
    llm = LLM()
    # async for piece in llm.chat_stream("你好"):
    #     print(piece, end="", flush=True)
    reply = await llm.chat("你好")
    print(f"LLM 回复: {reply}")

if __name__ == "__main__":
    import asyncio
    asyncio.run(main())