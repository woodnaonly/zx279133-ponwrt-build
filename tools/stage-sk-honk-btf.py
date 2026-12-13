#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Generate and validate a detached raw BTF file from a built vmlinux."""
import argparse
import hashlib
import os
from pathlib import Path
import struct
import subprocess
import sys

REQUIRED_TYPES = (
    b'sk_buff\x00',
    b'task_struct\x00',
    b'net_device\x00',
    b'bpf_sock\x00',
    b'sock\x00',
)


def validate_btf(path: Path) -> tuple[int, int, int]:
    raw = path.read_bytes()
    if len(raw) < 24:
        raise ValueError(f'BTF file too short ({len(raw)} bytes): {path}')
    magic, ver, flags, hdr_len, type_off, type_len, str_off, str_len = struct.unpack(
        '<HBBIIIII', raw[:24]
    )
    if magic != 0xEB9F or ver != 1 or hdr_len < 24:
        raise ValueError(
            f'invalid raw BTF header magic={hex(magic)} ver={ver} hdr_len={hdr_len}'
        )
    str_start = hdr_len + str_off
    str_end = str_start + str_len
    if str_end > len(raw):
        raise ValueError(f'truncated raw BTF string table ({str_end} > {len(raw)})')
    strtab = raw[str_start:str_end]
    missing = [sym.decode().rstrip('\x00') for sym in REQUIRED_TYPES if sym not in strtab]
    if missing:
        raise ValueError(f'raw BTF missing expected kernel types: {missing}')
    return len(raw), type_len, str_len


def main(argv=None) -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--vmlinux', required=True, type=Path, help='full-DWARF vmlinux ELF')
    parser.add_argument('--pahole', type=Path, default=None, help='pahole executable (v1.26+)')
    parser.add_argument('--openwrt', type=Path, default=None, help='OpenWrt tree to build host pahole if --pahole is omitted')
    parser.add_argument('--out', required=True, type=Path, help='output raw BTF path')
    parser.add_argument('--jobs', type=int, default=os.cpu_count() or 2, help='pahole worker count')
    args = parser.parse_args(argv)

    if not args.vmlinux.is_file():
        parser.error(f'missing vmlinux: {args.vmlinux}')

    pahole = args.pahole
    if pahole is None:
        if args.openwrt is None:
            parser.error('specify either --pahole or --openwrt')
        pahole = args.openwrt / 'staging_dir/host/bin/pahole'
        if not pahole.is_file():
            build_res = subprocess.run(
                ['make', '-C', str(args.openwrt), 'tools/dwarves/compile', f'-j{max(1, args.jobs)}'],
                check=False,
            )
            if build_res.returncode != 0:
                return build_res.returncode

    if not pahole.is_file():
        parser.error(f'missing pahole: {pahole}')

    args.out.parent.mkdir(parents=True, exist_ok=True)
    tmp = args.out.with_suffix(args.out.suffix + '.tmp')
    if tmp.exists():
        tmp.unlink()

    cmd = [
        str(pahole),
        f'-j{max(1, args.jobs)}',
        '--btf_features=encode_force,var,float,enum64,decl_tag,type_tag,optimized_func,consistent_func',
        '--btf_encode_detached',
        str(tmp),
        str(args.vmlinux),
    ]
    res = subprocess.run(cmd, capture_output=True, text=True)
    if res.returncode != 0:
        sys.stderr.write(res.stdout)
        sys.stderr.write(res.stderr)
        return res.returncode

    total, type_len, str_len = validate_btf(tmp)
    os.chmod(tmp, 0o644)
    tmp.replace(args.out)
    digest = hashlib.sha256(args.out.read_bytes()).hexdigest()
    print(
        f'Staged external raw BTF: {args.out} ({total} B, type={type_len}, '
        f'str={str_len}, sha256={digest})'
    )
    return 0


if __name__ == '__main__':
    raise SystemExit(main())
