#!/usr/bin/env python3
#
# Copyright (c) 2026 Nordic Semiconductor ASA
#
# SPDX-License-Identifier: LicenseRef-Nordic-5-Clause

"""Pack a PPR or FLPR binary into a VPR image for the DFU_TARGET_VPR target.

Layout (little endian), modelled on the MCUboot image container:

  header (32 bytes): magic "VPRI", hdr_size u16, core u8, reserved u8, img_size u32,
                     version u32, 16 bytes reserved (zero)
  payload (img_size bytes)
  TLV info: magic 0x6907 u16, total length u16 (including this info)
  TLV SHA256 (0x10): hash of header + payload
  TLV ECDSA (0x22):  DER ECDSA P-256 signature over header + payload (SHA-256)
"""

import argparse
import hashlib
import struct

from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec

MAGIC = 0x56505249
HDR_SIZE = 32
TLV_INFO_MAGIC = 0x6907
TLV_SHA256 = 0x10
TLV_ECDSA_SIG = 0x22
CORES = {"ppr": 0, "flpr": 1}


def tlv(tag, value):
    return struct.pack("<BBH", tag, 0, len(value)) + value


def pack(payload, core, version, key=None):
    header = struct.pack("<IHBBII16x", MAGIC, HDR_SIZE, core, 0, len(payload), version)
    assert len(header) == HDR_SIZE
    body = header + payload

    tlvs = tlv(TLV_SHA256, hashlib.sha256(body).digest())
    if key is not None:
        tlvs += tlv(TLV_ECDSA_SIG, key.sign(body, ec.ECDSA(hashes.SHA256())))

    return body + struct.pack("<HH", TLV_INFO_MAGIC, len(tlvs) + 4) + tlvs


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--in", dest="infile", required=True, help="Raw binary")
    parser.add_argument("--out", required=True, help="Output VPR image")
    parser.add_argument("--core", choices=CORES, required=True)
    parser.add_argument("--version", type=int, default=0)
    parser.add_argument("--key", help="PEM ECDSA P-256 private key; omit for a hash-only image")
    args = parser.parse_args()

    key = None
    if args.key:
        with open(args.key, "rb") as f:
            key = serialization.load_pem_private_key(f.read(), password=None)

    with open(args.infile, "rb") as f:
        payload = f.read()

    with open(args.out, "wb") as f:
        f.write(pack(payload, CORES[args.core], args.version, key))


if __name__ == "__main__":
    main()
