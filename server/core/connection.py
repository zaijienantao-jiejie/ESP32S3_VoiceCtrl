"""core/connection.py - M2方案v3.1: 服务端为"对话大脑", 设备是全双工管道
(本版为v3的等价简化重构: 删掉看门狗/定时协程, 用音频帧当状态机时钟, 逻辑不变)

状态机(四态)与流转:

    ┌─────────┐ 说"小智你好"(ASR文本匹配)
    │  SLEEP  │──────────────────────────────┐
    │ 休眠    │◄──────────────────────────────┤
    └─────────┘   挽留窗2s无人应答/说"好的"    │
    ↑ 上行全开:                               ▼ play(欢迎语)
    │ VAD切段→ASR→匹配"小智"          ┌─────────────┐
    │                                │   PLAYING   │ 播报(欢迎语/回复/挽留语)
    │                                │  播报(闭嘴)  │ 设备此期不上行, 零打断
    └──────────────── play(回复) ────└─────────────┘
    ┌─────────┐  说完静音800ms(判停→识别→回复)  ↑      │
    │ COLLECT │───────────────────────────────┘      │ 播完
    │ 对话    │◄─────────────────────────────────────┘
    └─────────┘ 上行开: 缓冲+判停VAD+唤醒词常开
    ↑ 静音10s → play(挽留语)
    ▼
    ┌─────────┐  2s应答窗: 无人声→SLEEP / "好的"→SLEEP / 有效语音→COLLECT
    │  GRACE  │
    └─────────┘ 挽留应答窗(挽留语播完自动进入)

设备侧约定(极简): 非播报期即上行(休眠喂唤醒词/对话喂识别), 播报期闭嘴;
按键=播报中打断(设备本地清缓冲+发abort); 其余一切由本文件管理。
"""
from utils.logger import get_logger
from core.asr import ASR
from core.llm import LLM
from core.tts import TTS
from core.mcp import DeviceMCP
from core.vad import SileroVAD
from core import tools as builtin_tools
import asyncio
import json
import re
import time
import uuid

# 设备操作意图关键词: 话语命中则强制 LLM 第一轮必须调工具(tool_choice=required)
# (新增板端工具后记得同步扩展此表, 如 音量/亮度/温度...)
DEVICE_OP_RE = re.compile(r"灯|led|呼吸|设备|状态|运行", re.IGNORECASE)

# ===== 四个状态常量 =====
SLEEP, COLLECT, PLAYING, GRACE = "sleep", "collect", "playing", "grace"

# ===== 状态机阈值(调参都在这里, 改完重启服务端生效) =====
VAD_SILENCE_STOP_MS = 300        # 对话: "说过话"后静音超过该时长 → 判停(触发识别)
COLLECT_SILENCE_EXIT_MS = 10000  # 对话: 静音超过该时长 → 播挽留语("你还在吗")
GRACE_WINDOW_MS = 2000           # 挽留: 应答窗时长(窗内说话=继续对话, 无声=休眠)
SEGMENT_SILENCE_MS = 500         # 休眠: 人声段切分的尾静音间隔
SEGMENT_MAX_MS = 15000           # 休眠: 单个人声段最长上限(防一段无限长)

# ===== 话术/唤醒词 =====
# 唤醒词: 识别文本"包含"即匹配(宽匹配, 容忍 ASR 少字/多字)
# ASR 偶尔会把"张"听成"章/彰", 所以把小张同音的写法都收进来, 免得叫不应
WAKE_WORD = "凯伦"
WAKE_ALIASES = ("凯轮", "凯轮", "凯伦", "凯论")
WAKE_GREETING = "你好呀，我是凯伦，有什么可以帮你的吗？"   # 休眠唤醒欢迎语
REAWAKE_GREETING = "你好，我在呢，有什么可以帮你的？"      # 对话中再说唤醒词的回应
RETREAT_TEXT = "你还在吗？如果不在，我就退出了哦。"         # 10s静音的挽留语

# 从指令里剥离唤醒词(用户常直接说"小张同学，打开灯")
WAKE_STRIP_RE = re.compile(r"凯伦|伦|轮|你好凯伦|卡来||你好")

# 挽留窗内"确认退出"的应答词(识别文本含其一 → 休眠)
GOODBYE_WORDS = ("好的", "再见", "拜拜", "退出","退下吧")


def has_wake_word(text: str) -> bool:
    """文本里有没有唤醒词(含同音宽容写法)"""
    return bool(text) and any(w in text for w in WAKE_ALIASES)

logger = get_logger("ConnectionHandler")


class ConnectionHandler:
    """每条 websocket 连接一个实例: 持有识别/对话/合成引擎 + 状态机全部状态"""

    def __init__(self, websocket, device_id):
        # ---- 连接基础信息 ----
        self.websocket = websocket
        self.device_id = device_id
        self.session_id = str(uuid.uuid4())
        self.audio_format = "opus"                          # 默认值, hello时被覆盖
        self.log = logger.bind(device_id=device_id, session_id=self.session_id)

        # hello 应答模板(音频参数以设备声明为准)
        self.welcome_msg_template = {
            "type": "hello",
            "version": 1,
            "transport": "websocket",
            "session_id": self.session_id,
            "audio_params": {
                "format": self.audio_format,
                "sample_rate": 16000,
                "channels": 1,
                "frame_duration": 60,
            },
        }

        # 收音缓冲(PCM 16bit/16kHz/mono): 对话态累积用户语音, 判停后整体送ASR
        self._audio_buf = bytearray()
        self._recv_bytes = 0

        # 识别/对话/合成引擎(每连接一个实例: ASR模型、LLM对话历史、TTS均按连接隔离)
        self._asr = ASR()
        self._llm = LLM()
        self._tts = TTS()

        # 服务端VAD(判停/休眠切段的信号源; 内部有迟滞状态, 必须每连接一个实例)
        self.vad = SileroVAD()

        # 设备端 MCP 桥(hello 声明 features.mcp 时才激活)
        self.mcp = DeviceMCP(websocket)
        self.device_mcp_enabled = False

        # 识别回复流水线防重入标志(流水线在跑时, 新的判停/帧丢弃)
        self._processing = False
        self._pipeline_task = None

        # ---- 状态机: 一个状态字 + 各状态私有的小变量(只被该状态的feed函数触碰) ----
        self._state = SLEEP            # 上电即休眠, 等待唤醒词
        self._after = COLLECT          # 播报完成后去哪: COLLECT(回对话) / GRACE(进挽留窗)

        # sleep 态私有: 人声段切分
        self._raw = bytearray()        # 原始音频流(vad消费到哪, 就从这里同步删到哪)
        self._seg = bytearray()        # 当前人声段(段结束整体送ASR)
        self._seg_voice = False        # 段内是否出现过人声(没出现过人声的段不送ASR)
        self._seg_silence = 0          # 段尾静音累计(ms), 到500ms切段

        # collect 态私有: 判停计时
        self._heard = False            # 本轮是否已说过话(防止一进对话就被环境噪声判停)
        self._silence_start = 0.0      # 静音起点(0=当前正在说话)
        self._last_voice = 0.0         # 最近一次人声时刻(距此刻10s → 播挽留语)

        # grace 态私有: 应答窗
        self._grace_buf = bytearray()  # 窗内音频(2s到整体送ASR分流)
        self._grace_voice_ms = 0       # 窗内VAD人声累计(0=真静音, 连ASR都不用跑)

    # ================================================================
    #  主循环与文本消息
    # ================================================================
    async def run(self):
        """主循环: 收消息分发给 _on_binary / _on_text; 断开时清理到休眠态"""
        try:
            async for message in self.websocket:
                if isinstance(message, bytes):
                    await self._on_binary(message)
                else:
                    await self._on_text(message)
        finally:
            # 断开: 掐断流水线 + 状态回休眠(下次连接也从休眠起步)
            if self._pipeline_task is not None and not self._pipeline_task.done():
                self._pipeline_task.cancel()
            self._reset(SLEEP)
            self.log.info(f"连接结束, 共收到音频 {self._recv_bytes} 字节")

    async def _on_text(self, message: str):
        """文本消息分发: hello握手 / listen(已废弃) / mcp应答 / abort按键打断"""
        try:
            data = json.loads(message)
        except json.JSONDecodeError:
            self.log.error(f"解析 JSON 失败: {message}")
            return
        msg_type = data.get("type")

        if msg_type == "hello":
            await self._handle_hello(data)

        elif msg_type == "listen":
            # 设备按键信令: detect = 手动唤醒 / 手动结束收音(会话生命周期仍由服务端状态机管理)
            state = data.get("state")
            if state == "detect":
                if self._state == SLEEP:
                    self.log.info("按键唤醒: 播欢迎语进对话")
                    self.play(WAKE_GREETING, COLLECT)
                elif self._state == COLLECT and self._heard:
                    self.log.info("按键: 手动结束收音, 立即识别")
                    self._start_utterance()
                else:
                    self.log.info(f"按键信令忽略 (当前 {self._state})")
            else:
                self.log.info(f"listen {state} (已废弃: 会话由服务端管理)")

        elif msg_type == "mcp":
            # 设备对 MCP 请求的应答 → 交给桥按 id 唤醒等待者
            self.mcp.on_message(data.get("payload") or {})

        elif msg_type == "abort":
            # 按键打断(仅播报中会发): 取消流水线 + 回tts stop + 顺势回到对话
            # (打断后用户直接说新指令, 说完判停自动识别 —— 不用再按一次)
            self.log.info("收到打断(按键): 取消当前流水线")
            self._processing = False
            if self._pipeline_task is not None and not self._pipeline_task.done():
                self._pipeline_task.cancel()
            self._pipeline_task = None
            await self._send_tts_data("stop")     # 内部会切到 PLAYING
            if self._state == PLAYING:
                self._reset(COLLECT)              # 顺势回到对话态, 用户直接说

        else:
            self.log.warning(f"收到未知文本消息: {message}")

    # ================================================================
    #  音频帧分发 —— 本方法就是状态机的"时钟": 每60ms一帧, 超时判断全部内联
    # ================================================================
    async def _on_binary(self, data: bytes):
        now = time.time() * 1000
        self._recv_bytes += len(data)

        if self._state == SLEEP:
            # 休眠: VAD切人声段 → 段落结束ASR → 文本含"小智"则唤醒
            self._feed_sleep(data)

        elif self._state == COLLECT:
            # 对话: 缓冲 + 判停VAD
            self._feed_collect(data, now)
            # 静音10s没人说话 → 播挽留语("你还在吗"), 播完进2s应答窗
            if now - self._last_voice >= COLLECT_SILENCE_EXIT_MS:
                self.play(RETREAT_TEXT, GRACE)

        elif self._state == GRACE:
            # 挽留应答窗: 缓冲 + 累计人声; 2s窗到 → 结算(继续对话或休眠)
            self._feed_grace(data)
            if now - self._grace_start >= GRACE_WINDOW_MS:
                self._end_grace()

        # PLAYING: 播报期设备不上行, 此分支的帧防御性丢弃

    # ================================================================
    #  SLEEP 态: 唤醒词监听
    # ================================================================
    def _feed_sleep(self, data: bytes):
        """休眠: VAD切人声段 → 段尾静音500ms(或段长15s上限) → 整段送ASR识别 → 匹配唤醒词"""
        flags = self.vad.process(data)
        self._raw.extend(data)                     # 原始流先入队(与vad内部残料保持逐字节同步)
        consumed = len(flags) * 1024               # 本次VAD实际消化的字节数(512样本/块*2)
        self._seg.extend(self._raw[:consumed])     # 消费掉的部分归入当前人声段
        del self._raw[:consumed]

        for voice in flags:
            if voice:
                self._seg_voice = True             # 段内出现过人声
                self._seg_silence = 0              # 段尾静音清零
            elif self._seg_voice:
                self._seg_silence += 32            # 累计段尾静音(每块32ms)

        # 段落结束条件: 说过话 且 (尾静音500ms 或 段长到15s上限)
        if self._seg_voice and (self._seg_silence >= SEGMENT_SILENCE_MS
                                or len(self._seg) >= SEGMENT_MAX_MS * 16):
            segment = bytes(self._seg)
            self._seg.clear()
            self._seg_voice = False
            self._seg_silence = 0
            asyncio.create_task(self._wake_check(segment))

    async def _wake_check(self, segment: bytes):
        """休眠段ASR识别 → 文本含唤醒词则唤醒(播欢迎语; 欢迎语播完自动进对话态)"""
        if not segment:
            return
        text = await self._asr.transcribe(segment)
        self.log.info(f"休眠唤醒识别: {text!r}")
        # 双重保护: 含唤醒词 且 状态仍是休眠(防慢识别迟到后重复唤醒)
        if has_wake_word(text) and self._state == SLEEP:
            self.log.info("唤醒成功")
            self.play(WAKE_GREETING, COLLECT)

    # ================================================================
    #  COLLECT 态: 收音 + 判停
    # ================================================================
    def _feed_collect(self, data: bytes, now: float):
        """对话收音: 缓冲 + 判停VAD —— 说过话后静音800ms → 触发识别回复"""
        self._audio_buf.extend(data)
        for voice in self.vad.process(data):
            if voice:
                self._heard = True                 # 本轮说过话了(允许判停)
                self._silence_start = 0.0          # 正在说话, 静音计时清零
                self._last_voice = now             # 刷新"最近人声"(10s退出计时用)
            elif self._heard:
                # 说完进入静音: 从静音起点累计到800ms → 判停触发
                if self._silence_start == 0.0:
                    self._silence_start = now
                elif now - self._silence_start >= VAD_SILENCE_STOP_MS:
                    self.log.info(f"VAD判停: 静音{VAD_SILENCE_STOP_MS}ms, 自动结束收音")
                    self._heard = False
                    self._silence_start = 0.0
                    self._start_utterance()
                    break

    def _start_utterance(self):
        """触发识别回复流水线(判停/手动结束共用入口); 处理中则丢弃本轮缓冲"""
        if self._processing:
            self.log.warning("上一轮仍在处理, 丢弃本轮缓冲")
            self._audio_buf.clear()
            return
        self._processing = True                    # 复位在 _process_utterance_safe 的 finally
        self._after = COLLECT
        self._pipeline_task = asyncio.create_task(self._process_utterance_safe())

    # ================================================================
    #  GRACE 态: 挽留应答窗
    # ================================================================
    def _feed_grace(self, data: bytes):
        """挽留应答窗: 只缓冲 + 累计VAD人声时长(结算在2s窗口到时的 _end_grace)"""
        self._grace_buf.extend(data)
        for voice in self.vad.process(data):
            if voice:
                self._grace_voice_ms += 32

    def _end_grace(self):
        """2s应答窗结算:
        无人声 → 休眠; 有声→ASR: 确认词→休眠 / 无效内容(噪声幻觉)→休眠 / 有效语音→继续对话"""
        if self._grace_voice_ms == 0:
            # 2s内VAD未检出任何人声: 真静音, 直接休眠(不跑ASR, 防噪声幻觉识别死循环)
            self.log.info("挽留无应答, 进入休眠")
            self._reset(SLEEP)
            return
        pcm = bytes(self._grace_buf)
        self._grace_buf.clear()
        asyncio.create_task(self._settle_grace(pcm))

    async def _settle_grace(self, pcm: bytes):
        """挽留窗有人声的结算: 先转出grace态(后续帧按对话缓冲), 再识别分流"""
        self._reset(COLLECT)                       # 先离开grace态, 窗后新帧按对话缓冲
        text = await self._asr.transcribe(pcm)
        self.log.info(f"挽留应答识别: {text!r}")

        if text and any(k in text for k in GOODBYE_WORDS):
            self.log.info("用户确认退出, 进入休眠")
            self._reset(SLEEP)
            return
        if not text or len(re.sub(r"[\W_]+", "", text)) < 2:
            # 有人声但识别不出有效内容(SenseVoice对噪声的幻觉token): 按未应答回休眠
            self.log.info("挽留应答无有效内容, 进入休眠")
            self._reset(SLEEP)
            return
        # 有效语音 → 作为一条正常指令走识别回复(结果播完自动回对话态)
        self.log.info(f"挽留窗有效应答: {text!r}")
        self._audio_buf.extend(pcm)
        self._start_utterance()

    # ================================================================
    #  播报入口与状态重置
    # ================================================================
    def play(self, text: str, after: str):
        """播一段固定话术(欢迎语/再问候/挽留语): 转播报态, 播完按 after 流转"""
        self._reset(PLAYING)
        self._after = after
        asyncio.create_task(self._process_utterance_safe(fixed_reply=text))

    def _reset(self, state: str):
        """进入/切换状态: 重置该状态的计时与缓冲变量(所有状态切换的唯一入口)"""
        self._state = state
        if state == SLEEP:
            self._seg.clear()
            self._seg_voice = False
            self._seg_silence = 0
        elif state == COLLECT:
            self._heard = False
            self._silence_start = 0.0
            self._last_voice = time.time() * 1000  # 10s退出计时从此刻起算
            self._audio_buf.clear()
        elif state == GRACE:
            self._grace_buf.clear()
            self._grace_voice_ms = 0
            self._grace_start = time.time() * 1000  # 2s窗从此刻起算
        # PLAYING: 无需重置

    # ================================================================
    #  识别→回复流水线(唯一的LLM/TTS执行体)
    # ================================================================
    async def _process_utterance_safe(self, *args, **kwargs):
        """_process_utterance 的任务包装: 兜异常 + 结束时复位防重入标志
        ★ 所有流水线必须经本包装创建, 否则 _processing 置位后无人复位(设备装死)"""
        try:
            await self._process_utterance(*args, **kwargs)
        except Exception:
            self.log.exception("对话流水线异常")
        finally:
            self._processing = False

    async def _process_utterance(self, fixed_reply: str = None):
        """识别→回复流水线.
        fixed_reply=None : 收音缓冲 → ASR → 唤醒词分流(纯唤醒→固定问候, 带内容→剥离后LLM) → TTS
        fixed_reply=文本 : 直接TTS播报该文本(欢迎语/再问候/挽留语), 不识别不进LLM
        播报完成: 发tts stop(设备恢复上行) → 按 self._after 流转回 COLLECT/GRACE"""
        text = None
        if fixed_reply is None:
            # ---- 1. 收音缓冲 → ASR ----
            pcm = bytes(self._audio_buf)
            self._audio_buf.clear()
            if not pcm:
                self.log.info("buffer 为空, 跳过")
                return
            duration = len(pcm) / (16000 * 2)
            self.log.info(f"开始处理一段音频: {len(pcm)} 字节, 约 {duration:.1f}s")
            text = await self._asr.transcribe(pcm)
            if not text:
                self.log.warning("ASR 返回空, 跳过 LLM")
                return
            self.log.info(f"[识别] {text}")

            # ---- 1.5 唤醒词分流(对话中说唤醒词的处理) ----
            #   纯唤醒("小张同学你好")      → 不进LLM, 播固定问候"你好我在呢"
            #   唤醒词+指令("小张同学讲笑话") → 剥离唤醒词, 剩余内容正常进LLM
            if has_wake_word(text):
                remainder = WAKE_STRIP_RE.sub("", text)
                remainder = re.sub(r"[\W_]+", "", remainder)     # 去标点/符号
                if len(remainder) < 2:
                    fixed_reply = REAWAKE_GREETING
                    self.log.info("对话中再唤醒 → 播固定问候")
                else:
                    text = remainder
                    self.log.info(f"唤醒词+指令 → 实际内容: {text!r}")

        # ---- 2. 通知设备: TTS 开始(设备闸门关闭=播报期静音, 此期间设备不上行) ----
        await self._send_tts_data("start")

        # ---- 3. 流水线: producer合成PCM入队, consumer按节拍发设备 ----
        pipeline_q = asyncio.Queue(maxsize=200)
        SENTINEL = None
        if fixed_reply is None:
            print(f"用户: {text}\n小张同学: ", end="", flush=True)
        full_reply = []

        async def producer():
            """合成协程: 固定话术直接合成; 正常对话走 LLM流式→切句→逐句合成"""
            cancelled = False
            try:
                first = True
                if fixed_reply:
                    async for pcm_frame in self._tts.synthesize_to_pcm(fixed_reply):
                        await pipeline_q.put((fixed_reply if first else None, pcm_frame))
                        first = False
                else:
                    # 工具清单 = 服务端内置(天气/时间) + 板端MCP(灯/状态)
                    tools = list(builtin_tools.BUILTIN_TOOLS)
                    if self.device_mcp_enabled:
                        tools += self.mcp.get_openai_tools()
                    # 设备操作意图才强制第一轮调工具; 闲聊/讲笑话/天气交给模型自己判断
                    force_tool = bool(DEVICE_OP_RE.search(text))
                    sentence_gen = self._tts.split_sentences(
                        self._llm.chat_stream(text, tools=tools,
                                              execute_tool=self._execute_tool,
                                              force_tool=force_tool))
                    async for sentence, is_last in sentence_gen:
                        if not sentence.strip():
                            continue
                        print(sentence, end="", flush=True)
                        full_reply.append(sentence)
                        first_of_sentence = True
                        async for pcm_frame in self._tts.synthesize_to_pcm(sentence):
                            await pipeline_q.put((sentence if first_of_sentence else None, pcm_frame))
                            first_of_sentence = False
            except asyncio.CancelledError:
                # 打断取消: consumer 已同步取消, 队列直接废弃, 不能再等 put(SENTINEL)
                cancelled = True
                raise
            except Exception as e:
                self.log.exception(f"producer 异常: {e}")
            finally:
                if not cancelled:
                    await pipeline_q.put(SENTINEL)

        async def consumer():
            """发送协程: 从队列取帧发websocket(略快于实时60ms, 给设备缓冲留余量防卡顿)"""
            frames_count = 0
            pre_buffer = 8              # 先连发8帧(480ms)打底, 对齐设备解码缓冲
            while True:
                item = await pipeline_q.get()
                if item is SENTINEL:
                    break
                sentence, frame = item
                if sentence is not None:
                    # 字幕在音频下发前一刻才发, 屏幕文本跟着语音走
                    await self._send_tts_data("sentence_start", sentence)
                await self.websocket.send(frame)
                frames_count += 1
                if frames_count >= pre_buffer:
                    await asyncio.sleep(0.058)   # 略快于60ms/帧, 积压缓慢增长, 抵御网络抖动
            return frames_count

        # 并发跑: producer抢跑合成下一句, consumer慢慢发当前句
        prod_task = asyncio.create_task(producer())
        cons_task = asyncio.create_task(consumer())
        try:
            await prod_task
            total_frames = await cons_task
        finally:
            # 无论正常结束/取消/异常, 都无条件回收两个子任务(防幽灵播报/任务泄露)
            for t in (prod_task, cons_task):
                if not t.done():
                    t.cancel()
            await asyncio.gather(prod_task, cons_task, return_exceptions=True)

        # ---- 4. 通知设备: TTS 结束(设备恢复上行), 并按 _after 流转状态 ----
        await self._send_tts_data("stop")
        if fixed_reply is None:
            reply = "".join(full_reply).strip()
            self.log.info(
                f"========== 对话完成: {len(full_reply)} 句, "
                f"{len(reply)} 字, {total_frames} 帧({total_frames * 60}ms 音频) =========="
            )
        self._reset(self._after)     # COLLECT=继续连续对话 / GRACE=进挽留应答窗

    # ================================================================
    #  协议辅助
    # ================================================================
    async def _execute_tool(self, name: str, arguments: dict) -> str:
        """工具统一分发: 内置工具(天气/时间)本地执行, 其余转发给板端MCP"""
        if name in builtin_tools.BUILTIN_NAMES:
            self.log.info(f"内置工具调用: {name}({arguments})")
            return await builtin_tools.execute(name, arguments)
        return await self.mcp.call_tool(name, arguments)

    async def _handle_hello(self, data: dict):
        """hello 握手: 应答音频参数 + 保存session_id + 后台初始化MCP"""
        audio_params = data.get("audio_params", {})
        if audio_params:
            self.audio_format = audio_params.get("format", self.audio_format)
            self.welcome_msg_template["audio_params"] = audio_params
        await self.websocket.send(json.dumps(self.welcome_msg_template))
        self.log.info(f"hello 握手完成, 音频参数: {self.audio_format}")

        features = data.get("features") or {}
        if features.get("mcp"):
            self.device_mcp_enabled = True
            self.log.info("device supports mcp, initializing in background")
            asyncio.create_task(self.mcp.initialize())

    async def _send_tts_data(self, state: str, text: str=None):
        """
        发送 TTS 状态消息; state=start 时同步切到播报态(设备关上行, 对话看门狗停表)
        @param state: start/stop/sentence_start 状态, start-开始, 
        """
        msg = {"type": "tts", "state": state, "session_id": self.session_id}
        if text is not None:
            msg["text"] = text
        await self.websocket.send(json.dumps(msg))
        if state == "start":
            self._tts_playing = True
            self._state = PLAYING
        elif state == "stop":
            self._tts_playing = False
