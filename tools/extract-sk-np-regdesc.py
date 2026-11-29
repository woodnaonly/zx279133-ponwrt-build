#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Decode the factory module's generated register description.

The factory driver carries a generated description of the switch's
registers in its .rodata: a pool of names and, next to them, the
numbers that describe each register.  Nothing in the module reads that
block, so the numbers it holds cannot be found any other way - and one
of them says where the AES port id field lives.

Usage:
    python tools/extract-sk-np-regdesc.py <np_133.ko> -o <out.txt>

The tool never talks to the board.
"""

import argparse
import hashlib
import struct
import sys
from pathlib import Path

# The block that holds the description, as a .rodata offset.
BLOCK_START = 0x12b00
BLOCK_END = 0x12f40


def sections(data):
    """The section headers, with their names."""
    e_shoff, = struct.unpack_from("<Q", data, 0x28)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 0x3a)
    out = []
    for index in range(e_shnum):
        off = e_shoff + index * e_shentsize
        fields = struct.unpack_from("<IIQQQQIIQQ", data, off)
        out.append(dict(name=fields[0], type=fields[1], addr=fields[3],
                       offset=fields[4], size=fields[5],
                       link=fields[6], info=fields[7]))
    strtab = out[e_shstrndx]
    for sec in out:
        end = data.index(b"\x00", strtab["offset"] + sec["name"])
        sec["sname"] = data[strtab["offset"] + sec["name"]:end].decode()
    return out


def _string(data, section, offset):
    base = section["offset"] + offset
    end = data.index(b"\x00", base)
    return data[base:end].decode()


def description(data):
    """The names of the block, each with the numbers that follow it."""
    secs = sections(data)
    rodata = [s for s in secs if s["sname"] == ".rodata"][0]
    strings = None
    for sec in secs:
        if sec["sname"].startswith(".rodata.str"):
            strings = sec
            break
    if strings is None:
        raise ValueError("the module has no string section")
    names = []
    for sec in secs:
        if not sec["sname"].startswith(".rela"):
            continue
        target = secs[sec["info"]]
        if target["sname"] != ".rodata":
            continue
        for index in range(sec["size"] // 24):
            r_offset, r_info, r_addend = struct.unpack_from(
                "<QQq", data, sec["offset"] + index * 24)
            if not BLOCK_START <= r_offset < BLOCK_END:
                continue
            if not 0 <= r_addend < strings["size"]:
                continue
            names.append((r_offset, _string(data, strings, r_addend)))
    names.sort()
    records = []
    for index, (vaddr, name) in enumerate(names):
        end = names[index + 1][0] if index + 1 < len(names) else BLOCK_END
        values = []
        for at in range(vaddr + 8, end, 4):
            if at + 4 > len(data):
                break
            value, = struct.unpack_from("<I", data,
                                         rodata["offset"] + at)
            values.append(value)
        records.append((vaddr, name, values))
    return records


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path, help="the factory np_133.ko")
    parser.add_argument("-o", "--output", type=Path,
                        help="where to write the decoded block")
    args = parser.parse_args(argv)
    raw = args.module.read_bytes()
    records = description(raw)
    header = [
        "# SK-D840N: the factory module's generated register description.",
        "#",
        "# Source module: %s" % args.module,
        "# Module md5:    %s" % hashlib.md5(raw).hexdigest(),
        "# Module sha256: %s" % hashlib.sha256(raw).hexdigest(),
        "#",
        "# The block is .rodata 0x%x..0x%x of the module.  Nothing in the" % (BLOCK_START, BLOCK_END),
        "# module reads it, so these numbers are only here.",
        "#",
        "# One line per name in the block: the name, the .rodata offset it",
        "# sits at, and the numbers that follow it, in order.",
        "#",
        "# Reproduce with:",
        "#   python tools/extract-sk-np-regdesc.py <this module>",
        "#       -o pon/np-133-register-description.txt",
        "#",
        "",
    ]
    body = []
    for vaddr, name, values in records:
        body.append("%-34s 0x%06x %s" % (name, vaddr,
                     " ".join("0x%08x" % value for value in values)))
    out = "\n".join(header + body) + "\n"
    if args.output:
        args.output.write_text(out, encoding="utf-8", newline="\n")
    else:
        sys.stdout.write(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
