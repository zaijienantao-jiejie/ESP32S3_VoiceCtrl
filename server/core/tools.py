"""core/tools.py - 服务端内置工具(不需要板端参与, 纯云端/本机实现)

定位: 板端 MCP 工具只能操作硬件(灯/状态), 而"查天气""现在几点"这类能力属于
服务端自己的事 —— 在这里实现, 和板端 MCP 工具一起注册给 LLM, 由
ConnectionHandler 统一分发执行(见 connection.py 的 _execute_tool)。

依赖: 只用标准库(urllib), 不引入额外三方可选依赖。
数据源: Open-Meteo(免注册、免 Key、支持中文城市名)。
"""
import asyncio
import json
import urllib.parse
import urllib.request
from datetime import datetime, timedelta, timezone

from config import config
from utils.logger import get_logger

logger = get_logger("TOOLS")

CST = timezone(timedelta(hours=8))     # 北京时间

# ================================================================
#  工具定义(OpenAI function-calling 格式)
# ================================================================
WEATHER_TOOL = {
    "type": "function",
    "function": {
        "name": "get_weather",
        "description": (
            "查询指定城市的实时天气和当天温度范围, 返回真实数据。"
            "用户问天气、气温、冷不冷、下不下雨、要不要带伞、穿什么衣服时调用。"
            "用户没说城市就传空字符串, 会自动用默认城市。"
        ),
        "parameters": {
            "type": "object",
            "properties": {
                "city": {
                    "type": "string",
                    "description": "城市名, 如 '深圳'、'北京'、'上海'。没说就传空字符串",
                },
            },
            "required": [],
        },
    },
}

TIME_TOOL = {
    "type": "function",
    "function": {
        "name": "get_time",
        "description": "查询当前的日期、星期和具体时间(北京时间)。用户问今天几号、星期几、现在几点时调用。",
        "parameters": {"type": "object", "properties": {}, "required": []},
    },
}

BUILTIN_TOOLS = [WEATHER_TOOL, TIME_TOOL]
BUILTIN_NAMES = {"get_weather", "get_time"}

# ================================================================
#  HTTP + 数据
# ================================================================
# WMO 天气代码 -> 中文描述(Open-Meteo 用的是 WMO 标准码)
_WMO_TEXT = {
    0: "晴", 1: "晴间多云", 2: "多云", 3: "阴",
    45: "有雾", 48: "雾凇",
    51: "毛毛雨", 53: "小雨", 55: "中雨", 56: "冻雨", 57: "冻雨",
    61: "小雨", 63: "中雨", 65: "大雨", 66: "冻雨", 67: "冻雨",
    71: "小雪", 73: "中雪", 75: "大雪", 77: "雪粒",
    80: "阵雨", 81: "阵雨", 82: "强阵雨", 85: "阵雪", 86: "强阵雪",
    95: "雷阵雨", 96: "雷阵雨伴冰雹", 99: "雷阵雨伴冰雹",
}


async def _get_json(url: str, params: dict = None, timeout: float = 10.0):
    """GET 取 JSON(urllib 是同步的, 丢线程池跑, 不卡事件循环)"""
    def _run():
        full = url + ("?" + urllib.parse.urlencode(params) if params else "")
        req = urllib.request.Request(
            full, headers={"User-Agent": "xiaozhang-tongxue/1.0"})
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            return json.loads(resp.read().decode("utf-8", "ignore"))

    return await asyncio.to_thread(_run)


_city_cache: dict = {}     # 城市名 -> (正式名, 纬度, 经度)


async def _geocode(city: str):
    """城市名 -> 经纬度(Open-Meteo 自带的地理编码接口, 支持中文)"""
    if city in _city_cache:
        return _city_cache[city]
    data = await _get_json(
        "https://geocoding-api.open-meteo.com/v1/search",
        {"name": city, "count": 1, "language": "zh", "format": "json"})
    results = data.get("results") or []
    if not results:
        return None
    r0 = results[0]
    info = (r0.get("name") or city, r0["latitude"], r0["longitude"])
    _city_cache[city] = info
    logger.info(f"城市定位: {city} -> {info[0]} ({info[1]},{info[2]})")
    return info


_WIND_DIRS = ("北", "东北", "东", "东南", "南", "西南", "西", "西北")


def _wind_dir(deg) -> str:
    """风向角度 -> 中文方位(Open-Meteo 给的是 0~360 度)"""
    try:
        return _WIND_DIRS[int((float(deg) % 360) / 45.0 + 0.5) % 8] + "风"
    except (TypeError, ValueError):
        return ""


async def _query_weather(city: str) -> str:
    """查天气, 返回一句适合语音播报的话"""
    city = (city or "").strip()
    if not city:
        city = config.weather_default_city

    geo = await _geocode(city)
    if geo is None:
        return f"没找到这个城市(用户说的可能是'{city}'), 请让用户换个说法再说一次城市名"

    name, lat, lon = geo
    data = await _get_json(
        "https://api.open-meteo.com/v1/forecast",
        {
            "latitude": lat, "longitude": lon,
            "current": ("temperature_2m,apparent_temperature,relative_humidity_2m,"
                        "weather_code,wind_speed_10m,wind_direction_10m"),
            "daily": "temperature_2m_max,temperature_2m_min,precipitation_probability_max",
            "timezone": "Asia/Shanghai", "forecast_days": 1,
        })

    cur = data.get("current") or {}
    daily = data.get("daily") or {}

    def _num(d, k):
        v = d.get(k)
        return None if v is None else v

    temp = _num(cur, "temperature_2m")
    feel = _num(cur, "apparent_temperature")
    hum = _num(cur, "relative_humidity_2m")
    code = _num(cur, "weather_code")
    desc = _WMO_TEXT.get(int(code), "") if code is not None else ""
    wdir = cur.get("wind_direction_10m")
    wspd = _num(cur, "wind_speed_10m")

    tmax = (daily.get("temperature_2m_max") or [None])[0]
    tmin = (daily.get("temperature_2m_min") or [None])[0]
    pops = daily.get("precipitation_probability_max") or [None]
    pop = pops[0]

    parts = []
    if temp is not None:
        parts.append(f"现在{'是' + desc + '，' if desc else ''}气温{temp:.0f}度")
    if feel is not None and temp is not None and abs(feel - temp) >= 2:
        parts.append(f"体感{feel:.0f}度")
    if hum is not None:
        parts.append(f"湿度{hum:.0f}%")
    if wspd is not None and wspd >= 10:
        parts.append(f"{_wind_dir(wdir)}{wspd:.0f}公里每小时")
    if tmin is not None and tmax is not None:
        parts.append(f"今天{tmin:.0f}到{tmax:.0f}度")
    if pop is not None and pop >= 30:
        parts.append(f"降水概率{pop:.0f}%")

    return f"{name}天气:" + "，".join(parts) if parts else f"{name}天气数据暂时取不到"


def _query_time() -> str:
    now = datetime.now(CST)
    week = "一二三四五六日"[now.weekday()]
    return (f"现在是北京时间 {now.year}年{now.month}月{now.day}日 星期{week} "
            f"{now.hour}点{now.minute:02d}分")


# ================================================================
#  统一入口
# ================================================================
async def execute(name: str, args: dict = None) -> str:
    """执行内置工具, 返回给 LLM 看的文本结果"""
    args = args or {}
    try:
        if name == "get_weather":
            return await _query_weather(str(args.get("city") or ""))
        if name == "get_time":
            return _query_time()
        return f"未知的内置工具: {name}"
    except Exception as e:
        logger.exception(f"内置工具 {name} 执行失败: {e}")
        return f"查询失败({type(e).__name__}), 请告诉用户稍后再试"


async def _test():
    print(await execute("get_time"))
    for c in ["深圳", "北京", ""]:
        print(await execute("get_weather", {"city": c}))


if __name__ == "__main__":
    asyncio.run(_test())
