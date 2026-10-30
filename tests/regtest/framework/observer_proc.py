import subprocess
import time
import socket
import os
from framework.constants import STRATUM_OBSERVER_BIN, HTTP_PORT, TCP_PORT, DATA_DIR, log_info, log_pass
 
class StratumObserverProcess:
    def __init__(self, upstream_port: int = TCP_PORT, http_port: int = HTTP_PORT, extra_args: list = None):
        self.upstream_port = upstream_port
        self.http_port = http_port
        self.bin_path = STRATUM_OBSERVER_BIN
        self.extra_args = extra_args or []
        self.proc = None
        self.log_path = os.path.join(DATA_DIR, f"stratum-observer-{self.http_port}.log")
        self.log_file = None

    def start(self):
        cmd = [
            self.bin_path,
            f"--upstream=127.0.0.1:{self.upstream_port}",
            f"--listen=tcp://127.0.0.1:{self.http_port}"
        ]
        if self.extra_args:
            cmd.extend(self.extra_args)
        log_info(f"Launching stratum-observer: {' '.join(cmd)}")

        os.makedirs(DATA_DIR, exist_ok=True)
        self.log_file = open(self.log_path, "w+", encoding="utf-8")
        self.proc = subprocess.Popen(cmd, stdout=self.log_file, stderr=subprocess.STDOUT, text=True)

        log_info(f"Waiting for stratum-observer HTTP/WS endpoint on port {self.http_port}...")
        for _ in range(40):
            if self.proc.poll() is not None:
                self.log_file.flush()
                self.log_file.seek(0)
                output = self.log_file.read()
                raise RuntimeError(f"stratum-observer exited prematurely (code {self.proc.returncode}):\n{output}")
            try:
                with socket.create_connection(("127.0.0.1", self.http_port), timeout=0.5):
                    log_pass(f"stratum-observer is listening on HTTP/WS port {self.http_port}!")
                    return
            except (ConnectionRefusedError, OSError):
                time.sleep(0.2)

        raise RuntimeError(f"stratum-observer failed to listen on port {self.http_port} within 8 seconds")

    def stop(self):
        if self.proc and self.proc.poll() is None:
            self.proc.terminate()
            try:
                self.proc.wait(timeout=3.0)
            except subprocess.TimeoutExpired:
                self.proc.kill()
        if self.log_file:
            self.log_file.close()

    def get_log(self) -> str:
        if self.log_file:
            self.log_file.flush()
            pos = self.log_file.tell()
            self.log_file.seek(0)
            data = self.log_file.read()
            self.log_file.seek(pos)
            return data
        if os.path.exists(self.log_path):
            with open(self.log_path, "r", encoding="utf-8") as f:
                return f.read()
        return ""
