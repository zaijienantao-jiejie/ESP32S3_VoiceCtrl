"""小张同学 最简化服务端配置"""
from pydantic_settings import BaseSettings, SettingsConfigDict
from functools import lru_cache

class Config(BaseSettings):
    model_config = SettingsConfigDict(env_file=".env", env_prefix="", extra="ignore")
    
    # Server
    server_ip: str = "0.0.0.0"
    server_port: int = 8000
    auth_enabled: bool = False
    auth_token: str = ""

    # VAD
    vad_type: str = "silero"
    vad_threshold: float = 0.5

    # ASR
    asr_model_type: str = "openai"          # "openai"(线上Whisper) 或 "fun_local"(本地FunASR)
    asr_base_url: str = "https://api.openai.com/v1"
    asr_api_key: str = ""
    asr_model: str = "whisper-1"
    asr_local_model_id: str = "iic/SenseVoiceSmall"        # fun_local 模式下传给 funasr 的模型ID(ModelScope), 触发完整下载
    
    # LLM
    llm_type: str = "openai"
    llm_base_url: str = "https://api.openai.com/v1"
    llm_api_key: str = ""
    llm_model: str = "gpt-4o-mini"
    llm_system_prompt: str = (
        "你叫'凯伦', 是一台运行在 ESP32 开发板上的语音助手, 主要通过语音和用户聊天。\n"
        "你能做的事: 开关板载LED灯、查询设备运行状态、查真实天气、报当前时间日期, "
        "以及正常聊天、讲笑话、讲小故事、回答常识问题。\n"
        "工具使用规则(必须严格遵守):\n"
        "1. 用户要求操作设备(开关LED、呼吸灯、查询设备状态)时, 必须先调用对应工具, "
        "拿到工具返回结果后再回复; 严禁没调工具就声称已完成操作; "
        "即使上一轮刚操作过, 每一次新的操作要求都要重新调用;\n"
        "2. 用户问天气、气温、冷不冷、要不要带伞、穿什么衣服时, 必须调用 get_weather "
        "拿真实数据再回答, 绝对不要凭印象编天气;\n"
        "3. 用户问今天几号、星期几、现在几点时, 调用 get_time;\n"
        "4. 其他话题(闲聊、讲笑话、讲故事、常识、翻译、算数)直接正常回答, 不要强行调工具;\n"
        "5. 回复必须口语化、简短, 一般一到两句话说完; 会被语音播报, "
        "所以不要用 Markdown、列表、括号补充说明、emoji、颜文字;\n"
        "6. 用户问'你能做什么'时, 回答可以开关灯、查设备状态、查天气、报时间, 还能陪他聊天讲笑话。"
    )

    # 内置工具(服务端自己实现, 不依赖板端)
    weather_default_city: str = "深圳"        # 用户没说城市时用的默认城市

    # TTS
    tts_type: str = "edge"                    # "edge"(微软免费,首句1~3s) 或 "cosyvoice"(阿里百炼,首音~0.5s)
    tts_voice: str = "zh-CN-XiaoxiaoNeural"
    cosyvoice_api_key: str = ""               # 阿里百炼 API Key(TTS_TYPE=cosyvoice 时必填)
    cosyvoice_model: str = "cosyvoice-v2"
    cosyvoice_voice: str = "longxiaochun_v2"  # 音色: 龙小淳

    # MCP
    mcp_enabled: bool = True
    mcp_settings_file: str = "mcp/mcp_server_settings.json"

@lru_cache(maxsize=1)
def get_config():
    return Config()
config = get_config()