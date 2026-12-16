#!/usr/bin/env python3
#
# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause

"""Build and sign the PPR and FLPR test firmware images used by the VPR DFU test.

Produces <out>/<core>_v<version>.signed.bin for both cores and versions 1 and 2, and a
corrupted copy of the PPR v2 image, <out>/ppr_v2_bad.signed.bin.
"""

import argparse
import os
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
SDK = HERE.parents[4]
PACKER = SDK / "nrf" / "subsys" / "dfu" / "dfu_target" / "vpr_image.py"
KEY = HERE / "keys" / "test_ecdsa_p256.pem"

CORES = {
    "ppr": {"board": "cpuppr", "shm": "0x2fc0fc00"},
    "flpr": {"board": "cpuflpr", "shm": "0x2f89bc00"},
}

HEADER_SIZE = 32


def run(cmd, **kwargs):
    print("+", " ".join(str(c) for c in cmd), flush=True)
    subprocess.run([str(c) for c in cmd], check=True, **kwargs)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--mode", choices=["ram", "xip"], required=True)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--board", default="nrf9251dk@0.5.0/nrf9251")
    args = parser.parse_args()

    out = args.out.resolve()
    out.mkdir(parents=True, exist_ok=True)

    for name, core in CORES.items():
        target = f"{args.board}/{core['board']}" + ("/xip" if args.mode == "xip" else "")

        for version in (1, 2):
            build = out / f"build_{name}_v{version}"
            run(["west", "build", "-b", target, "--no-sysbuild", "-d", build, "-p", "always",
                 HERE / "fw", "--",
                 f"-DCONFIG_TEST_FW_VERSION={version}",
                 f"-DCONFIG_TEST_FW_SHM_ADDR={core['shm']}"])

            signed = out / f"{name}_v{version}.signed.bin"
            run([sys.executable, PACKER, "--in", build / "zephyr" / "zephyr.bin", "--out",
                 signed, "--core", name, "--version", version, "--key", KEY])

    data = bytearray((out / "ppr_v2.signed.bin").read_bytes())
    data[HEADER_SIZE + 64] ^= 0xFF
    (out / "ppr_v2_bad.signed.bin").write_bytes(data)

    for f in sorted(out.glob("*.signed.bin")):
        print(f"{f.name}: {f.stat().st_size} bytes")


if __name__ == "__main__":
    os.environ.setdefault("ZEPHYR_BASE", str(SDK / "zephyr"))
    main()
