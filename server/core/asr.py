"""core/asr.py - 语音识别(ASR)
支持两种模式:
  - fun_local: 本地 FunASR(SenseVoiceSmall) 推理, 离线
  - openai:    线上 Whisper API
"""
import sys
import threading
from io import BytesIO
import wave
import asyncio
from config import config
from utils.logger import get_logger

logger = get_logger("ASR")

# 进程级 ASR 模型单例: 模型只加载一次, 所有连接共用
# (原实现每条连接都会 new AutoModel, 阻塞事件循环约4s, 导致板端上行发送超时→断连→重连自激)
_shared_fun_model = None
_shared_fun_lock = threading.Lock()

class ASR:
    def __init__(self):
        self.mode = config.asr_model_type
        if self.mode == "fun_local":
            self._init_fun_local()
        elif self.mode == "openai":
            self._init_openai()
        else:
            raise ValueError(f"不支持的 ASR 模式: {self.mode}")
        logger.info(f"ASR 初始化完成, 模式: {self.mode}")

    # ---------- 本地 FunASR ----------
    def _init_fun_local(self):
        """加载 FunASR 本地模型(进程内只加载一次, 后续连接复用)
        用 ModelScope 模型ID触发完整下载(含 model.pt + am.mvn),
        传本地目录路径 funasr 不会下载缺失的权重文件。
        """
        global _shared_fun_model
        # 延迟导入, 避免 openai 模式也装 funasr
        if _shared_fun_model is None:
            from funasr import AutoModel
            model_id = config.asr_local_model_id
            logger.info(f"加载 FunASR 模型: {model_id} (首次从 ModelScope 下载完整权重, 需联网, 约1GB)")
            _shared_fun_model = AutoModel(
                model=model_id,
                vad_kwargs={"max_single_segment_time": 30000},
                disable_update=True,
                hub="ms",
            )
        else:
            logger.info("FunASR 模型已加载, 复用进程内实例")
        self._fun_model = _shared_fun_model

    async def _transcribe_fun_local(self, pcm: bytes) -> str:
        """funasr 的 generate 是同步阻塞调用, 放到线程池里跑, 避免卡住事件循环"""
        from funasr.utils.postprocess_utils import rich_transcription_postprocess

        def _run():
            # 模型是进程级共享的: 多连接并发识别时串行化, 防止内部状态互相踩
            with _shared_fun_lock:
                result = self._fun_model.generate(
                    input=pcm,
                    cache={},
                    language="auto",
                    use_itn=True,
                    batch_size_s=60,
                )
                return rich_transcription_postprocess(result[0]["text"])

        text = await asyncio.to_thread(_run)
        return text.strip()

    # ---------- 线上 Whisper ----------
    def _init_openai(self):
        from openai import AsyncOpenAI

        self._oa_client = AsyncOpenAI(
            api_key=config.asr_api_key,
            base_url=config.asr_base_url,
        )
        self._oa_model = config.asr_model

    async def _transcribe_openai(self, pcm: bytes,
                                sample_rate: int = 16000,
                                channels: int = 1,
                                sample_width: int = 2) -> str:
        # PCM -> in-memory WAV
        buf = BytesIO()
        with wave.open(buf, "wb") as w:
            w.setnchannels(channels)
            w.setsampwidth(sample_width)
            w.setframerate(sample_rate)
            w.writeframes(pcm)
        buf.seek(0)

        result = await self._oa_client.audio.transcriptions.create(
            model=self._oa_model,
            file=("audio.wav", buf, "audio/wav"),
            language="zh",
        )
        return result.text.strip()

    # ---------- 统一入口 ----------
    async def transcribe(self, pcm: bytes) -> str:
        """PCM bytes -> 文本"""
        if not pcm:
            return ""
        try:
            if self.mode == "fun_local":
                text = await self._transcribe_fun_local(pcm)
            else:
                text = await self._transcribe_openai(pcm)
            logger.info(f"ASR 结果: {text!r}")
            return text
        except Exception as e:
            logger.exception(f"ASR 调用失败: {e}")
            return ""

#本地测试ASR
async def _test():
    from utils.logger import setup_logging
    from utils.logger import get_logger
    setup_logging()
    logger = get_logger("ASR")
    logger.info("本地测试ASR")
    logger.info(f"ASR 模式: {config.asr_model_type}")

    #1. 初始化ASR
    asr = ASR()
    #2. 读取测试音频(WAV文件, funasr能直接识别WAV格式)
    with open(r"F:\project\ESP32\esp32-project-development\esp32_xiaozhi_v0.1\xiaozhi_mini\record_58e6c5738710.wav", "rb") as f:
        pcm = f.read()
    #3. 调用ASR(必须await)
    text = await asr.transcribe(pcm)
    #4. 打印结果
    logger.info(f"ASR 结果: {text!r}")

import os
os.environ["MODELSCOPE_CACHE"] = "."
if __name__ == "__main__":
    import asyncio
    asyncio.run(_test())
