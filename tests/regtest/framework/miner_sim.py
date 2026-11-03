import subprocess
import os
from framework.constants import PROJECT_DIR, TCP_PORT, log_info, log_pass, log_fail

class SimulatedWsMiner:
    def __init__(self, port: int = TCP_PORT, ws_port: int = None, worker: str = "axe_regtest_01",
                 hashrate: int = None, solve_timeout: int = None):
        self.port = ws_port if ws_port is not None else port
        self.worker = worker
        self.hashrate = hashrate
        self.solve_timeout = solve_timeout
        self.bin_path = os.path.join(PROJECT_DIR, "build", "sl-miner-sim")

    def run_solve_cycle(self) -> bool:
        cmd = [
            self.bin_path,
            f"--port={self.port}",
            f"--worker={self.worker}"
        ]
        if self.hashrate:
            cmd.append(f"--hashrate={self.hashrate}")
        if self.solve_timeout:
            cmd.append(f"--solve-timeout={self.solve_timeout}")
        log_info(f"Running simulated miner: {' '.join(cmd)}")
        res = subprocess.run(cmd, capture_output=True, text=True)
        if res.returncode != 0:
            log_fail(f"Miner exited with code {res.returncode}:\n{res.stderr}\n{res.stdout}")
            return False

        for line in res.stdout.strip().split("\n"):
            log_info(f"  {line}")
        log_pass("Simulated miner completed registration, job receipt, and share submission cycle!")
        return True
