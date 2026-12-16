#!/usr/bin/env python3
"""Compute Audiokinetic Wwise FNV-1-32 IDs (matching AK::SoundEngine::GetIDFromString)
and inspect .bnk BKHD headers for EDMP (Elite Dangerous Music Player).

Usage:
    python3 scripts/wwise_fnv1.py Master_Audio_Bus Play_CustomMusic
    python3 scripts/wwise_fnv1.py --bnk path/to/Init.bnk
"""

import argparse
import struct
import sys
from pathlib import Path

FNV1_32_BASIS = 0x811C9DC5
FNV1_32_PRIME = 0x01000193


def wwise_fnv1_32(name: str) -> int:
    """Wwise GetIDFromString: lowercase ASCII + 32-bit FNV-1 (multiply then XOR)."""
    h = FNV1_32_BASIS
    try:
        raw = name.lower().encode("ascii")
    except UnicodeEncodeError as exc:
        raise ValueError(f"Wwise ID name must be ASCII: {name!r}") from exc
    for b in raw:
        h = (h * FNV1_32_PRIME) & 0xFFFFFFFF
        h ^= b
    return h


def inspect_bnk_header(path: Path) -> None:
    data = path.read_bytes()
    if len(data) < 16 or data[:4] != b"BKHD":
        raise ValueError(f"{path} does not start with a valid BKHD chunk")
    chunk_size, bank_gen_version, bank_id = struct.unpack_from("<III", data, 4)
    if chunk_size < 8 or len(data) < 8 + chunk_size:
        raise ValueError(
            f"{path} has truncated or invalid BKHD chunk_size={chunk_size} (file_size={len(data)})"
        )
    print(f"File:                {path}")
    print(f"BKHD Chunk Size:     {chunk_size} bytes")
    print(f"BankGeneratorVersion:{bank_gen_version} (0x{bank_gen_version:08X})")
    print(f"SoundBank ID:        {bank_id} (0x{bank_id:08X})")


def main() -> int:
    parser = argparse.ArgumentParser(description="EDMP Wwise FNV-1-32 ID & BKHD inspector")
    parser.add_argument("names", nargs="*", help="Event/Bus/RTPC/State names to hash")
    parser.add_argument("--bnk", type=Path, help="Inspect BKHD header of a .bnk file")
    args = parser.parse_args()

    if args.bnk:
        inspect_bnk_header(args.bnk)
    for name in args.names:
        wid = wwise_fnv1_32(name)
        print(f"{name:<36} -> {wid:>10}  (0x{wid:08X})")
    if not args.bnk and not args.names:
        parser.print_help()
    return 0


if __name__ == "__main__":
    sys.exit(main())
