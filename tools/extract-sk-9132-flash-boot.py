#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-0BSD
"""Cut the flash-and-boot session out of a serial log.

The 9132's own registers were unreadable in the 7.3 line until
kernel-patches/7.3-local/280-sk-9132-nppt-console.patch put the console
at /sys/kernel/debug/zx279133-9132.  That patch is in the kernel
partition of the board now, so the console is not a RAM-only diagnostic
any more: it is what the shipped image carries.

This tool cuts out the one session that proves it: the write of the
kernel partition, the read-back of what was written, the cold boot out
of that flash, and the console the booted image puts on the filesystem.

The tool never talks to the board.

Usage:
    python tools/extract-sk-9132-flash-boot.py <serial.log> -o <evidence.txt>
"""

import argparse
import hashlib
import re
import sys
import zlib
from pathlib import Path

# The relay writes "=== >>> 12:34:56 something ===" into the log, and it
# writes one of them into the middle of a line of the kernel's own
# output, so the markers have to go before the text can be read.
MARKER_RE = re.compile(r"=== >>> .*? ===\n?")
SENT_RE = re.compile(r"=== >>> .*?sent:\s*(.*?)\s*===")

# The write of the kernel partition and the read-back of it.
WRITE_RE = re.compile(r"mtd write kernel (0x[0-9a-f]+) (0x[0-9a-f]+) "
                      r"(0x[0-9a-f]+)")
WRITTEN_RE = re.compile(r"Writing (\d+) byte\(s\) \((\d+) page\(s\)\)")
READBACK_RE = re.compile(r"mtd read kernel (0x[0-9a-f]+) (0x[0-9a-f]+) "
                         r"(0x[0-9a-f]+)")
# Every checksum the loader takes: the command and its answer.
CRC_CMD_RE = re.compile(r"crc32 (0x[0-9a-f]+) (0x[0-9a-f]+)")
CRC_OUT_RE = re.compile(r"crc32 for [0-9a-f]+ \.\.\. \S+ ==> ([0-9a-f]{8})")
MARKER_MK_RE = re.compile(r"mk=([A-Z]+-kernel)")

# The boot out of that flash.
BOOTCMD_RE = re.compile(r"bootcmd=(.+)")
IMAGE_NAME_RE = re.compile(r"Image Name:\s+(.+)")
DATA_SIZE_RE = re.compile(r"Data Size:\s+(\d+) Bytes")
CHECKSUM_RE = re.compile(r"Verifying Checksum \.\.\. (\w+)")
VERSION_RE = re.compile(r"^Linux version .+$", re.M)
CMDLINE_RE = re.compile(r"Kernel command line: (.+)$", re.M)
KAT_RE = re.compile(r"^.*IRQ KAT passed.*$", re.M)
ROOTFS_RE = re.compile(r"VFS: Mounted root .+$", re.M)
INIT_RE = re.compile(r"Run /sbin/init as init process", re.M)

# The console the booted image carries.
CONSOLE_FILE = "zx279133-9132"
TABLE_HEADER = "ERAM tables (id, base block, bits per entry)"
TABLE_ROW_RE = re.compile(r"^\s+0x([0-9a-f]{2})\s+(\d+)\s+(\d+)\s*$")

# The check on the erased partition: the loader reads back the first
# 4 KiB of the partition it is about to write, and those bytes have to
# be erased flash, so their checksum is the one of 4096 0xff bytes.
ERASE_WINDOW = 4096
ERASED_CRC32 = "%08x" % (zlib.crc32(b"\xff" * ERASE_WINDOW) & 0xFFFFFFFF)
# The partition is written in pages of 2048 bytes.
PAGE = 2048
# A uImage carries a 64 byte header in front of the payload.
UIMAGE_HEADER = 64

# What the flash script expected to write: the expectation record of
# tools/ubflash.sh, with the size and the checksum of every payload
# after it was padded out to whole pages.
KIT_IMAGE_RE = re.compile(r"^(\S+) raw=(\S+) padded=(\S+) rawcrc=(\S+) "
                          r"padcrc=([0-9a-f]{8})\s*$", re.M)
KIT_ERASE_RE = re.compile(r"^\S+ crc=([0-9a-f]{8})\s*$", re.M)


def _commands(text):
    """The commands the relay sent, in order, without the bookkeeping."""
    out = []
    for marker in SENT_RE.finditer(text):
        out.append(marker.group(1).strip())
    return out


def _checksums(body):
    """The loader's checksums: the command and the answer that follows."""
    out = []
    for match in CRC_CMD_RE.finditer(body):
        answer = CRC_OUT_RE.search(body, match.end())
        if answer:
            out.append((match.group(1), int(match.group(2), 16),
                        answer.group(1)))
    return out


def session(text):
    """The flash-and-boot session: what the board did, in its own words."""
    # The markers are cut out first: one of them sits in the middle of
    # a line of the kernel's own output.  The line endings go first, so
    # that what is left is one line per line of the board's own output.
    clean = text.replace("\r\n", "\n").replace("\r", "\n")
    clean = MARKER_RE.sub("", clean)

    writes = list(WRITE_RE.finditer(clean))
    if not writes:
        raise ValueError("the log never shows a write of the kernel partition")
    write = writes[-1]

    # The session starts at the check on the erased partition, which
    # comes before the write.
    start = write.start()
    for command in CRC_CMD_RE.finditer(clean):
        if command.start() < write.start():
            start = command.start()
    body = clean[start:]

    written = WRITTEN_RE.search(body)
    readbacks = list(READBACK_RE.finditer(body))
    if not readbacks:
        raise ValueError("the log never shows a read-back of the kernel")
    readback = readbacks[-1]

    erase_crc = None
    read_back_crc = None
    for address, length, crc in _checksums(body):
        if length == ERASE_WINDOW:
            erase_crc = crc
        if length == int(readback.group(3), 16):
            read_back_crc = crc

    marker = None
    for found in MARKER_MK_RE.finditer(body):
        marker = found.group(1)

    bootcmd = BOOTCMD_RE.search(body)
    image_name = IMAGE_NAME_RE.search(body)
    data_size = DATA_SIZE_RE.search(body)
    checksum = CHECKSUM_RE.search(body)
    version = VERSION_RE.search(body)
    cmdline = CMDLINE_RE.search(body)
    kat = KAT_RE.search(body)
    rootfs = ROOTFS_RE.search(body)
    init = INIT_RE.search(body)

    # The console: the file has to be there, and reading it has to print
    # the switch's own table list.
    console_listed = bool(re.search(r"^%s$" % re.escape(CONSOLE_FILE),
                                    body, re.M))
    console_read = None
    provider_hits = None
    write_command = None
    for command in _commands(text):
        if CONSOLE_FILE in command and ">" not in command:
            console_read = command
        if "/proc/crypto" in command and "grep -c" in command:
            # The answer is the line right after the echo of the command.
            # The relay wraps long lines, so the echo is found by its
            # first words and not by the whole command.
            probe = command[:40]
            at = clean.find(probe)
            if at >= 0:
                tail = clean[at:at + 400]
                for line in tail.splitlines():
                    line = line.strip()
                    if line.isdigit():
                        provider_hits = int(line)
                        break
        if "mtd write kernel" in command:
            write_command = command

    header = body.find(TABLE_HEADER)
    tables = []
    if header >= 0:
        for line in body[header + len(TABLE_HEADER):].splitlines():
            if not line.strip():
                continue
            match = TABLE_ROW_RE.match(line)
            if not match:
                break
            tables.append((int(match.group(1), 16), int(match.group(2)),
                           int(match.group(3))))

    return {
        "write_command": write_command or write.group(0),
        "written_bytes": int(written.group(1)) if written else None,
        "written_pages": int(written.group(2)) if written else None,
        "read_back_command": readback.group(0),
        "read_back_length": int(readback.group(3), 16),
        "read_back_crc32": read_back_crc,
        "erase_check_crc32": erase_crc,
        "erase_check_is_erased_flash": erase_crc == ERASED_CRC32,
        "partition_marker": marker,
        "bootcmd": bootcmd.group(1).strip() if bootcmd else None,
        "image_name": image_name.group(1).strip() if image_name else None,
        "image_data_size": int(data_size.group(1)) if data_size else None,
        "image_checksum": checksum.group(1) if checksum else None,
        "kernel_version": version.group(0).strip() if version else None,
        "cmdline": cmdline.group(1).strip() if cmdline else None,
        "kat": kat.group(0).strip() if kat else None,
        "rootfs": rootfs.group(0).strip() if rootfs else None,
        "init": init.group(0).strip() if init else None,
        "console_file_listed": console_listed,
        "console_read_command": console_read,
        "crypto_provider_hits": provider_hits,
        "eram_tables": tables,
    }


def kit_expectation(text):
    """What the flash script expected to write, from its own record."""
    images = {}
    for match in KIT_IMAGE_RE.finditer(text):
        images[match.group(1)] = {
            "raw": int(match.group(2), 16),
            "padded": int(match.group(3), 16),
            "rawcrc": match.group(4),
            "padcrc": match.group(5),
        }
    erase = KIT_ERASE_RE.search(text)
    return {"images": images,
            "erase_crc32": erase.group(1) if erase else None}


def matches(facts, expect):
    """Whether the flash in the board is the one that was expected."""
    if not expect:
        return None
    image = expect["images"].get("flash-uImage")
    if not image:
        return False
    if facts["written_bytes"] != image["padded"]:
        return False
    if facts["read_back_crc32"] != image["padcrc"]:
        return False
    if expect["erase_crc32"] and \
            facts["erase_check_crc32"] != expect["erase_crc32"]:
        return False
    return True


def check(facts, expect=None):
    """The claims the flashed image has to carry, each one checked."""
    problems = []
    if not facts["written_bytes"]:
        problems.append("the log does not say how much was written")
    if not facts["read_back_crc32"]:
        problems.append("the log has no read-back checksum")
    if not facts["erase_check_is_erased_flash"]:
        problems.append("the check on the erased partition is not the "
                        "checksum of erased flash")
    if facts["written_bytes"] != facts["read_back_length"]:
        problems.append("the read-back is not the length that was written")
    if facts["written_bytes"] % PAGE:
        problems.append("the written length is not a whole number of pages")
    if facts["image_checksum"] != "OK":
        problems.append("the loader did not accept the image checksum")
    if facts["partition_marker"] != "DONE-kernel":
        problems.append("the flashing script left the marker %r"
                        % facts["partition_marker"])
    if not facts["kat"] or "IRQ KAT passed" not in facts["kat"]:
        problems.append("the crypto self test did not pass")
    if "registered ecb-aes-zx279133" not in (facts["kat"] or ""):
        problems.append("the hardware provider was not registered")
    if not facts["rootfs"]:
        problems.append("the root filesystem was not mounted")
    if not facts["init"]:
        problems.append("the init process was not started")
    if not facts["console_file_listed"]:
        problems.append("the console file is not on the filesystem")
    if not facts["crypto_provider_hits"]:
        problems.append("the provider is not in /proc/crypto")
    if len(facts["eram_tables"]) < 40:
        problems.append("the console printed only %d tables"
                        % len(facts["eram_tables"]))
    if expect:
        image = expect["images"].get("flash-uImage")
        if not image:
            problems.append("the flash record has no expectation for the "
                            "kernel image")
        else:
            if facts["written_bytes"] != image["padded"]:
                problems.append("the board wrote %s bytes, the flash script "
                                "expected %s" % (facts["written_bytes"],
                                                 image["padded"]))
            if facts["read_back_crc32"] != image["padcrc"]:
                problems.append("the board read back %s, the flash script "
                                "expected %s" % (facts["read_back_crc32"],
                                                 image["padcrc"]))
        if expect["erase_crc32"] and \
                facts["erase_check_crc32"] != expect["erase_crc32"]:
            problems.append("the erased partition checked %s, the flash "
                            "script expected %s"
                            % (facts["erase_check_crc32"],
                               expect["erase_crc32"]))
    if problems:
        raise ValueError("; ".join(problems))


def render(facts, source, sha256, size, expect=None, kit_path=None):
    """The evidence file."""
    out = []
    out.append("# SK-D840N: the 9132 console in the board's flash, 2026-11-29")
    out.append("#")
    out.append("# The kernel partition of the board carries the uImage that")
    out.append("# has kernel-patches/7.3-local/280-sk-9132-nppt-console.patch")
    out.append("# in it, so the console at /sys/kernel/debug/zx279133-9132 is")
    out.append("# what the shipped image carries and not a RAM-only")
    out.append("# diagnostic.  This file is the first-hand record of the")
    out.append("# write, of the cold boot out of that flash, and of the")
    out.append("# console the booted image puts on the filesystem.")
    out.append("#")
    out.append("# Cut out of a serial log by tools/extract-sk-9132-flash-boot.py.")
    out.append("# source: %s" % source)
    out.append("# source sha256: %s" % sha256)
    out.append("# source bytes: %d" % size)
    out.append("#")
    out.append("# ---- the flash write ----")
    out.append("flash.write_command: %s" % facts["write_command"])
    out.append("flash.written_bytes: %s" % facts["written_bytes"])
    out.append("flash.written_pages: %s" % facts["written_pages"])
    out.append("flash.erase_check_crc32: %s" % facts["erase_check_crc32"])
    out.append("flash.erase_check_is_erased_flash: %s"
               % facts["erase_check_is_erased_flash"])
    out.append("flash.read_back_command: %s" % facts["read_back_command"])
    out.append("flash.read_back_length: %s" % facts["read_back_length"])
    out.append("flash.read_back_crc32: %s" % facts["read_back_crc32"])
    out.append("flash.partition_marker: %s" % facts["partition_marker"])
    out.append("#")
    if expect:
        image = expect["images"].get("flash-uImage", {})
        out.append("# ---- what the flash script expected to write ----")
        out.append("kit.source: %s" % kit_path)
        out.append("kit.image: flash-uImage")
        out.append("kit.padded_bytes: %s" % image.get("padded"))
        out.append("kit.padded_crc32: %s" % image.get("padcrc"))
        out.append("kit.erase_check_crc32: %s" % expect["erase_crc32"])
        out.append("kit.matches_the_board: %s" % matches(facts, expect))
        out.append("#")
    out.append("# ---- the cold boot out of that flash ----")
    out.append("boot.bootcmd: %s" % facts["bootcmd"])
    out.append("boot.image_name: %s" % facts["image_name"])
    out.append("boot.image_data_size: %s" % facts["image_data_size"])
    out.append("boot.image_checksum: %s" % facts["image_checksum"])
    out.append("boot.kernel_version: %s" % facts["kernel_version"])
    out.append("boot.cmdline: %s" % facts["cmdline"])
    out.append("boot.kat: %s" % facts["kat"])
    out.append("boot.crypto_provider_hits: %s" % facts["crypto_provider_hits"])
    out.append("boot.rootfs: %s" % facts["rootfs"])
    out.append("boot.init: %s" % facts["init"])
    out.append("boot.console_file_listed: %s" % facts["console_file_listed"])
    out.append("boot.console_read_command: %s" % facts["console_read_command"])
    out.append("#")
    out.append("# ---- the console's own table list, read from the flash ----")
    out.append(TABLE_HEADER)
    for table_id, base, bits in facts["eram_tables"]:
        out.append("  0x%02x   %6u  %3u" % (table_id, base, bits))
    out.append("")
    return "\n".join(out)


# The evidence file is a list of "key: value" lines and the table
# list.  These are the keys of it, and the field of session() each one
# is: the committed evidence has to go through the same checker as the
# log it was cut out of.
EVIDENCE_KEYS = {
    "flash.write_command": "write_command",
    "flash.written_bytes": "written_bytes",
    "flash.written_pages": "written_pages",
    "flash.read_back_command": "read_back_command",
    "flash.read_back_length": "read_back_length",
    "flash.read_back_crc32": "read_back_crc32",
    "flash.erase_check_crc32": "erase_check_crc32",
    "flash.erase_check_is_erased_flash": "erase_check_is_erased_flash",
    "flash.partition_marker": "partition_marker",
    "boot.bootcmd": "bootcmd",
    "boot.image_name": "image_name",
    "boot.image_data_size": "image_data_size",
    "boot.image_checksum": "image_checksum",
    "boot.kernel_version": "kernel_version",
    "boot.cmdline": "cmdline",
    "boot.kat": "kat",
    "boot.crypto_provider_hits": "crypto_provider_hits",
    "boot.rootfs": "rootfs",
    "boot.init": "init",
    "boot.console_file_listed": "console_file_listed",
    "boot.console_read_command": "console_read_command",
}
EVIDENCE_NUMBERS = ("written_bytes", "written_pages", "read_back_length",
                    "image_data_size", "crypto_provider_hits")
EVIDENCE_FLAGS = ("erase_check_is_erased_flash", "console_file_listed")


def parse_evidence(text):
    """The evidence file, as the record that session() would have made."""
    facts = {}
    tables = []
    kit = {}
    source_sha256 = None
    source_bytes = None
    in_tables = False
    for line in text.splitlines():
        line = line.rstrip("\r")
        if line.startswith("# source sha256: "):
            source_sha256 = line[len("# source sha256: "):].strip()
            continue
        if line.startswith("# source bytes: "):
            source_bytes = int(line[len("# source bytes: "):].strip())
            continue
        if line.strip() == TABLE_HEADER:
            in_tables = True
            continue
        if in_tables:
            match = TABLE_ROW_RE.match(line)
            if match:
                tables.append((int(match.group(1), 16), int(match.group(2)),
                               int(match.group(3))))
                continue
            in_tables = False
        if ":" not in line or line.startswith("#"):
            continue
        key, value = line.split(":", 1)
        key = key.strip()
        if key.startswith("kit."):
            kit[key[len("kit."):]] = value.strip()
            continue
        if key not in EVIDENCE_KEYS:
            continue
        field = EVIDENCE_KEYS[key]
        value = value.strip()
        if field in EVIDENCE_NUMBERS:
            facts[field] = int(value)
        elif field in EVIDENCE_FLAGS:
            facts[field] = value == "True"
        else:
            facts[field] = value
    facts["eram_tables"] = tables
    return {"facts": facts, "tables": tables, "kit": kit,
            "source_sha256": source_sha256, "source_bytes": source_bytes}


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=Path)
    parser.add_argument("-o", "--output", type=Path, required=True)
    parser.add_argument("--expect", type=Path,
                        help="the expectation record of tools/ubflash.sh")
    args = parser.parse_args(argv)
    raw = args.log.read_bytes()
    text = raw.decode("utf-8", errors="replace")
    expect = None
    if args.expect:
        expect = kit_expectation(
            args.expect.read_text(encoding="utf-8", errors="replace"))
    try:
        facts = session(text)
        check(facts, expect)
    except ValueError as exc:
        parser.exit(1, "9132 flash boot: %s\n" % exc)

    out = render(facts, args.log, hashlib.sha256(raw).hexdigest(), len(raw),
                 expect, args.expect)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(out, encoding="utf-8", newline="\n")
    print("wrote %s: %d tables, crc %s"
          % (args.output, len(facts["eram_tables"]), facts["read_back_crc32"]))
    return 0


if __name__ == "__main__":
    sys.exit(main())
