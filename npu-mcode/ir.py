# SPDX-License-Identifier: GPL-2.0-only
"""Symbolic IR, container parser/packer, and relocator for ZX279133 PPU microcode."""

from __future__ import annotations

from dataclasses import dataclass, field
import hashlib
from pathlib import Path
import struct
from typing import Any
import zlib

from . import npisa

EXPECTED_SIZE = 103456
EXPECTED_MAGIC = 0xFFFFAAAA
EXPECTED_INST_NUM = 12288
HIGH_WORDS = 80
MAX_MAIN_WORDS = EXPECTED_INST_NUM - HIGH_WORDS
IDLE_FILL = 0x0018000000000040

TAG_DUP = 0xCCCCCCCC
TAG_PORT_FLOW = 0xBBBBBBBB
TAG_PKT_TYPE = 0xBDBDBDBD
TAG_SKIP = 0xDDDDDDDD
TAG_VERSION = 0xAAAAAAAA

BASELINE_CRC32 = 0xC839B946
BASELINE_SHA256 = (
    "251acd2858aa1486dac66386842285a3e4aef55a5335891da5d595b937084db0"
)
BASELINE_FIRST = 5166
BASELINE_VERSION_MAJOR = 0x10108
BASELINE_VERSION_MINOR = 0x31BA6A03


def crc32_mcode(data: bytes) -> int:
    """Compute the reflected CRC-32/ISO-HDLC matching kernel crc32_le(~0U, ...) ^ ~0U."""
    return zlib.crc32(data) & 0xFFFFFFFF


@dataclass
class Insn:
    """One symbolic PPU instruction slot in the main program."""

    text: str
    labels: list[str] = field(default_factory=list)
    orig_pc: int | None = None
    comment: str = ""
    origin_pass: str = "baseline"
    reloc_imm_label: str | None = None


@dataclass
class TrailerRecord:
    """One tagged record in the 5,136-byte microcode trailer."""

    tag: int
    raw: bytes
    target_label: str | None = None
    kind: str = "raw"
    entry_index: int | None = None


@dataclass
class Program:
    """Lossless symbolic representation of a ZX279133 PPU microcode container."""

    magic: int
    header_word4: int
    inst_num: int
    insns: list[Insn]
    high_words: list[int]
    trailer: list[TrailerRecord]
    version_major: int
    version_minor: int
    version_extra: int
    baseline_dispatch_count: int
    applied_passes: list[str] = field(default_factory=list)
    features: dict[str, Any] = field(default_factory=dict)

    @classmethod
    def from_blob(cls, data: bytes) -> "Program":
        """Parse a 103,456-byte PPU microcode container into symbolic IR."""
        if len(data) != EXPECTED_SIZE:
            raise ValueError(
                f"unexpected microcode blob size: {len(data)} != {EXPECTED_SIZE}"
            )
        magic, word4, inst_num, first = struct.unpack_from(">4I", data, 0)
        if magic != EXPECTED_MAGIC:
            raise ValueError(f"bad microcode magic: {magic:#010x}")
        if inst_num != EXPECTED_INST_NUM:
            raise ValueError(
                f"unexpected inst_num: {inst_num} != {EXPECTED_INST_NUM}"
            )
        if not (0 < first <= MAX_MAIN_WORDS):
            raise ValueError(f"invalid main length first={first}")

        main_words = list(struct.unpack_from(f">{first}Q", data, 16))
        gap_count = MAX_MAIN_WORDS - first
        gap_words = struct.unpack_from(f">{gap_count}Q", data, 16 + first * 8)
        for i, word in enumerate(gap_words):
            if word != IDLE_FILL:
                raise ValueError(
                    f"non-idle word {word:#018x} in gap at PC {first + i}"
                )

        high_words = list(
            struct.unpack_from(
                f">{HIGH_WORDS}Q", data, 16 + MAX_MAIN_WORDS * 8
            )
        )

        # Decode all main instructions and collect every branch/call/loop target.
        decoded: list[tuple[Any, dict[str, Any]]] = []
        referenced_pcs: set[int] = set()
        for pc, word in enumerate(main_words):
            fmt, fields = npisa.decode(word, pc)
            if fmt is None:
                raise ValueError(
                    f"undecodable instruction in main program at PC {pc}: {word:#018x}"
                )
            decoded.append((fmt, fields))
            for target in npisa.code_targets(fmt, fields):
                if not (0 <= target < first):
                    raise ValueError(
                        f"PC {pc} target {target} outside main program 0..{first - 1}"
                    )
                referenced_pcs.add(target)

        dispatchers = npisa.dispatch_bases(main_words)
        for base in dispatchers:
            referenced_pcs.add(base - 1)
            referenced_pcs.add(base)

        # Stock loopback recirculation headers embed absolute code PCs as 16-bit
        # movi immediates: orig PC 3184 -> 0xd6f (L3439, dup 1 mirror loopback)
        # and orig PC 3241 -> 0xd88 (L3464, dup 2 multicast loopback). Track
        # them symbolically so DCE and relocation keep both targets accurate.
        reloc_imm_map: dict[int, str] = {}
        for pc, (fmt, fields) in enumerate(decoded):
            if fmt is npisa.Movi and fields.get("dst") == 21 * 32 + 16 and fields.get("width") == 16:
                imm = fields.get("imm")
                if pc == 3184 and imm == 3439 and imm < first:
                    referenced_pcs.add(imm)
                    reloc_imm_map[pc] = f"L{imm}"
                elif pc == 3241 and imm == 3464 and imm < first:
                    referenced_pcs.add(imm)
                    reloc_imm_map[pc] = f"L{imm}"

        # Parse the 5,136-byte trailer while keeping exact byte fidelity.
        trailer_bytes = data[16 + inst_num * 8 :]
        trailer: list[TrailerRecord] = []
        pos = 0
        pkt_type_idx = 0
        version_major = 0
        version_minor = 0
        version_extra = 0
        version_seen = False

        while pos + 8 <= len(trailer_bytes):
            tag, val = struct.unpack_from(">2I", trailer_bytes, pos)
            if tag == TAG_SKIP:
                if pos + 24 > len(trailer_bytes):
                    raise ValueError(f"truncated SKIP record at trailer+{pos}")
                trailer.append(
                    TrailerRecord(
                        tag=tag,
                        raw=trailer_bytes[pos : pos + 24],
                        kind="skip",
                    )
                )
                pos += 24
                continue
            if tag == TAG_VERSION:
                if pos + 16 > len(trailer_bytes):
                    raise ValueError(
                        f"truncated VERSION record at trailer+{pos}"
                    )
                _, version_major, version_minor, version_extra = (
                    struct.unpack_from(">4I", trailer_bytes, pos)
                )
                version_seen = True
                trailer.append(
                    TrailerRecord(
                        tag=tag,
                        raw=trailer_bytes[pos : pos + 16],
                        kind="version",
                    )
                )
                pos += 16
                continue

            raw8 = trailer_bytes[pos : pos + 8]
            target_label: str | None = None
            kind = "raw"
            entry_idx: int | None = None

            if tag == TAG_PKT_TYPE:
                kind = "pkt_type"
                entry_idx = pkt_type_idx
                pkt_type_idx += 1
                if val & (1 << 25):
                    pc = val & 0x3FFF
                    if not (0 <= pc < first):
                        raise ValueError(
                            f"PKT_TYPE[{entry_idx}] PC {pc} outside 0..{first - 1}"
                        )
                    referenced_pcs.add(pc)
                    target_label = f"L{pc}"
            elif tag == TAG_PORT_FLOW:
                kind = "port_flow"
                port = val >> 26
                entry_idx = port
                if val & (1 << 25):
                    pc = val & 0x3FFF
                    if not (0 <= pc < first):
                        raise ValueError(
                            f"PORT_FLOW[port {port}] PC {pc} outside 0..{first - 1}"
                        )
                    referenced_pcs.add(pc)
                    target_label = f"L{pc}"
            elif tag == TAG_DUP:
                kind = "dup"
                entry_idx = val >> 24
                if val & (1 << 23):
                    pc = val & 0xFFFF
                    if not (0 <= pc < first):
                        raise ValueError(
                            f"DUP[{entry_idx}] PC {pc} outside 0..{first - 1}"
                        )
                    referenced_pcs.add(pc)
                    target_label = f"L{pc}"

            trailer.append(
                TrailerRecord(
                    tag=tag,
                    raw=raw8,
                    target_label=target_label,
                    kind=kind,
                    entry_index=entry_idx,
                )
            )
            pos += 8

        if pos != len(trailer_bytes):
            raise ValueError(
                f"unparsed trailing bytes: {len(trailer_bytes) - pos}"
            )
        if not version_seen:
            raise ValueError("microcode trailer missing VERSION tag 0xaaaaaaaa")

        insns: list[Insn] = []
        for pc, (fmt, fields) in enumerate(decoded):
            labels = [f"L{pc}"] if pc in referenced_pcs else []
            text = fmt.text(fields, lambda t: f"L{t}")
            insns.append(
                Insn(
                    text=text,
                    labels=labels,
                    orig_pc=pc,
                    origin_pass="baseline",
                    reloc_imm_label=reloc_imm_map.get(pc),
                )
            )

        return cls(
            magic=magic,
            header_word4=word4,
            inst_num=inst_num,
            insns=insns,
            high_words=high_words,
            trailer=trailer,
            version_major=version_major,
            version_minor=version_minor,
            version_extra=version_extra,
            baseline_dispatch_count=len(dispatchers),
        )

    @classmethod
    def from_file(cls, path: Path) -> "Program":
        return cls.from_blob(Path(path).read_bytes())

    def label_map(self) -> dict[str, int]:
        """Return mapping from symbolic label -> current instruction index."""
        out: dict[str, int] = {}
        for idx, insn in enumerate(self.insns):
            for label in insn.labels:
                if label in out:
                    raise ValueError(
                        f"duplicate label {label!r} at indices {out[label]} and {idx}"
                    )
                out[label] = idx
        return out

    def find_label(self, label: str) -> int:
        for idx, insn in enumerate(self.insns):
            if label in insn.labels:
                return idx
        raise KeyError(f"label not found: {label!r}")

    def find_orig_pc(self, orig_pc: int) -> int:
        for idx, insn in enumerate(self.insns):
            if insn.orig_pc == orig_pc:
                return idx
        raise KeyError(f"original stock PC not found: {orig_pc}")

    def ensure_label(self, idx: int, label: str | None = None) -> str:
        """Attach `label` (or a default label) to `insns[idx]` if not already present."""
        insn = self.insns[idx]
        if label is None:
            if insn.labels:
                return insn.labels[0]
            label = (
                f"L{insn.orig_pc}"
                if insn.orig_pc is not None
                else f"L_auto_{idx}"
            )
        if label not in insn.labels:
            existing = self.label_map()
            if label in existing and existing[label] != idx:
                raise ValueError(
                    f"label {label!r} already bound to index {existing[label]}"
                )
            insn.labels.append(label)
        return label

    def replace_insn(
        self,
        idx: int,
        new_insns: list[Insn],
        *,
        preserve_labels: bool = True,
    ) -> None:
        """Replace `insns[idx]` with `new_insns`, carrying labels onto `new_insns[0]`."""
        if not new_insns:
            raise ValueError("replace_insn requires at least one replacement instruction")
        old = self.insns[idx]
        if preserve_labels and old.labels:
            merged = list(old.labels)
            for lbl in new_insns[0].labels:
                if lbl not in merged:
                    merged.append(lbl)
            new_insns[0].labels = merged
        self.insns[idx : idx + 1] = new_insns

    def replace_range(
        self,
        start: int,
        end: int,
        new_insns: list[Insn],
        *,
        preserve_start_labels: bool = True,
    ) -> None:
        """Replace `insns[start:end]` with `new_insns` (empty deletes the range)."""
        if not (0 <= start <= end <= len(self.insns)):
            raise ValueError(f"invalid replace_range({start}, {end}) for len={len(self.insns)}")
        if start == end:
            if new_insns:
                self.insns[start:start] = new_insns
            return
        for k in range(start + 1, end):
            if self.insns[k].labels:
                raise ValueError(
                    f"replace_range({start}, {end}) would drop interior labels "
                    f"{self.insns[k].labels} at index {k} (orig={self.insns[k].orig_pc})"
                )
        start_labels = list(self.insns[start].labels) if preserve_start_labels else []
        if new_insns:
            if start_labels:
                merged = list(start_labels)
                for lbl in new_insns[0].labels:
                    if lbl not in merged:
                        merged.append(lbl)
                new_insns[0].labels = merged
            self.insns[start:end] = new_insns
        else:
            if start_labels:
                if end >= len(self.insns):
                    raise ValueError(
                        f"cannot delete labeled tail {start_labels} at {start}..{end}"
                    )
                for lbl in start_labels:
                    if lbl not in self.insns[end].labels:
                        self.insns[end].labels.append(lbl)
            del self.insns[start:end]

    def delete_indices(self, indices: set[int]) -> int:
        """Delete a set of instruction indices (caller ensures they are unreachable)."""
        if not indices:
            return 0
        kept: list[Insn] = []
        removed = 0
        for idx, insn in enumerate(self.insns):
            if idx in indices:
                removed += 1
            else:
                kept.append(insn)
        self.insns = kept
        return removed

    def insert_before(
        self,
        idx: int,
        new_insns: list[Insn],
        *,
        move_labels: bool = True,
    ) -> None:
        """Insert `new_insns` right before `insns[idx]`."""
        if not new_insns:
            return
        if move_labels and self.insns[idx].labels:
            moved = list(self.insns[idx].labels)
            self.insns[idx].labels = []
            for lbl in new_insns[0].labels:
                if lbl not in moved:
                    moved.append(lbl)
            new_insns[0].labels = moved
        self.insns[idx:idx] = new_insns

    def append_insns(self, new_insns: list[Insn]) -> int:
        """Append instructions to the end of the main program and return start index."""
        start = len(self.insns)
        self.insns.extend(new_insns)
        return start

    def assemble(self) -> tuple[list[int], dict[str, int]]:
        """Relocate all labels and encode all main instructions to 64-bit words."""
        if not (0 < len(self.insns) <= MAX_MAIN_WORDS):
            raise ValueError(
                f"main program length {len(self.insns)} exceeds limit {MAX_MAIN_WORDS}"
            )
        labels = self.label_map()
        words: list[int] = []
        for pc, insn in enumerate(self.insns):
            text = insn.text
            if insn.reloc_imm_label is not None:
                if insn.reloc_imm_label not in labels:
                    raise ValueError(
                        f"PC {pc} reloc_imm_label references missing label "
                        f"{insn.reloc_imm_label!r}"
                    )
                target_pc = labels[insn.reloc_imm_label]
                head, sep, _tail = text.rpartition(", ")
                if not sep:
                    raise ValueError(
                        f"PC {pc} reloc_imm_label cannot patch {text!r}"
                    )
                text = f"{head}, {target_pc:#x}"
            try:
                word = npisa.parse(text, pc, labels)
            except Exception as exc:
                raise ValueError(
                    f"assembly failed at PC {pc} (orig={insn.orig_pc}, "
                    f"pass={insn.origin_pass}): {text!r}: {exc}"
                ) from exc
            words.append(word)
        return words, labels

    def encode_trailer(self, labels: dict[str, int]) -> bytes:
        """Relocate trailer entry PCs and version tag, returning exact 5,136 bytes."""
        chunks: list[bytes] = []
        for rec in self.trailer:
            if rec.tag == TAG_VERSION:
                chunks.append(
                    struct.pack(
                        ">4I",
                        TAG_VERSION,
                        self.version_major,
                        self.version_minor,
                        self.version_extra,
                    )
                )
            elif rec.target_label is not None:
                if rec.target_label not in labels:
                    raise ValueError(
                        f"trailer {rec.kind}[{rec.entry_index}] references missing "
                        f"label {rec.target_label!r}"
                    )
                new_pc = labels[rec.target_label]
                tag, val = struct.unpack(">2I", rec.raw)
                if rec.tag in (TAG_PKT_TYPE, TAG_PORT_FLOW):
                    if not (0 <= new_pc <= 0x3FFF):
                        raise ValueError(
                            f"trailer {rec.kind}[{rec.entry_index}] PC {new_pc} "
                            f"overflows 14-bit field"
                        )
                    new_val = (val & ~0x3FFF) | new_pc
                elif rec.tag == TAG_DUP:
                    if not (0 <= new_pc <= 0xFFFF):
                        raise ValueError(
                            f"trailer {rec.kind}[{rec.entry_index}] PC {new_pc} "
                            f"overflows 16-bit field"
                        )
                    new_val = (val & ~0xFFFF) | new_pc
                else:
                    raise ValueError(f"unexpected relocatable tag {rec.tag:#x}")
                chunks.append(struct.pack(">2I", tag, new_val))
            else:
                chunks.append(rec.raw)
        out = b"".join(chunks)
        if len(out) != 5136:
            raise ValueError(f"trailer length mismatch: {len(out)} != 5136")
        return out

    def to_blob(self) -> bytes:
        """Assemble and pack the complete 103,456-byte microcode image."""
        words, labels = self.assemble()
        first = len(words)
        gap_count = MAX_MAIN_WORDS - first
        header = struct.pack(
            ">4I", self.magic, self.header_word4, self.inst_num, first
        )
        main_bytes = struct.pack(f">{first}Q", *words)
        gap_bytes = struct.pack(f">{gap_count}Q", *([IDLE_FILL] * gap_count))
        high_bytes = struct.pack(f">{HIGH_WORDS}Q", *self.high_words)
        trailer_bytes = self.encode_trailer(labels)
        blob = header + main_bytes + gap_bytes + high_bytes + trailer_bytes
        if len(blob) != EXPECTED_SIZE:
            raise ValueError(
                f"assembled blob size {len(blob)} != {EXPECTED_SIZE}"
            )
        return blob

    def render_asm(self) -> str:
        """Render a human-readable annotated disassembly of the assembled program."""
        words, labels = self.assemble()
        lines: list[str] = [
            "; SK-D840N ZX279133 PPU microcode assembly listing",
            f"; main_words={len(words)} / {MAX_MAIN_WORDS} "
            f"version={self.version_major:#x}.{self.version_minor:#x}",
            f"; passes={','.join(self.applied_passes) if self.applied_passes else 'none'}",
            "",
        ]
        for pc, (insn, word) in enumerate(zip(self.insns, words)):
            for label in insn.labels:
                lines.append(f"{label}:")
            meta: list[str] = [f"pc={pc}", f"word={word:016x}"]
            if insn.orig_pc is not None and insn.orig_pc != pc:
                meta.append(f"orig={insn.orig_pc}")
            if insn.origin_pass != "baseline":
                meta.append(f"pass={insn.origin_pass}")
            if insn.comment:
                meta.append(insn.comment)
            lines.append(f"    {insn.text:<48} ; {' | '.join(meta)}")
        lines.append("")
        lines.append("; Trailer entry bindings:")
        for rec in self.trailer:
            if rec.target_label is not None:
                lines.append(
                    f";   {rec.kind}[{rec.entry_index}] -> "
                    f"{rec.target_label} (PC {labels[rec.target_label]})"
                )
        return "\n".join(lines) + "\n"

    def render_map(self, blob: bytes) -> dict[str, Any]:
        """Build a machine-readable JSON symbol map and metadata summary."""
        words, labels = self.assemble()
        orig_to_new = {
            str(insn.orig_pc): pc
            for pc, insn in enumerate(self.insns)
            if insn.orig_pc is not None
        }
        trailer_entries: dict[str, dict[str, Any]] = {
            "port_flow": {},
            "pkt_type": {},
            "dup": {},
        }
        for rec in self.trailer:
            if rec.target_label is not None and rec.kind in trailer_entries:
                trailer_entries[rec.kind][str(rec.entry_index)] = {
                    "label": rec.target_label,
                    "pc": labels[rec.target_label],
                }
        return {
            "size": len(blob),
            "crc32": f"0x{crc32_mcode(blob):08x}",
            "sha256": hashlib.sha256(blob).hexdigest(),
            "version_major": f"0x{self.version_major:x}",
            "version_minor": f"0x{self.version_minor:x}",
            "inst_num": self.inst_num,
            "first": len(words),
            "aligned_first": (len(words) + 3) & ~3,
            "nop_count": sum(1 for w in words if w == 0),
            "applied_passes": list(self.applied_passes),
            "features": dict(self.features),
            "trailer_entries": trailer_entries,
            "labels": labels,
            "orig_pc_to_pc": orig_to_new,
        }
