import os
import signal
import socket
import subprocess
import time
from framework.constants import DATA_DIR, log_info, log_pass


class FramedDaemon:
    """Manages a Stratum Local framed-protocol daemon for regtest runs."""

    def __init__(self, name: str, bin_path: str, args: list, ready_port: int):
        self.name = name
        self.bin_path = bin_path
        self.args = args
        self.ready_port = ready_port
        self.proc = None
        self.log_path = os.path.join(DATA_DIR, f"{name}-{ready_port}.log")
        self.log_file = None

    def start(self, timeout: float = 15.0):
        os.makedirs(DATA_DIR, exist_ok=True)
        cmd = [self.bin_path] + self.args
        log_info(f"Launching {self.name}: {' '.join(cmd)}")
        self.log_file = open(self.log_path, "w+", encoding="utf-8")
        self.proc = subprocess.Popen(
            cmd, stdout=self.log_file, stderr=subprocess.STDOUT, text=True)

        deadline = time.time() + timeout
        while time.time() < deadline:
            if self.proc.poll() is not None:
                raise RuntimeError(
                    f"{self.name} exited prematurely (code {self.proc.returncode}):\n{self.get_log()}")
            try:
                with socket.create_connection(("127.0.0.1", self.ready_port), timeout=0.5):
                    log_pass(f"{self.name} is listening on port {self.ready_port}")
                    return
            except OSError:
                time.sleep(0.2)

        raise RuntimeError(f"{self.name} failed to listen on port {self.ready_port}")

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

    def wait_for_log(self, needle: str, timeout: float = 20.0) -> bool:
        deadline = time.time() + timeout
        while time.time() < deadline:
            if needle in self.get_log():
                return True
            time.sleep(0.2)
        return False

    def print_log_tail(self, limit: int = 3000):
        log = self.get_log()
        if log:
            print(f"--- {self.name} log tail ---\n{log[-limit:]}\n---------------------------")

    def stop(self):
        if not self.proc:
            return
        log_info(f"Stopping {self.name}...")
        self.proc.send_signal(signal.SIGINT)
        try:
            self.proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.proc.kill()
            self.proc.wait()
        if self.log_file and not self.log_file.closed:
            self.log_file.close()
        self.proc = None
