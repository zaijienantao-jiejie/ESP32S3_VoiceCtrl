import asyncio
from utils.logger import setup_logging, get_logger
from core.websocket_server import WebSocketServer

setup_logging()
logger = get_logger("App")

import os
os.environ["MODELSCOPE_CACHE"] = "."

# 预加载本地 ASR 模型: 必须在服务启动前完成
# 否则第一个设备连进来时在事件循环里同步加载(数秒), 板端上行发送(2s超时)会误判断连
from config import config
if config.asr_model_type == "fun_local":
    from core.asr import ASR
    logger.info("预加载本地 ASR 模型(AutoModel 单例)...")
    ASR()
    logger.info("ASR 模型就绪")

async def main():
    server = WebSocketServer()
    try:
        await server.start()
    except KeyboardInterrupt:
        logger.info("收到 Ctrl+C，关闭服务")
    
if __name__ == "__main__":
    asyncio.run(main())
