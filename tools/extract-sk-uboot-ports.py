#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Cut the board's own U-Boot session out of a serial log.

The 9132's trap manager answers "spa_port_attr_op help" with the complete
namespace the hardware uses: every MEMID (the block that owns a port) and
every port_attr_id (the attributes a port may carry).  It is the one place
where the board names its own ports, so it is the place where a crypto
engine port has to show up if one exists.

A serial log holds many sessions, so the session is picked by an anchor
command, and it runs from the first command of that session to the moment
the board is handed back to the system.  The relay's own bookkeeping
markers are removed; the board's own text is kept as it was.

Usage:
    python tools/extract-sk-uboot-ports.py <serial.log> -o <evidence.txt>

The tool never talks to the board.
"""

import argparse
import hashlib
import re
import sys
from pathlib import Path

# The relay writes "=== >>> 12:34:56 something ===" into the log, sometimes
# in the middle of a line the board is still printing.
MARKER_RE = re.compile(r"=== >>> .*? ===")
SENT_RE = re.compile(r"=== >>> .*?sent:\s*(.*?)\s*===")
# The loader banner that opens every session.
BANNER_RE = re.compile(r"^U-Boot .*$", re.M)
# The session ends when the operator hands the board back to the system.
STOP_COMMAND = "run bootcmd"
# The command that picks the session out of the log.
ANCHOR_COMMAND = "spa_port_attr_op help"


def _sent(marker):
    """The command of a bookkeeping marker, if it carries one."""
    match = SENT_RE.search(marker.group(0))
    return match.group(1).strip() if match else None


def _window(text, anchor):
    """The read-only part of one session: its first command to the hand-back."""
    markers = list(MARKER_RE.finditer(text))
    anchor_pos = None
    for marker in markers:
        command = _sent(marker)
        if command is not None and anchor in command:
            anchor_pos = marker.start()
    if anchor_pos is None:
        raise ValueError("the log never shows the anchor command %r" % anchor)
    banners = [m.start() for m in BANNER_RE.finditer(text)
                 if m.start() < anchor_pos]
    banner_pos = banners[-1] if banners else 0
    start = None
    for marker in markers:
        if marker.start() > banner_pos and _sent(marker) is not None:
            start = marker.start()
            break
    if start is None:
        raise ValueError("the session has no command in it")
    end = None
    for marker in markers:
        if marker.start() > anchor_pos and _sent(marker) == STOP_COMMAND:
            end = marker.start()
            break
    if end is None:
        raise ValueError("the log never shows the board being handed back")
    return start, end, markers


def _banner(text):
    """The loader version line, if the log has one."""
    for line in text.splitlines():
        if line.startswith("U-Boot "):
            return line.strip()
    return "unknown"


def extract(text, anchor=ANCHOR_COMMAND):
    """The board's own text of one session, and the commands that made it."""
    start, end, markers = _window(text, anchor)
    commands = [_sent(marker) for marker in markers
                if start <= marker.start() < end]
    commands = [command for command in commands if command is not None]
    # The interrupt stream sends a space to stop the autoboot.  Those
    # spaces and the "Unknown command" answers they produce are the
    # harness, not the board.
    commands = [command for command in commands if command.strip() != "u"]
    board_text = MARKER_RE.sub("\n", text[start:end])
    lines = [line.rstrip() for line in board_text.splitlines()]
    lines = [line for line in lines
             if line.strip() != "u"
             and line.strip() != "Unknown command 'u' - try 'help'"]
    while lines and not lines[0].strip():
        lines.pop(0)
    while lines and not lines[-1].strip():
        lines.pop()
    return lines, commands, _banner(text)


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path, help="the serial log to read")
    parser.add_argument("-o", "--output", type=Path,
                        help="where to write the evidence file")
    parser.add_argument("--anchor", default=ANCHOR_COMMAND,
                        help="the command that picks the session")
    args = parser.parse_args(argv)
    raw = args.log.read_bytes()
    text = raw.decode("utf-8", "replace")
    lines, commands, banner = extract(text, args.anchor)
    header = [
        "# SK-D840N: the board's own U-Boot session, read out of the board.",
        "#",
        "# Source log:  %s" % args.log,
        "# Log size:    %d bytes" % len(raw),
        "# Log sha256:  %s" % hashlib.sha256(raw).hexdigest(),
        "# Loader:      %s" % banner,
        "#",
        "# The lines below are the board's own output.  The relay's own",
        "# bookkeeping markers are removed; nothing else is edited.  The",
        "# commands that were sent, in order:",
    ]
    header += ["#   %s" % command for command in commands]
    header += [
        "#",
        "# Reproduce with:",
        "#   python tools/extract-sk-uboot-ports.py <this log>",
        "#       -o pon/uboot-port-namespace-20261129.txt",
        "#",
        "",
    ]
    body = "\n".join(lines) + "\n"
    out = "\n".join(header) + body
    if args.output:
        args.output.write_text(out, encoding="utf-8", newline="\n")
    else:
        sys.stdout.write(out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
