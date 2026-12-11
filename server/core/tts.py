"""
core/tts.py - 文本转语音(TTS)
文本 -> edge-tts -> MP3 -> miniauido编码 -> 16k/16bit/1ch PCM 音频流
"""
from config import config
from typing import AsyncIterator, AsyncGenerator
import asyncio
import edge_tts
import miniaudio
import websockets
import json
import uuid
import warnings
warnings.filterwarnings("ignore", message=".*audioop.*")   # audioop在3.13将移除, 3.12仍可用(24k→16k重采样)
import audioop
from utils.logger import get_logger
import time
logger = get_logger("TTS")

# 句末标点: 用于流式分句(中英文标点都覆盖)
# _SENTENCE_END = set("。！？!?；;\n…")

class TTS:
    """TTS引擎: edge-tts 流失合成 + MP3->PCM解码 """
    def __init__(self, sample_rate: int = 16000, channels: int = 1, frame_ms: int = 60):
        self.voice = config.tts_voice               # 语音合成器, 默认"zh-CN-XiaoxiaoNeural"
        self.sample_rate = sample_rate             # 采样率, 默认16000
        self.channels = channels                   # 声道数, 默认1
        self.frame_ms = frame_ms                   # 帧长, 默认60ms
        # 每帧字节数 = 采样率 * 帧长 / 1000 * 声道数 * 2（16bit）
        self.frame_bytes = sample_rate * frame_ms // 1000 * channels * 2    # 1920字节 = 16000 * 60 / 1000 * 1 * 2
    
    async def split_sentences(
        self, token_stream: AsyncIterator[str]
    ) -> AsyncGenerator[tuple[str, bool], None]:
        """
        拆分句子:  把 LLM token 流切成句子。
        Args:
            token_stream: 字符串流(token), 异步 token 生成器(每个 token 是一段文本)
        Returns:
            (sentence, is_last) - 完整句子 + 是否最后一句
        """
        # 句末标点(后续句子用)
        _SENTENCE_END = set("。！？!?；;\n…")
        # 第一句标点(包含逗号, 让首音尽快出来)
        _FIRST_SENTENCE_END = set("，,.。！？!?；;\n…~、")
        # 闭合引号/括号: 句末标点后紧跟这些时并入本句, 否则会落单挂到下一句开头(或句尾孤立成碎片)
        _CLOSERS = "\"”’」』）】》〉"
        # 无实义字符: 句子剥掉这些后为空即为纯标点碎片, 跳过不发送(否则屏幕会显示孤立的"”""…"等)
        _NO_CONTENT = set("。！？!?；;\n…，,、~：:·—-\"'“”‘’（）()【】《》〈〉「」『』 \t")

        def _has_content(s: str) -> bool:
            return any(ch not in _NO_CONTENT for ch in s)

        buf = ""
        is_first = True    # 是否在切第一句
        async for token in token_stream:
            buf += token
            #1. 循环切句(可能一个token里有多个句未标点)
            while True:
                end_set = _FIRST_SENTENCE_END if is_first else _SENTENCE_END
                #2. 找最早的句末标点位置
                cut_pos = -1
                for i, ch in enumerate(buf):
                    if ch in end_set:
                        cut_pos = i + 1                     # 标点保留在句尾
                        break
                if cut_pos > 0:
                    # 闭合引号/括号紧跟句末标点时并入本句(如 ...打120！”)
                    while cut_pos < len(buf) and buf[cut_pos] in _CLOSERS:
                        cut_pos += 1
                    sentence = buf[:cut_pos].strip()
                    # 剥掉句首落单的闭合引号(上一句切断时"还在路上, 只能在这里清理)
                    sentence = sentence.lstrip(_CLOSERS).strip()
                    buf = buf[cut_pos:]
                    if sentence and _has_content(sentence):  # 纯标点碎片不发送
                        is_first = False        # 切完第一句, 后续句子用 _SENTENCE_END
                        yield sentence, False
                else:
                    break                                  # 没有句末标点, 继续收token
        #2. token 流结束: 剩余文本有实义内容才作为最后一句, 纯标点残余(如落单的")直接丢弃
        tail = buf.strip()
        if tail and _has_content(tail):
            yield tail, True
        else:
            yield "", True                            # 空句子, 结束
    
    async def synthesize_to_pcm(self, sentence: str) -> AsyncIterator[bytes]:
        """
        合成到 PCM 流: 边收边发, 异步流式返回 16k/16bit/1ch PCM 音频帧
        单句合成 -> 流式 yield PCM 字节块(每块 1920 字节 = 60ms)。
        流程:
            1. edge-tts.Communicate流失输出 MP3 字节
            2. 赞玩一整句的MP3(edge-tts 一句一合成, 不会跨句)
            3. miniaudio.decode一次性解码MP3 -> PCM, 同时重采样到16kHz
            4. 按1920字节切块 yield(不足一块的尾料丢弃)
        
        注意: edge-tts 输出采样率取决于音色, zh-CN-XiaoxiaoNeural 是 24kHz,
              所以必须用 miniaudio 的 sample_rate 参数重采样到 16kHz。
        Args:
            sentence: 要合成的完整句子
        Returns:
            pcm_stream: 16k/16bit/1ch PCM 音频帧流
        """
        if not sentence.strip():
            return

        import re
        # 过滤 markdown 格式符号(**加粗* *斜体* `代码`) 和 emoji, 否则TTS会朗读星号
        sentence = re.sub(r'\*+([^*]+?)\*+', r'\1', sentence)   # **加粗** *斜体*
        sentence = sentence.replace('*', '')                    # 兜底: 清掉未配对的散落星号, 否则TTS会朗读"星号"
        sentence = re.sub(r'`([^`]+?)`', r'\1', sentence)         # `代码`
        sentence = re.sub(r'[\U0001F300-\U0001F9FF\U00002600-\U000027BF]', '', sentence)  # emoji

        # 过滤纯标点/空白句子
        stripped = re.sub(
            r'[\s\u3000，。！？；：、,.!?;:\n…"\'“”‘’（）()【】《》\-…·、~]',
            '',
            sentence
        )
        if not stripped.strip():
            logger.debug(f"跳过纯标点句子: {sentence!r}")
            return
        
        # 按配置路由合成引擎, 统一输出60ms PCM帧流
        if config.tts_type == "cosyvoice":
            # CosyVoice: ws流式边合成边出帧(首音快); PCM24k→重采样16k
            async for frame in self._stream_cosyvoice(sentence):
                yield frame
        else:
            # edge-tts: 整句批量合成 → 解码重采样16k → 切60ms帧
            async for frame in self._batch_edge(sentence):
                yield frame

    async def _batch_edge(self, sentence: str):
        """edge-tts整句批量路径: 合成MP3 → miniaudio解码重采样16k → 按60ms帧yield"""
        mp3_buf = await self._synth_edge(sentence)
        if not mp3_buf:
            return
        try:
            decoded = miniaudio.decode(
                bytes(mp3_buf),
                output_format = miniaudio.SampleFormat.SIGNED16,
                sample_rate = self.sample_rate,
                nchannels = self.channels
            )
        except Exception as e:
            logger.exception(f"miniaudio 解码失败: {e}")
            return

        pcm = bytes(decoded.samples)                    # PCM字节流
        if not pcm:
            logger.warning(f"miniaudio 返回空 PCM: {sentence!r}")
            return

        offset = 0
        while offset + self.frame_bytes <= len(pcm):
            yield pcm[offset:offset + self.frame_bytes]
            offset += self.frame_bytes

    async def _stream_cosyvoice(self, sentence: str):
        """CosyVoice 流式合成(ws): 边合成边产出60ms PCM帧 —— 首音延迟 ~0.6-1.0s
        协议(官方alibl_stream同款): run-task → task-started → continue-task(发文本)
          → finish-task → 流式收二进制PCM帧(24k) → audioop重采样16k → yield
        注意: 每句新建一条ws连接(v1简化); 连接复用优化留给后续"""
        task_id = uuid.uuid4().hex
        t0 = time.time()
        first_frame = True
        frames_out = 0
        try:
            async with asyncio.timeout(30):     # 整段30s兜底, 防服务异常挂死流水线
                async with websockets.connect(
                    "wss://dashscope.aliyuncs.com/api-ws/v1/inference/",
                    additional_headers={"Authorization": f"Bearer {config.cosyvoice_api_key}"},
                    max_size=10 * 1024 * 1024,
                    open_timeout=10,
                ) as ws:
                    # 1. run-task: 启动合成会话(format=pcm@24k, 流式二进制下发)
                    await ws.send(json.dumps({
                        "header": {"action": "run-task", "task_id": task_id, "streaming": "duplex"},
                        "payload": {
                            "task_group": "audio", "task": "tts", "function": "SpeechSynthesizer",
                            "model": config.cosyvoice_model,
                            "parameters": {
                                "text_type": "PlainText",
                                "voice": config.cosyvoice_voice,
                                "format": "pcm",
                                "sample_rate": 24000,
                                "volume": 50, "rate": 1.0, "pitch": 1.0,
                            },
                            "input": {},
                        },
                    }))
                    # 2. 等 task-started
                    while True:
                        msg = await ws.recv()
                        if isinstance(msg, (bytes, bytearray)):
                            continue
                        ev = json.loads(msg).get("header", {}).get("event")
                        if ev == "task-started":
                            break
                        if ev == "task-failed":
                            header = json.loads(msg)["header"]
                            logger.error(f"CosyVoice 启动失败: {header.get('error_code')} {header.get('error_message')}")
                            return
                    # 3. continue-task 发文本 + finish-task 收尾(此后开始流式下发音频)
                    await ws.send(json.dumps({
                        "header": {"action": "continue-task", "task_id": task_id, "streaming": "duplex"},
                        "payload": {"input": {"text": sentence}},
                    }))
                    await ws.send(json.dumps({
                        "header": {"action": "finish-task", "task_id": task_id, "streaming": "duplex"},
                        "payload": {"input": {}},
                    }))
                    # 4. 流式收24k PCM → audioop重采样16k → 按60ms帧yield(边合成边出, 首音快)
                    resample_state = None
                    tail = b""
                    while True:
                        msg = await ws.recv()
                        if isinstance(msg, (bytes, bytearray)):
                            pcm16, resample_state = audioop.ratecv(
                                bytes(msg), 2, 1, 24000, self.sample_rate, resample_state)
                            buf = tail + pcm16
                            while len(buf) >= self.frame_bytes:
                                yield buf[:self.frame_bytes]
                                if first_frame:
                                    logger.info(f"CosyVoice 首音: {time.time() - t0:.2f}s")
                                    first_frame = False
                                frames_out += 1
                                buf = buf[self.frame_bytes:]
                            tail = buf
                        elif isinstance(msg, str):
                            ev = json.loads(msg).get("header", {}).get("event")
                            if ev == "task-finished":
                                if frames_out:
                                    logger.info(f"CosyVoice 流式完成: {time.time() - t0:.2f}s, {frames_out}帧")
                                return
                            if ev == "task-failed":
                                header = json.loads(msg)["header"]
                                logger.error(f"CosyVoice 合成失败: {header.get('error_code')} {header.get('error_message')}")
                                return
        except asyncio.TimeoutError:
            logger.error("CosyVoice 流式超时(30s)")
        except Exception as e:
            logger.error(f"CosyVoice 流式异常: {e}")

    async def _synth_edge(self, sentence: str):
        """edge-tts(微软免费接口)合成: 返回MP3字节; 失败返回None
        特点: 免费、音色好, 但按句批量合成, 首句延迟1~3.3s"""
        mp3_buf = bytearray()
        try:
            t0 = time.time()
            communicate = edge_tts.Communicate(sentence, self.voice)
            async for chunk in communicate.stream():
                if chunk["type"] == "audio":
                    mp3_buf.extend(chunk["data"])
        except Exception as e:
            logger.error(f"edge-tts 合成失败: {e}")
            return None
        logger.info(f"edge-tts 合成时间: {time.time() - t0:.2f}s")
        if not mp3_buf:
            logger.warning(f"edge-tts 返回空 MP3: {sentence!r}")
            return None
        return bytes(mp3_buf)

    async def synthesize_sentence_to_ws(self, sentence: str, websocket) -> int:
        """
        合成一句 + 按播放节拍发 websocket, 返回发送的帧数。
        流控策略(参考小智官方):
        - 前 3 帧预缓冲: 瞬间发, 让 ESP32 快速攒够启动播放的量
        - 之后每帧 sleep 60ms: 按 ESP32 播放速度节拍发送
            (服务端发得快 ESP32 缓冲溢出会丢帧, 发得慢 ESP32 播空了会断音)
        Args:
            sentence: 要合成的完整句子
            websocket: WebSocket 对象
        Returns:
            frames_count: 发送的帧数
        """
        import asyncio
        frames_count = 0
        async for pcm_frame in self.synthesize_to_pcm(sentence):
            await websocket.send(pcm_frame)         # 二进制帧
            await asyncio.sleep(self.frame_ms / 1000)       # 按帧长节流(60ms), 模拟实时音频流
            frames_count += 1
        return frames_count

    