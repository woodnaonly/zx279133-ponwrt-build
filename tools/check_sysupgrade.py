#!/usr/bin/env python3
"""Validate the native SK-D840N sysupgrade; export, never rewrap, its bytes.

Native OpenWrt owns the metadata/signatures. Keeping the original image intact
and deriving the maintenance files from it prevents two kernel pipelines from
shipping different compression streams again.
"""
import argparse
import gzip
import hashlib
import json
from pathlib import Path
import re
import shutil
import struct
import subprocess
import zlib

from sk_layout import inspect_layout

BOARD = "skyworth_sk-d840n"
PREFIX = "sysupgrade-" + BOARD
BANNER = re.compile(rb"Linux version ([0-9][^\x00\s]*)")
LIMITS = {"kernel": 8 * 1024 * 1024, "dtb": 1024 * 1024,
          "root": 241 * 1024 * 1024}
MAIN_IMAGE = "immortalwrt-sk-d840n-sysupgrade.bin"
EXPORTS = {"kernel": "flash-uImage", "dtb": "flash-dtb.bin",
           "root": "flash-rootfs.jffs2"}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def crc32_linux(data):
    """Linux/JFFS2 crc32(0, data): initial zero, no final complement."""
    return (zlib.crc32(data, 0xFFFFFFFF) ^ 0xFFFFFFFF) & 0xFFFFFFFF


def _octal(field, label):
    digits = False
    ended = False
    value = 0
    for byte in field:
        if byte in (0, 32):
            if digits:
                ended = True
            continue
        require(not ended and 48 <= byte <= 55, f"invalid tar {label}")
        value = value * 8 + (byte - 48)
        digits = True
    require(digits, f"invalid tar {label}")
    return value


def _parse_tar(data, end):
    """Parse an uncompressed ustar sysupgrade tar strictly matching package.c."""
    blobs = {}
    dir_seen = 0
    pos = 0
    view = memoryview(data)
    while pos <= end and end - pos >= 512:
        header = data[pos:pos + 512]
        if header == bytes(512):
            require(end - pos >= 1024 and view[pos:end].tobytes() == bytes(end - pos),
                    "truncated/concatenated tar end")
            require(set(blobs) == {"CONTROL", *LIMITS}, "missing sysupgrade members")
            return blobs
        saved = _octal(header[148:156], "checksum")
        actual = sum(header[:148]) + 8 * 32 + sum(header[156:512])
        require(saved == actual, "tar header checksum mismatch")
        require(header[257:262] == b"ustar" and header[262] in (0, 32) and
                header[345:500] == bytes(155) and header[157:257] == bytes(100),
                "unsupported tar format/prefix/link (no PAX/GNU extensions)")
        nul = header.find(0, 0, 100)
        require(0 < nul < 100 and header[nul:100] == bytes(100 - nul),
                "invalid tar name/size")
        member_name = header[:nul].decode("ascii", "strict")
        size = _octal(header[124:136], "size")
        typeflag = header[156]
        pos += 512
        require(size <= end - pos, "truncated archive payload")
        if member_name in (PREFIX, PREFIX + "/"):
            require(dir_seen == 0 and typeflag == ord("5") and size == 0,
                    "duplicate/invalid archive directory")
            dir_seen += 1
        else:
            name = member_name.removeprefix(PREFIX + "/")
            require(member_name == PREFIX + "/" + name and
                    name in {"CONTROL", *LIMITS},
                    "unexpected archive member: " + member_name)
            require(typeflag in (0, ord("0")), "not a regular file: " + name)
            require(name not in blobs, "duplicate member: " + name)
            capacity = LIMITS.get(name, 4096)
            require(0 < size <= capacity,
                    f"{name}: size={size} capacity={capacity}: empty or oversized")
            blobs[name] = data[pos:pos + size]
        padded = (size + 511) & ~511
        require(padded <= end - pos and
                data[pos + size:pos + padded] == bytes(padded - size),
                "truncated/nonzero tar padding")
        pos += padded
    raise ValueError("tar has no complete end marker")


def _fwtool_metadata(data):
    """Read fwtool's trailer chain, including any native signature chunk.

    fwtool's CRC starts at ~0 and has no final xor, unlike zlib's API. It
    covers the whole image preceding each 16-byte trailer, not just its JSON.
    This checks integrity, not the cryptographic validity of a signature.
    """
    end = len(data)
    signed = False
    chunks = 0
    while end >= 16 and chunks < 4:
        chunks += 1
        magic, crc, kind, reserved, size = struct.unpack(">IIB3sI", data[end - 16:end])
        require(magic == 0x46577830 and reserved == bytes(3),
                "missing fwtool metadata trailer")
        require(16 <= size <= end, "invalid fwtool chunk size")
        actual = zlib.crc32(memoryview(data)[:end - 16]) ^ 0xFFFFFFFF
        require(actual == crc, "fwtool CRC mismatch")
        start = end - size
        if kind == 1:
            chunk = data[start:end - 16]
            require(len(chunk) >= 8 and chunk[:8] == bytes(8),
                    "invalid fwtool metadata header")
            metadata = json.loads(chunk[8:])
            require(metadata.get("metadata_version") == "1.1",
                    "unsupported fwtool metadata version")
            require(metadata.get("compat_version", "1.0") == "1.0",
                    "unexpected compatibility version")
            require({"skyworth,sk-d840n", "zte,133"}.issubset(
                metadata.get("supported_devices", [])),
                "missing SK-D840N compatibility identifiers")
            version = metadata.get("version", {})
            require(version.get("board") == BOARD and
                    version.get("target") == "zte/zx279133",
                    "wrong board/target in fwtool metadata")
            return metadata, signed, start
        require(kind == 0 and size <= 65536, "unknown fwtool chunk type")
        signed = True
        end = start
    raise ValueError("missing fwtool metadata")


def fwtool_metadata(data):
    metadata, signed, _ = _fwtool_metadata(data)
    return metadata, signed


def inspect_kernel(data, raw_kernel=None):
    require(len(data) >= 64, "truncated uImage header")
    fields = struct.unpack(">7I4B32s", data[:64])
    magic, hcrc, _, size, load, entry, dcrc, os_, arch, kind, comp, _ = fields
    require(magic == 0x27051956, "kernel is not a legacy uImage")
    require((os_, arch, kind, comp) == (5, 22, 2, 1),
            "kernel must be an ARM64 Linux gzip uImage")
    require(load == entry == 0x80200000, "wrong uImage load/entry address")
    require(len(data) == 64 + size, "uImage declared size does not match file")
    header = data[:4] + bytes(4) + data[8:64]
    require(zlib.crc32(header) == hcrc, "uImage header CRC mismatch")
    payload = data[64:]
    require(zlib.crc32(payload) == dcrc, "uImage data CRC mismatch")
    raw = gzip.decompress(payload)
    require(bool(raw), "empty decompressed kernel")
    if raw_kernel is not None:
        require(raw == Path(raw_kernel).read_bytes(),
                "uImage does not decompress to the built raw Image")
    # Which kernel this is.  The report travels with the release, so the gate
    # that stands in front of the flash can compare the image against the
    # release's own statement instead of against a version written into the
    # gate: a gate that says "6.18.38" refuses the 7.3 image, and one that
    # says "7.3.4" refuses the release line's image.  The banner is the same
    # string the running system reports as uname -r.
    #
    # A banner that is not there is not damage: a synthetic image has none.
    # But it does mean the version is unknown, and the report says so
    # instead of guessing at one.  Two different consumers read this field
    # and they want different things: the flash gate falls back to the
    # vendor-kernel check alone when there is no version to compare with,
    # and the release line's own export step demands that the version is
    # there - a release whose report cannot name its kernel cannot be
    # compared against anything.
    match = BANNER.search(raw)
    version = match.group(1).decode("utf-8", "replace") if match else None
    return {"raw_bytes": len(raw), "raw_sha256": hashlib.sha256(raw).hexdigest(),
            "version": version, "version_known": match is not None}


def inspect_image(image, raw_kernel=None):
    data = Path(image).read_bytes()
    metadata, signed, tar_end = _fwtool_metadata(data)
    blobs = _parse_tar(data, tar_end)
    require(blobs["CONTROL"] == ("BOARD=" + BOARD + "\n").encode(),
            "wrong CONTROL board")
    kernel = inspect_kernel(blobs["kernel"], raw_kernel)
    dtb = blobs["dtb"]
    layout = inspect_layout(dtb)
    root = blobs["root"]
    require(len(root) <= layout["root_bytes"], "root image exceeds DTB capacity")
    require(len(root) >= 12 and root[:2] == bytes.fromhex("8519"),
            "root is not a little-endian JFFS2 image")
    totlen, hdr_crc = struct.unpack_from("<II", root, 4)
    require(12 <= totlen <= len(root) and crc32_linux(root[:8]) == hdr_crc,
            "invalid JFFS2 first-node header/CRC")
    report = {"image": str(image), "sizes": {k: len(blobs[k]) for k in LIMITS},
              "kernel": kernel, "metadata": metadata,
              "native_signature_present": signed, "layout": layout}
    return blobs, report


def export_image(image, directory, blobs):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    for name, filename in EXPORTS.items():
        target = directory / filename
        target.write_bytes(blobs[name])
        require(target.read_bytes() == blobs[name], "export mismatch: " + filename)
    source = Path(image).resolve()
    for filename in (MAIN_IMAGE, "flash-sysupgrade.bin"):
        target = directory / filename
        if source != target.resolve():
            shutil.copyfile(source, target)
        require(target.read_bytes() == source.read_bytes(),
                "sysupgrade copy mismatch: " + filename)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--image", type=Path)
    source.add_argument("--source-dir", type=Path)
    parser.add_argument("--raw-kernel", type=Path)
    parser.add_argument("--export-dir", type=Path)
    parser.add_argument("--fwtool", type=Path,
                        help="also cross-check metadata with native host fwtool")
    args = parser.parse_args()
    try:
        image = args.image
        if args.source_dir:
            matches = sorted(args.source_dir.glob("*skyworth_sk-d840n-jffs2-128k-sysupgrade.bin"))
            require(len(matches) == 1,
                    f"expected one SK-D840N jffs2-128k sysupgrade, found {len(matches)}")
            image = matches[0]
        blobs, report = inspect_image(image, args.raw_kernel)
        if args.fwtool:
            result = subprocess.run([str(args.fwtool), "-i", "-", str(image)],
                                    check=True, capture_output=True)
            require(json.loads(result.stdout) == report["metadata"],
                    "native fwtool metadata disagrees with trailer parser")
        if args.export_dir:
            export_image(image, args.export_dir, blobs)
        print(json.dumps(report, indent=2))
        return 0
    except (ValueError, UnicodeError, OSError, EOFError,
            subprocess.CalledProcessError) as error:
        parser.exit(1, f"sysupgrade: {error}\n")


if __name__ == "__main__":
    raise SystemExit(main())
