#!/usr/bin/env python3
"""
Master runner for all Stratum Local regtest integration tests.
"""

import sys
import subprocess
import os

import time

REGTEST_DIR = os.path.dirname(os.path.abspath(__file__))

TESTS = [
    "01_solo_mining_regtest.py",
    "02_adversarial_and_policy_guards.py",
    "03_vardiff_retargeting.py",
    "04_sv1_bridge_regtest.py",
    "05_json_observability_regtest.py",
    "06_inconclusive_handling_regtest.py",
    "07_pool_regtest.py",
    "08_tag_regtest.py",
    "09_sld_regtest.py",
    "10_router_offchain_guard_regtest.py",
]

def main():
    print("======================================================================")
    print(" Running Stratum Local Regtest Integration Test Suite                 ")
    print("======================================================================\n")

    for test in TESTS:
        path = os.path.join(REGTEST_DIR, test)
        print(f"\n>>> Running: {test} <<<\n")
        res = subprocess.run([sys.executable, path])
        if res.returncode != 0:
            print(f"\n[FAILED] {test} failed with exit code {res.returncode}")
            sys.exit(res.returncode)
        time.sleep(1.0)

    print("\n======================================================================")
    print(" 🎉 ALL STRATUM LOCAL REGTEST INTEGRATION TESTS PASSED 100%! 🎉       ")
    print("======================================================================\n")

if __name__ == "__main__":
    main()
