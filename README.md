# ESP32S3_VoiceCtrl

基于 **CX-ESP32S3 开发板** 的语音交互终端：设备端负责音频采集、唤醒判定与状态机调度，服务端负责 VAD 切句、语音识别（ASR）、大模型对话（LLM）与语音合成（TTS），两端通过 WebSocket 传输 16 kHz / 16 bit 单声道 PCM。

设备采用 **PDM 数字麦克风 + I2S 功放** 的无 codec 方案，板载 2 寸 ST7789（I80 并口）屏与 FT6336U 触摸，用 LVGL 显示对话状态。

---

## 1. 硬件平台

| 模块 | 器件 / 接口 | 引脚 |
| --- | --- | --- |
| 主控 | ESP32-S3（CX-ESP32S3 开发板） | — |
| 麦克风 | PDM 数字麦克风 | CLK = GPIO3，DATA = GPIO42 |
| 功放 | I2S 标准模式 | BCLK = GPIO46，WS = GPIO9，SDOUT = GPIO8 |
| 功放使能 | XL9555 扩展 IO | IO0_0（写 1 使能，软件消抖后延时上电） |
| 显示屏 | ST7789 I80 并口 | CS=2，DC=1，WR=41，D0~D7 = 40/38/39/48/45/21/47/14 |
| 触摸 | FT6336U（I2C） | 与 XL9555 共用 I2C 总线 |
| IO 扩展 | XL9555（I2C） | 功放使能、按键、指示灯 |
| 灯效 | WS2812 | 板载灯珠 |
| 按键 | 板载 KEY | 经 XL9555 读取，用于打断播报 |

> 引脚定义见 `firmware/main/board.c`、`firmware/main/esp32_main.c`，与 `D:\peixun\esp32` 下 CX-ESP32S3 硬件手册 / 原理图一致。

## 2. 系统架构

```
┌────────────── 设备端 (ESP32-S3) ──────────────┐        ┌──────── 服务端 (Python) ────────┐
│ PDM 采集 → 环形缓冲 → WebSocket 上行           │  PCM   │ VAD 切句 → ASR → LLM → TTS      │
│ 下行 TTS → 128KB RingBuffer → I2S → 功放       │ <────> │ （SenseVoice / 任意 OpenAI 兼容）│
│ LVGL 状态显示 · 按键打断 · MCP 工具注册         │  JSON  │ 会话管理 · 打断 · 挽留策略       │
└───────────────────────────────────────────────┘        └─────────────────────────────────┘
```

### 状态机（v0.4 全双工管道）

| 状态 | 行为 |
| --- | --- |
| 休眠 | 麦克风全量上行，服务端 VAD 切句 + ASR，文本含唤醒词即唤醒并播欢迎语 |
| 播报 | 关闭上行（播报期间不听），按键 = 清空播放缓冲 + 发送 abort 打断 |
| 对话 | 持续上行，服务端静音 800ms 判停 → 识别 → 回复；唤醒词常开 |
| 挽留 | 静音 10s 后播报“你还在吗”，2s 应答窗，无应答回休眠 |

设备侧只保留三件事：非播报期上行、播报中按键打断、播报结束沿清空播放缓冲，会话大脑全部在服务端。

## 3. 目录结构

```
ESP32S3_VoiceCtrl/
├── firmware/                # ESP-IDF 工程（设备端）
│   ├── main/                # 主流程、板级初始化、LVGL 界面
│   │   ├── esp32_main.c     # 采集/播放双任务、状态机、WiFi 与 WS 接入
│   │   ├── board.c/.h       # XL9555 → LCD → 触摸 → 背光 → 按键 初始化顺序
│   │   ├── lvgl_port.c      # LVGL 显示移植
│   │   └── ui_main.c        # 表情与状态界面
│   ├── components/
│   │   ├── BSP/             # AUDIO(I2S+PDM) / I2C / LCD / TOUCH / KEY / LED / SPIFFS / WIFI / XL9555
│   │   ├── websocket/       # WebSocket 客户端（握手、分片、心跳）
│   │   └── xiaozhi/         # 协议编解码、会话、MCP 工具服务
│   ├── partitions / sdkconfig.defaults
│   └── CMakeLists.txt
├── server/                  # Python 服务端
│   ├── app.py               # 入口
│   ├── config.py            # 读取 .env
│   ├── core/                # 连接、会话、ASR/LLM/TTS provider
│   ├── utils/
│   ├── requirements.txt
│   └── .env.example         # 配置模板（不含任何密钥）
└── docs/                    # 开发文档、业务逻辑梳理、VAD/AEC 方案、移植手册
```

## 4. 编译与烧录（设备端）

环境：ESP-IDF **v5.3.5**，目标芯片 `esp32s3`。

```bash
cd firmware
idf.py set-target esp32s3
idf.py menuconfig          # Flash 大小、分区表、PSRAM 按开发板实际选择
idf.py build
idf.py -p COMx flash monitor
```

烧录前需要修改两处配置（已脱敏，仓库内为占位值）：

```c
/* firmware/main/esp32_main.c */
#define WIFI_SSID     "YOUR_WIFI_SSID"
#define WIFI_PASSWORD "YOUR_WIFI_PASSWORD"

/* firmware/components/xiaozhi/xiaozhi.h */
#define XIAOZHI_WS_SERVER "ws://YOUR_SERVER_IP:8000/xiaozhi/v1"
```

## 5. 运行服务端

```bash
cd server
python -m venv .venv && .venv\Scripts\activate     # Windows
pip install -r requirements.txt
copy .env.example .env                              # 填入自己的 LLM / ASR Key
python app.py                                       # 默认监听 0.0.0.0:8000
```

`.env` 中可配置：LLM（任意 OpenAI 兼容端点）、ASR（线上 Whisper 或本地 SenseVoiceSmall）、TTS（Edge TTS / CosyVoice）、VAD（Silero，阈值 0.5）、鉴权开关。

> 本地 ASR 需要自行下载 `iic/SenseVoiceSmall` 模型到 `server/models/`（模型体积较大，未纳入仓库）。

## 6. 已实现 / 待完善

- [x] PDM 采集 + I2S 回放链路，功放使能经扩展 IO 控制，启停无声
- [x] WebSocket 全双工音频上行/下行，128KB 播放缓冲抗抖动
- [x] 休眠 / 唤醒 / 对话 / 播报 / 挽留 五态状态机
- [x] 按键打断播报并清空播放缓冲
- [x] LVGL 表情与状态界面、触摸交互
- [x] MCP 工具注册（服务端可下发设备控制指令）
- [ ] 板端唤醒词（WakeNet）本地判定，减少无效上行
- [ ] 板端 AEC（当前 PDM + 无 codec 方案做不了硬件回采，依赖“播报期间闭嘴”策略）

## 7. 安全说明

仓库内**不包含** WiFi 口令、API Key 等敏感信息：口令已替换为占位符，服务端只提供 `.env.example`，`.env`、`models/`、`build/` 均在 `.gitignore` 中。

## 8. 参考与致谢

- 通信协议与设备侧思路参考开源项目 [xiaozhi-esp32](https://github.com/78/xiaozhi-esp32)（MIT）
- 服务端参考 [xiaozhi-esp32-server](https://github.com/xinnan-tech/xiaozhi-esp32-server)
- 板级 BSP、状态机实现与联调在 CX-ESP32S3 实训平台上完成
