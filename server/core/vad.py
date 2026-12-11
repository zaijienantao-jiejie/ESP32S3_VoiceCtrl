"""core/vad.py - silero VAD 封装(M2方案v2: 打断/判停的信号源)

职责边界: 本模块只回答"这帧音频里有没有人声"(带迟滞的稳定判定),
判停计时(静音800ms)和打断计时(人声300ms)由 connection.py 根据会话/播报状态自行累计。

用法:
    vad = SileroVAD()
    flags = vad.process(pcm_bytes)      # 喂任意长度16k/16bit PCM, 返回逐32ms块的[bool]列表

设计对齐官方 xiaozhi_esp32_server/core/providers/vad/silero.py:
    - 512样本(32ms)分帧送模型
    - 双阈值迟滞: prob>=0.5判人声, prob<=0.2判静音, 中间维持上一状态(防抖动)
"""
import numpy as np
import torch
from silero_vad import load_silero_vad
from utils.logger import get_logger

logger = get_logger("VAD")

VAD_CHUNK_SAMPLES = 512          # silero 要求的帧长之一: 512样本 = 32ms @16k
VAD_CHUNK_BYTES = VAD_CHUNK_SAMPLES * 2

class SileroVAD:
    def __init__(self, threshold: float = 0.5, threshold_low: float = 0.2):
        self.model = load_silero_vad()
        self.threshold = threshold            # >= 判人声
        self.threshold_low = threshold_low    # <= 判静音; 中间维持上一状态
        self._buf = bytearray()               # 不足512样本的尾料缓冲
        self._last_voice = False              # 迟滞保持的上一状态
        logger.info(f"SileroVAD 就绪 (threshold={threshold}/{threshold_low})")

    def process(self, pcm: bytes) -> list:
        """喂任意长度16k/16bit PCM字节, 返回本批每个32ms块的 is_voice 判定列表"""
        self._buf.extend(pcm)
        out = []
        while len(self._buf) >= VAD_CHUNK_BYTES:
            chunk = bytes(self._buf[:VAD_CHUNK_BYTES])
            del self._buf[:VAD_CHUNK_BYTES]

            audio = np.frombuffer(chunk, dtype=np.int16).astype(np.float32) / 32768.0
            with torch.no_grad():
                # torch 1.10.0+ 会自动检测并使用 GPU
                # (https://pytorch.org/docs/stable/notes/cuda.html#cuda-availability)
                prob = self.model(torch.from_numpy(audio), 16000).item()

            if prob >= self.threshold:
                is_voice = True
            elif prob <= self.threshold_low:
                is_voice = False
            else:
                is_voice = self._last_voice   # 迟滞区间: 维持上一状态
            self._last_voice = is_voice
            out.append(is_voice)
        return out
