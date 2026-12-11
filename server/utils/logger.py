import sys
from loguru import logger

def setup_logging(level: str="INFO"):
    logger.remove()                             # 移除默认的handler
    logger.add(
        sys.stdout, 
        level=level,
        format="<green>{time:HH:mm:ss}</green> | <level>{level: <7}</level> | <cyan>{name}</cyan> | <level>{message}</level>",
        colorize=True,
    )
    #可选，按天轮转
    # logger.add("logs/xiaozhi_{time:YYYYMMDD}.log", level="DEBUG", rotation="1 day", retention="7 days")

def get_logger(name: str="xiaozhi"):
    return logger.bind(name=name)
