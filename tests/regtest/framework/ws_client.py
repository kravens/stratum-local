import socket
import struct
import os
import base64

class SimpleWebSocketClient:
    """A lightweight, zero-dependency RFC 6455 WebSocket client for testing."""
    def __init__(self, host: str = "127.0.0.1", port: int = 18080):
        self.host = host
        self.port = port
        self.sock = None

    def connect(self, path: str = "/ws/json", subprotocol: str = "stratum-local.json.v1", origin: str = None, timeout: float = 3.0) -> int:
        self.sock = socket.create_connection((self.host, self.port), timeout=timeout)
        self.sock.settimeout(timeout)

        key = base64.b64encode(os.urandom(16)).decode('ascii')
        headers = [
            f"GET {path} HTTP/1.1",
            f"Host: {self.host}:{self.port}",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {key}",
            "Sec-WebSocket-Version: 13",
        ]
        if subprotocol:
            headers.append(f"Sec-WebSocket-Protocol: {subprotocol}")
        if origin:
            headers.append(f"Origin: {origin}")
        headers.append("\r\n")

        req = "\r\n".join(headers)
        self.sock.sendall(req.encode('ascii'))

        # Read HTTP response status line and headers
        resp_data = b""
        while b"\r\n\r\n" not in resp_data:
            chunk = self.sock.recv(4096)
            if not chunk:
                break
            resp_data += chunk

        lines = resp_data.split(b"\r\n")
        status_line = lines[0].decode('ascii', errors='replace')
        parts = status_line.split(" ")
        status_code = int(parts[1]) if len(parts) >= 2 and parts[1].isdigit() else 0
        return status_code

    def send_text(self, text: str):
        payload = text.encode('utf-8')
        length = len(payload)
        mask = os.urandom(4)

        if length < 126:
            header = bytes([0x81, 0x80 | length]) + mask
        elif length < 65536:
            header = bytes([0x81, 0x80 | 126]) + struct.pack("!H", length) + mask
        else:
            header = bytes([0x81, 0x80 | 127]) + struct.pack("!Q", length) + mask

        masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        self.sock.sendall(header + masked)

    def receive_frame(self, timeout: float = 5.0):
        self.sock.settimeout(timeout)
        head = self._recv_exact(2)
        b1, b2 = head[0], head[1]
        opcode = b1 & 0x0f
        has_mask = (b2 >> 7) & 1
        length = b2 & 0x7f

        if length == 126:
            length = struct.unpack("!H", self._recv_exact(2))[0]
        elif length == 127:
            length = struct.unpack("!Q", self._recv_exact(8))[0]

        mask = self._recv_exact(4) if has_mask else None
        data = self._recv_exact(length)
        if mask:
            data = bytes(b ^ mask[i % 4] for i, b in enumerate(data))

        return opcode, data

    def receive_text(self, timeout: float = 5.0) -> str:
        opcode, data = self.receive_frame(timeout)
        if opcode == 0x1:
            return data.decode('utf-8')
        elif opcode == 0x8:
            code = struct.unpack("!H", data[:2])[0] if len(data) >= 2 else 0
            reason = data[2:].decode('utf-8', errors='replace') if len(data) > 2 else ""
            raise ConnectionResetError(f"WebSocket closed by server (code {code}): {reason}")
        raise ValueError(f"Expected text frame (opcode 0x1), got opcode 0x{opcode:x}")

    def _recv_exact(self, n: int) -> bytes:
        buf = bytearray()
        while len(buf) < n:
            chunk = self.sock.recv(n - len(buf))
            if not chunk:
                raise ConnectionResetError("Connection closed while receiving frame")
            buf.extend(chunk)
        return bytes(buf)

    def close(self):
        if self.sock:
            try:
                # Send close frame
                mask = os.urandom(4)
                payload = struct.pack("!H", 1000)
                masked = bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
                self.sock.sendall(bytes([0x88, 0x82]) + mask + masked)
            except Exception:
                pass
            try:
                self.sock.close()
            except Exception:
                pass
            self.sock = None
