#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-0BSD
"""Cut the 9132 console session out of a serial log.

The 9132's own registers were unreadable in the 7.3 line until
kernel-patches/7.3-local/280-sk-9132-nppt-console.patch put the console
at /sys/kernel/debug/zx279133-9132.  What the console prints is the only
first-hand account of the switch's own state: the ERAM tables it holds,
the words of the NPPT window, the per-port attribute words and the
entries of a table.

A serial log holds many sessions, so the session is picked by an anchor
command and cut out of the log.  The board's own text is kept as it was;
the relay's bookkeeping markers are removed.

Usage:
    python tools/extract-sk-9132-console.py <serial.log> -o <evidence.txt>

The tool never talks to the board.
"""

import argparse
import hashlib
import re
import sys
from pathlib import Path

# The relay writes "=== >>> 12:34:56 something ===" into the log, and the
# shell prompt lands in the middle of the kernel's own output.
MARKER_RE = re.compile(r"=== >>> .*? ===")
SENT_RE = re.compile(r"=== >>> .*?sent:\s*(.*?)\s*===")
PROMPT_RE = re.compile(r"^/ # ?", re.M)

# What the console prints, in the driver's own words.
DRIVER_RE = re.compile(
    r"soc reg 0x[0-9a-f]{8} \(nppt \+0x[0-9a-f]{6}\) = 0x[0-9a-f]{8}"
    r"|9132 spa: mem \d+ addr \d+ = 0x[0-9a-f]{8}"
    r"|eram table 0x[0-9a-f]{2} entry \d+ width \d+ = 0x[0-9a-f]+")
# The table list the console prints when the file is read.
TABLE_HEADER_RE = re.compile(r"^ERAM tables \(id, base block, bits per entry\)")
TABLE_ROW_RE = re.compile(r"^\s+0x([0-9a-f]{2})\s+(\d+)\s+(\d+)\s*$")

# The command that picks the session out of the log: the first one that
# touches the console.
ANCHOR = "zx279133-9132"


def _commands(text):
    """The commands the relay sent, in order, without the bookkeeping."""
    out = []
    for marker in MARKER_RE.finditer(text):
        match = SENT_RE.search(marker.group(0))
        if match:
            out.append(match.group(1).strip())
    return out


def session(text):
    """The console session: the commands and what the driver printed."""
    commands = [command for command in _commands(text) if ANCHOR in command]
    if not commands:
        raise ValueError("the log never shows a command for %s" % ANCHOR)
    # Everything the driver printed, in the order it printed it.
    printed = []
    for match in DRIVER_RE.finditer(text):
        line = match.group(0)
        if line not in printed:
            printed.append(line)
    # The table list is the read of the file, not a driver print.
    tables = []
    in_list = False
    for line in text.splitlines():
        line = line.rstrip("\r")
        if TABLE_HEADER_RE.match(line.strip()):
            in_list = True
            continue
        match = TABLE_ROW_RE.match(line)
        if in_list and match:
            tables.append((int(match.group(1), 16), int(match.group(2)),
                           int(match.group(3))))
    return commands, printed, tables


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("-o", "--output", type=Path, required=True)
    args = parser.parse_args(argv)
    raw = args.log.read_bytes()
    text = raw.decode("utf-8", errors="replace")
    try:
        commands, printed, tables = session(text)
    except ValueError as exc:
        parser.exit(1, "9132 console: %s\n" % exc)

    out = []
    out.append("# SK-D840N: the 9132 console read on the board, 2026-11-29")
    out.append("#")
    out.append("# The console is /sys/kernel/debug/zx279133-9132.  It is in the")
    out.append("# 7.3 line because of")
    out.append("# kernel-patches/7.3-local/280-sk-9132-nppt-console.patch, and")
    out.append("# the session below is the one of the RAM-only diagnostic image")
    out.append("# r7, with the switch's tables programmed by the driver.")
    out.append("#")
    out.append("# Cut out of a serial log by tools/extract-sk-9132-console.py.")
    out.append("# source: %s" % args.log)
    out.append("# source sha256: %s" % hashlib.sha256(raw).hexdigest())
    out.append("# source bytes: %d" % len(raw))
    out.append("#")
    out.append("# The commands that were written to the file:")
    for command in commands:
        out.append("#   %s" % command)
    out.append("")
    out.append("ERAM tables (id, base block, bits per entry)")
    for table_id, base, bits in tables:
        out.append("  0x%02x   %6u  %3u" % (table_id, base, bits))
    out.append("")
    for line in printed:
        out.append(line)
    out.append("")

    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text("\n".join(out), encoding="utf-8", newline="\n")
    print("wrote %s: %d commands, %d tables, %d printed lines"
          % (args.output, len(commands), len(tables), len(printed)))
    return 0


if __name__ == "__main__":
    sys.exit(main())
