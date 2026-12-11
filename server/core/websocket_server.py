"""core/websocket_server.py
小智最简化 WebSocket 服务端
- 监听 ws://ip:port/xiaozhi/v1/
- 握手取 device-id（header 或 query）
- 可选 Bearer token 鉴权
- 每连接委托给 ConnectionHandler
"""
import asyncio
# from tkinter import N
import websockets
from config import config
from utils.logger import get_logger
from core.connection import ConnectionHandler
from urllib.parse import urlparse, parse_qs

logger = get_logger()

class WebSocketServer:
    def __init__(self):
        self.host = config.server_ip
        self.port = config.server_port
        self.active_connections: set([ConnectionHandler]) = set()
        self._server = None

    async def start(self):
        """启动 WebSocket 服务器"""
        logger.info(f"启动 WebSocket 服务器，监听 ws://{self.host}:{self.port}/xiaozhi/v1/")
        async with websockets.serve(
            self._handle_connection,                            # 处理连接
            self.host,                                          # 主机
            self.port,                                          # 端口  
            process_request = self._http_response,              # 处理请求
            ping_interval = None,                               # 不自动 ping, M0调试, 关掉keepalive(空闲不再断)
        ) as server:
            self._server = server
            await asyncio.Future()                              # 等待服务器停止

    async def _http_response(self, websocket, request_headers):
        """
        处理 HTTP 请求, 非 WebSocket 请求则返回健康检查文本
        :param websocket: WebSocket 连接对象
        :param request_headers: HTTP 请求头
        :return: 响应对象或None
        """
        if request_headers.headers.get("connection").lower() == "upgrade":
            return None                                     # 是websocket升级请求，返回None
        return websocket.respond(200, "Server is running\n")
        
    async def _handle_connection(self, websocket):
        """
        处理 WebSocket 连接
        :param websocket: WebSocket 连接对象
        :return: 
        """
        #1. 提取 device-id
        device_id = self._extract_device_id(websocket)
        if not device_id:
            await websocket.send("缺少 device-id, 请用test_page.html测试.")
            await websocket.close()
            return
        
        #2. 鉴权
        if config.auth_token and not self._check_auth(websocket):
            await websocket.send("鉴权失败, 请检查 token.")
            await websocket.close()
            return

        #3. 创建连接处理器
        handler = ConnectionHandler(websocket, device_id)
        self.active_connections.add(handler)
        logger.info(f"连接建立 device_id={device_id} 当前连接数={len(self.active_connections)}")
        try:
            await handler.run()
        except websockets.ConnectionClosed as e:
            logger.info(f"连接关闭 device_id={device_id} code={e.code} reason={e.reason}")
        except Exception as e:
            logger.exception(f"连接处理错误 device_id={device_id} error={e}")
        finally:
            self.active_connections.discard(handler)
            logger.info(f"连接关闭 device_id={device_id} 当前连接数={len(self.active_connections)}")
        
    def _extract_device_id(self, websocket):
        """
        提取 device-id
        :param websocket: WebSocket 连接对象
        :return: device-id 或 None
        """
        #1. 从 header 中提取
        device_id = dict(websocket.request.headers).get("device_id")
        if device_id:
            return device_id
        
        #2. 从 query 参数中提取
        path = websocket.request.path or ""
        query = parse_qs(urlparse(path).query)
        return query.get("device_id", [None])[0]

    def _check_auth(self, websocket):
        """
        鉴权
        :param websocket: WebSocket 连接对象
        :return: 是否鉴权成功
        """
        headers = dict(websocket.request.headers)
        token = headers.get("authorization", "")
        if not token:
            return False
        if not token.startswith("Bearer "):
            return False
        token = token[7:]
        return token == config.auth_token
        