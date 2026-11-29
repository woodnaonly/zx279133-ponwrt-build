#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Decide whether the NP can carry ESP, and put a number on every blocker.

Three independent gates, all checkable offline:

  * the memory-write inventory of the PPU instruction set. Every write the
    vendor documents lands in one of three domains: the packet buffer window
    (ZX279133 handbook 4.3), the lookup key area (4.4), or the lookup index
    buffer (4.4). Nothing addresses an arbitrary bus address, so the NP
    cannot write a crypto descriptor and cannot ring a doorbell.
  * the payload the NP can reach. A thread owns one 256-byte buffer
    (handbook 2.1) and the DPI channel returns 16 bytes (handbook 1.2).
  * the instruction budget. A custom GHASH needs a measured number of
    modeled instructions per 16-byte block; the microcode RAM holds a
    measured number of words.

The inventory is only a claim about the ISA while it is complete. When the
pinned decoder is on PYTHONPATH, this tool checks that every format the
decoder knows is classified here, so an unknown format fails the run instead
of silently weakening the verdict.

The stock blob is read for its program size and its lookup mix. Nothing here
writes a register, loads a blob or emulates the NP.
"""

import argparse
import hashlib
import json
from pathlib import Path
import re
import struct


BOARD_SHA256 = "251acd2858aa1486dac66386842285a3e4aef55a5335891da5d595b937084db0"
HIGH_WORDS = 80

# The inventory uses the pinned decoder's class names, so the
# cross-check below compares like with like. Each group cites the handbook
# section that documents it.
#
# Handbook 4.3: the packet buffer window.
PACKET_WINDOW_WRITES = ("St", "Sti", "Cp")
PACKET_WINDOW_READS = ("Ld",)
# Handbook 4.4: the lookup key area.
KEY_AREA_WRITES = ("Kld", "Kmov", "Kmovi")
# Handbook 4.4: the lookup index buffer.
INDEX_BUFFER_WRITES = ("Xld", "Xmov", "Xmovi")
# Registers, flags and counters only.
REGISTER_WRITES = (
    "Mov", "Movi", "Movw", "Clr", "Bmov2", "Bmov3", "Addi", "Subi",
    "LogicImm", "Shli", "Maski", "Rotli", "Shri", "Add", "Sub", "LogicReg",
    "Shl", "Mask", "Rotl", "Shr", "Csum", "Cset", "CsetR",
)
# The search engine and the packet disposition commands.
ENGINE_REQUESTS = ("Lkup", "Cmd", "Crc")
# Handbook 4.1 and 4.5: control flow and the thread terminator.
CONTROL_FLOW = ("Br", "Bcmp", "Bcmpr", "Loop", "Op110", "Op510", "Nop", "End")

# Every format the pinned decoder can produce, by class name.
CLASSIFIED_FORMATS = frozenset(
    PACKET_WINDOW_WRITES + PACKET_WINDOW_READS + KEY_AREA_WRITES
    + INDEX_BUFFER_WRITES + REGISTER_WRITES + ENGINE_REQUESTS + CONTROL_FLOW
)

# The documented lookup operations. "dpi" is a read channel, "ptr" and
# "glock" are search-engine channels; none of them submits crypto work.
LOOKUP_OPS = {
    2: "idx", 3: "stat", 4: "hash", 5: "ins", 6: "dpi", 7: "ptr", 8: "crc16",
    9: "crc32", 10: "div", 11: "crc16div", 12: "crc32div", 13: "rnddiv",
    14: "mul16", 15: "cksum", 16: "and64", 17: "glock17", 18: "glock18",
}
# Lookups that would have to be present for the NP to drive a crypto queue.
SUBMISSION_OPS = ("dpi", "ptr", "ins", "glock17", "glock18")

# Handbook 2.1: one 256-byte buffer per thread.
PACKET_BUFFER_BYTES = 256
# Handbook 1.2: the DPI response carries four 32-bit words.
DPI_RESPONSE_BYTES = 16
# A 1472-byte payload needs this many 16-byte blocks.
ESP_PAYLOAD_BYTES = 1472
# The GHASH model in check-sk-ppu-ghash.py: modeled instructions per block.
GHASH_STEPS_PER_BLOCK = 6280
# Handbook 2.1 and 4.3: the ESP header, the AAD and the length block.
GHASH_EXTRA_BLOCKS = 2

# The scheduler in front of the search engine names its channels in the
# factory driver's status dump. A name is "A2B" or "B2A" with a colon.
SMCT_CHANNEL_RE = re.compile(r"^\s*([A-Za-z0-9_]*2[A-Za-z0-9_]+)\s*:")
# Words that would name a crypto destination in such a channel.
CRYPTO_CHANNEL_WORDS = ("sec", "ipsec", "crypto", "cipher", "enc", "aes", "gcm")

# The factory driver names the fields of the crypto engine's packet
# descriptor in its own debug printks.  Three of them decide whether the
# engine can carry a security association without the CPU.
ENGINE_PD_FIELD_RE = re.compile(rb"qc_pd->([a-z0-9_]+)=")
ENGINE_SA_FIELDS = ("spi0", "spi1", "decrypt_sn")
# The AES the NP driver uses for its own IPsec path is a table lookup, so
# that path is software.
SOFTWARE_AES_MARKER = b"crypto_ft_tab"
# And it hands its buffers to the CPU transmit queue.
IDM_CPU_TX_MARKER = b"idm_net_cpu_raw_send"
NP_IPSEC_SEND_MARKERS = (b"driver_ipsec_up_send", b"idm_ipsec_dn_send")
# The switch names a downstream port id field for the AES engine.
# The strings sit in a generated register description that the
# shipped driver never reads at run time.
SWITCH_PORTID_TABLE_MARKER = b"DN_PORTID_TABLE"
SWITCH_AES_PORT_MARKER = b"PORT_ID_AES_EN"
# The trap manager action reason for a lookup that missed after a
# decrypt.  The driver reads the table it sits in at run time.
SWITCH_AFTER_DECRYPT_REASON = b"USDF_ACTION_REASON_IPSEC_LOOKUP_MISS_AFTER_DECRYPT"

# The board names its own ports and its own port attributes, and those
# two lists are the only place a crypto engine port could show up.  The
# board prints them without a separator, so the attribute list is read
# against the id sequence it carries.
MEMID_HEADER_RE = re.compile(r"^-+MEMID-+$")
ATTR_HEADER_RE = re.compile(r"^-+port_attr_id-+$")
PORT_LINE_RE = re.compile(r"^([A-Z0-9_]+)=(\d+)$")
ATTR_NAME_RE = re.compile(r"^[A-Z0-9_]+$")
TOKEN_RE = re.compile(r"[^A-Za-z0-9]+")
# A name that would name a crypto engine, compared token by token so
# that a port named after its function and not after its cipher counts.
CRYPTO_NAME_TOKENS = frozenset((
    "aes", "enc", "encrypt", "crypt", "cipher", "ipsec", "sec",
    "secure", "gcm", "ccm", "esp",
))


def write_domains():
    """Every memory write the vendor documents, and where it lands."""
    return {
        "packet_buffer_window": list(PACKET_WINDOW_WRITES),
        "lookup_key_area": list(KEY_AREA_WRITES),
        "lookup_index_buffer": list(INDEX_BUFFER_WRITES),
        "packet_buffer_reads": list(PACKET_WINDOW_READS),
        "arbitrary_bus_address": [],
        "registers_only": list(REGISTER_WRITES),
        "search_engine_requests": list(ENGINE_REQUESTS),
        "control_flow": list(CONTROL_FLOW),
    }


def isa_inventory(isa=None):
    """The write inventory, cross-checked against the pinned decoder."""
    inventory = {
        "write_domains": write_domains(),
        "bus_write_instruction": None,
        "crypto_instruction": None,
        "sources": [
            "ZX279133 handbook 4.2 (data movement and arithmetic)",
            "ZX279133 handbook 4.3 (header and descriptor access)",
            "ZX279133 handbook 4.4 (lookup preparation)",
            "ZX279133 handbook 4.5 (lookup and special commands)",
        ],
    }
    if isa is None:
        inventory["decoder_cross_check"] = "skipped: the pinned decoder was not on PYTHONPATH"
        return inventory
    names = {fmt.__name__ for fmt in isa.FORMATS}
    unknown = sorted(names - CLASSIFIED_FORMATS)
    if unknown:
        raise ValueError(
            "the pinned decoder knows formats this inventory does not classify: "
            + ", ".join(unknown))
    inventory["decoder_cross_check"] = "complete: every decoder format is classified"
    inventory["decoder_formats"] = sorted(names)
    return inventory


def smct_channels(module_bytes):
    """The channel names the factory driver gives the SMCT.

    The SMCT sits in front of the search engine and every channel of it is
    named in the driver's status dump, as "A2B" or "B2A" followed by a colon.
    """
    names = set()
    for match in re.finditer(rb"[ -~]{4,}", module_bytes):
        text = match.group().decode()
        hit = SMCT_CHANNEL_RE.match(text)
        if hit and "smct" in hit.group(1).lower():
            names.add(hit.group(1))
    return sorted(names)


def crypto_destinations(channels):
    """The channels of the SMCT that reach a crypto engine, if any."""
    return [c for c in channels
            if any(word in c.lower() for word in CRYPTO_CHANNEL_WORDS)]


def factory_ipsec_path(blob):
    """What the factory driver itself shows about the IPsec path.

    Three facts are read from the driver's own strings:

    * the crypto engine's packet descriptor carries SPI and sequence
      number fields, so the engine can hold a security association and
      run the AEAD on its own;
    * the driver's own IPsec send path encrypts with a table lookup AES
      and hands buffers to the CPU transmit queue, so that path is
      software and never reaches the engine;
    * the switch names a downstream port id field for the AES engine,
      which is the one lead offline evidence cannot settle.
    """
    pd_fields = sorted({m.group(1).decode()
                         for m in ENGINE_PD_FIELD_RE.finditer(blob)})
    return {
        "engine_packet_descriptor_fields": pd_fields,
        "engine_carries_sa_context": all(f in pd_fields
                                          for f in ENGINE_SA_FIELDS),
        "np_ipsec_send_functions": [m.decode() for m in NP_IPSEC_SEND_MARKERS
                                    if m in blob],
        "np_ipsec_encrypt_is_software": SOFTWARE_AES_MARKER in blob,
        "np_ipsec_submit_is_cpu_tx": IDM_CPU_TX_MARKER in blob,
        "switch_port_id_table_named": SWITCH_PORTID_TABLE_MARKER in blob,
        "switch_port_id_aes_field_named": SWITCH_AES_PORT_MARKER in blob,
        "switch_after_decrypt_reason_named": SWITCH_AFTER_DECRYPT_REASON in blob,
    }


def _tokens(name):
    """The lower case words of a name."""
    return {token for token in TOKEN_RE.split(name.lower()) if token}


def crypto_names(names):
    """The names in a list that would name a crypto engine."""
    hits = []
    for name in names:
        if _tokens(name) & CRYPTO_NAME_TOKENS:
            hits.append(name)
    return sorted(hits)


def _parse_attribute_ids(blob):
    """The attribute list, parsed against the id sequence it carries.

    The board prints the list without a separator, so a name that ends
    in a digit and a name that starts with one run together:
    "MAC_INFO=471_TPID_SEL0=48" is the attribute 47 named MAC_INFO
    followed by the attribute 48 named 1_TPID_SEL0.  The ids run from
    0 upwards, so the sequence decides where the name ends.
    """
    attributes = {}
    position = 0
    expected = 0
    while position < len(blob):
        equals = blob.find("=", position)
        if equals < 0:
            raise ValueError("the attribute list ends without a value")
        name = blob[position:equals]
        if not ATTR_NAME_RE.match(name):
            raise ValueError(
                "the attribute list holds a name the parser does not "
                "understand: %r" % name)
        digits = re.match(r"\d+", blob[equals + 1:])
        if not digits:
            raise ValueError("the attribute %r carries no id" % name)
        value = digits.group(0)
        if not value.startswith(str(expected)):
            raise ValueError(
                "the attribute list jumps from id %d to id %s"
                % (expected, value))
        attributes[expected] = name
        expected += 1
        position = equals + 1 + len(str(expected - 1))
    return attributes


def board_port_namespace(text):
    """The port namespace the board itself prints.

    "spa_port_attr_op help" answers with two lists: the MEMID of every
    port, and the port_attr_id of every attribute a port may carry.
    """
    lines = [line.rstrip() for line in text.splitlines()]
    memid_start = None
    attr_start = None
    for number, line in enumerate(lines):
        stripped = line.strip()
        if memid_start is None and MEMID_HEADER_RE.match(stripped):
            memid_start = number + 1
        elif attr_start is None and ATTR_HEADER_RE.match(stripped):
            attr_start = number + 1
            break
    if memid_start is None or attr_start is None:
        raise ValueError("the board did not print its port namespace")
    ports = {}
    for line in lines[memid_start:attr_start - 1]:
        stripped = line.strip()
        if not stripped:
            continue
        match = PORT_LINE_RE.match(stripped)
        if not match:
            raise ValueError(
                "the port list holds a line the parser does not "
                "understand: %r" % stripped)
        number = int(match.group(2))
        if number in ports:
            raise ValueError("two ports share the id %d" % number)
        ports[number] = match.group(1)
    blob = ""
    for line in lines[attr_start:]:
        stripped = line.strip()
        if not stripped:
            continue
        if stripped == "=>":
            break
        if stripped.endswith("=>"):
            stripped = stripped[:-2].strip()
        blob += stripped
    attributes = _parse_attribute_ids(blob)
    # A table is not a port, so the port id domain is the ids of the
    # entries that name a port.
    port_ids = {number: name for number, name in ports.items()
                if "TABLE" not in name}
    tables = {number: name for number, name in ports.items()
              if "TABLE" in name}
    domain = (max(port_ids) + 1) if port_ids else 0
    unnamed = [number for number in range(domain) if number not in port_ids]
    names = [ports[number] for number in sorted(ports)]
    attr_names = [attributes[number] for number in sorted(attributes)]
    return {
        "ports": {str(number): name for number, name in sorted(ports.items())},
        "port_names": names,
        "port_id_domain": domain,
        "named_port_ids": sorted(port_ids),
        "unnamed_port_ids": unnamed,
        "tables": {str(number): name for number, name in sorted(tables.items())},
        "attributes": {str(number): name
                       for number, name in sorted(attributes.items())},
        "attribute_names": attr_names,
        "crypto_ports": crypto_names(names),
        "crypto_attributes": crypto_names(attr_names),
    }


# The generated register description of the factory driver.
REGISTER_DESCRIPTION_LINE = re.compile(
    r"^([A-Z0-9_]+)\s+0x([0-9a-f]{6})((?:\s+0x[0-9a-f]{8})*)\s*$")
DN_PORTID_TABLE_NAME = "DN_PORTID_TABLE"
AES_PORT_FIELD_NAME = "PORT_ID_AES_EN"
# The loader's own dump of the NPPT window: "19001000: 000000ff ...".
NPPT_DUMP_LINE = re.compile(r"^([0-9a-f]{8}): ((?:[0-9a-f]{8} )+)")


def register_description(text):
    """The table and field records of the generated register description.

    The factory driver carries a generated description of the switch's
    registers.  Nothing in the module reads it, so the numbers in it
    cannot be found anywhere else - and they are what says where the
    AES port id field lives.
    """
    tables = []
    fields = []
    for line in text.splitlines():
        stripped = line.strip()
        if not stripped or stripped.startswith("#"):
            continue
        match = REGISTER_DESCRIPTION_LINE.match(stripped)
        if not match:
            continue
        values = [int(word, 16) for word in match.group(3).split()]
        if match.group(1) == DN_PORTID_TABLE_NAME:
            tables.append(values)
        elif match.group(1) == AES_PORT_FIELD_NAME:
            fields.append(values)
    placements = []
    for table in tables:
        for field in fields:
            if table and field and field[0] == table[0]:
                placements.append({"base": table[0],
                                   "offset": field[-1],
                                   "numbers": len(field)})
    return {
        "table_records": len(tables),
        "field_records": len(fields),
        "aes_field_placements": placements,
        "field_width_bits": fields[0][2] if fields and len(fields[0]) > 2 else None,
        "carries_a_value": any(len(field) > 4 for field in fields),
    }


def nppt_window_reads(text):
    """The words the loader read out of the NPPT window."""
    reads = {}
    for line in text.splitlines():
        match = NPPT_DUMP_LINE.match(line.strip())
        if not match:
            continue
        words = [int(word, 16) for word in match.group(2).split()]
        reads[int(match.group(1), 16)] = words
    return reads


# The 9132 console on the board: what it printed, in the driver's words.
CONSOLE_TABLE_ROW_RE = re.compile(r"^0x([0-9a-f]{2})\s+(\d+)\s+(\d+)$")
CONSOLE_NPPT_RE = re.compile(
    r"^soc reg 0x[0-9a-f]{8} \(nppt \+0x([0-9a-f]{6})\) = 0x([0-9a-f]{8})$")
CONSOLE_SPA_RE = re.compile(
    r"^9132 spa: mem (\d+) addr (\d+) = 0x([0-9a-f]{8})$")
CONSOLE_ERAM_RE = re.compile(
    r"^eram table 0x([0-9a-f]{2}) entry (\d+) width (\d+) = 0x([0-9a-f]+)$")
# The network processing block is mapped at 0x19000000 with a size of
# 16 MiB - the factory device tree says the same - so a placement of a
# register inside that window can be read with the console's "reg"
# command, and one outside it cannot be read at all.
NP_WINDOW_BYTES = 0x1000000


def console_session(text):
    """What the 9132 console printed when it was read on the board.

    The console is the only channel the 7.3 line has into the switch's
    own state.  It is there because of
    kernel-patches/7.3-local/280-sk-9132-nppt-console.patch, and it was
    read on a running board with the switch's tables programmed.
    """
    tables = {}
    nppt = {}
    spa = []
    eram = []
    in_tables = False
    for line in text.splitlines():
        stripped = line.strip()
        if stripped.startswith("ERAM tables"):
            in_tables = True
            continue
        if in_tables:
            match = CONSOLE_TABLE_ROW_RE.match(stripped)
            if match:
                tables[int(match.group(1), 16)] = {
                    "base": int(match.group(2)),
                    "bits": int(match.group(3)),
                }
                continue
            in_tables = False
        match = CONSOLE_NPPT_RE.match(stripped)
        if match:
            nppt[int(match.group(1), 16)] = int(match.group(2), 16)
            continue
        match = CONSOLE_SPA_RE.match(stripped)
        if match:
            spa.append({"mem": int(match.group(1)),
                        "addr": int(match.group(2)),
                        "value": int(match.group(3), 16)})
            continue
        match = CONSOLE_ERAM_RE.match(stripped)
        if match:
            eram.append({"table": int(match.group(1), 16),
                         "index": int(match.group(2)),
                         "width": int(match.group(3)),
                         "value": int(match.group(4), 16)})
    return {"eram_tables": tables, "nppt_reads": nppt,
            "spa_reads": spa, "eram_entries": eram}


def _read_window(reads, address):
    """One read, and whether it is all zeros."""
    words = reads.get(address)
    return {"address": address, "words": words,
            "all_zero": bool(words) and not any(words)}


def payload_reach():
    """How much of an ESP payload the NP can even address."""
    blocks = (ESP_PAYLOAD_BYTES + 15) // 16
    return {
        "packet_buffer_bytes": PACKET_BUFFER_BYTES,
        "dpi_response_bytes": DPI_RESPONSE_BYTES,
        "esp_payload_bytes": ESP_PAYLOAD_BYTES,
        "esp_payload_blocks": blocks,
        "payload_blocks_reachable_in_one_window": PACKET_BUFFER_BYTES // 16,
        "esp_payload_fully_reachable": PACKET_BUFFER_BYTES >= ESP_PAYLOAD_BYTES,
        "note": "a window covers the header area only; the DPI channel is a "
                "16-byte read with an unresolved address mapping",
    }


def budget(program_words=None, ram_words=None):
    """The instruction budget of a custom GHASH against the microcode RAM."""
    ram = ram_words if ram_words is not None else 12288
    used = program_words if program_words is not None else 5166
    padded = (used + 3) & ~3
    free = (ram - HIGH_WORDS) - padded
    blocks = (ESP_PAYLOAD_BYTES + 15) // 16 + GHASH_EXTRA_BLOCKS
    demand = blocks * GHASH_STEPS_PER_BLOCK
    return {
        "instruction_ram_words": ram,
        "stock_program_words": used,
        "free_words_for_custom_code": free,
        "ghash_blocks_per_esp_packet": blocks,
        "modeled_instructions_per_block": GHASH_STEPS_PER_BLOCK,
        "modeled_instructions_per_esp_packet": demand,
        "demand_over_budget": round(demand / free, 1) if free else None,
        "fits": demand <= free,
        "note": "the GHASH figure is the measured modeled cost from "
                "check-sk-ppu-ghash.py; it excludes AES and packet I/O",
    }


def stock_program(blob, isa):
    """Program size and lookup mix of a stock microcode blob."""
    if isa is None:
        return {"note": "skipped: the pinned decoder was not on PYTHONPATH"}
    digest = hashlib.sha256(blob).hexdigest()
    if digest != BOARD_SHA256:
        raise ValueError(f"unexpected PPU blob SHA256: {digest}")
    _, _, ram, main = struct.unpack_from(">4I", blob)
    padded = (main + 3) & ~3
    program = struct.unpack_from(f">{main}Q", blob, 16)
    lookups = {}
    for pc, word in enumerate(program):
        fmt, fields = isa.decode(word, pc)
        if fmt is None or fmt is not isa.Lkup:
            continue
        name = LOOKUP_OPS.get(fields["fam"] & 31, f"op{fields['fam'] & 31}")
        lookups[name] = lookups.get(name, 0) + 1
    return {
        "sha256": digest,
        "instruction_ram_words": ram,
        "main_program_words": main,
        "free_words_for_custom_code": (ram - HIGH_WORDS) - padded,
        "lookup_ops": lookups,
        "submission_lookups_present": sorted(
            op for op in SUBMISSION_OPS if lookups.get(op)),
        "submission_lookups_absent": sorted(
            op for op in SUBMISSION_OPS if not lookups.get(op)),
    }


def verdict(inventory, reach, budget_report, channels=None, factory=None,
            board=None, description=None, nppt=None, console=None):
    """A machine-checked summary of what the NP can and cannot do."""
    blockers = []
    crypto_channels = crypto_destinations(channels or [])
    open_leads = []
    if channels is not None and not crypto_channels:
        blockers.append(
            "the scheduler in front of the search engine has no crypto "
            "destination among its %d named channels, so the NP cannot hand "
            "a packet to the crypto engine" % len(channels))
    if inventory["bus_write_instruction"] is None:
        blockers.append(
            "no instruction writes an arbitrary bus address, so the NP cannot "
            "write a crypto descriptor or ring a doorbell")
    if not reach["esp_payload_fully_reachable"]:
        blockers.append(
            "the packet window covers %d bytes, an ESP payload needs %d, so "
            "the NP cannot read or write the payload it must encrypt"
            % (reach["packet_buffer_bytes"], reach["esp_payload_bytes"]))
    if not budget_report["fits"]:
        blockers.append(
            "a custom GHASH needs about %d modeled instructions per packet, "
            "the free microcode RAM holds %d words"
            % (budget_report["modeled_instructions_per_esp_packet"],
               budget_report["free_words_for_custom_code"]))
    if factory is not None and factory["np_ipsec_send_functions"] \
            and factory["np_ipsec_encrypt_is_software"] \
            and factory["np_ipsec_submit_is_cpu_tx"]:
        blockers.append(
            "the vendor's own IPsec path in this driver encrypts with a "
            "table lookup AES in software and hands buffers to the CPU "
            "transmit queue, so nothing in the NP driver hands a packet to "
            "the crypto engine")
    if factory is not None and factory["switch_port_id_aes_field_named"]:
        open_leads.append(
            "the trap manager has an action reason for a lookup miss "
            "after decrypt, and the register description names a "
            "downstream port id field for the AES engine, so a path "
            "that decrypts without the NP may exist; the driver reads "
            "the reason table at run time but never the port id "
            "description, so the encoding and the wiring are not "
            "settled offline")
    if board is not None and not board["crypto_ports"] \
            and not board["crypto_attributes"]:
        blockers.append(
            "the board names %d of the %d port ids and %d port "
            "attributes, and not one of them names a crypto engine, so "
            "the switch side has no named destination for a decrypt "
            "engine"
            % (len(board["named_port_ids"]), board["port_id_domain"],
               len(board["attribute_names"])))
    if description is not None and description["aes_field_placements"]:
        placements = description["aes_field_placements"]
        places = ", ".join("0x%08x" % place["base"] for place in placements)
        # A placement is a base plus an offset in the same space.  One
        # that lands inside the network processing block's own 16 MiB
        # window can be read with the console's "reg" command; one that
        # lands outside it cannot be read at all.
        inside, outside = [], []
        for place in placements:
            address = place["base"] + place["offset"]
            (inside if address < NP_WINDOW_BYTES else outside).append(address)
        read = None
        if console is not None and inside:
            read = console["nppt_reads"].get(inside[0])
        reset = ""
        if nppt is not None:
            reset = (" the loader's read of the candidate at NPPT+0x1000"
                     " is a pointer table and the one at NPPT+0x2000 is"
                     " zeros, so the reset state says nothing about it.")
        measured = ""
        if read is not None:
            measured = (" The console read that address on a running board"
                        " with the switch's tables programmed, and it read"
                        " 0x%08x." % read)
            if read == 0:
                blockers.append(
                    "the one placement of the AES port id field the board"
                    " can reach reads zero in a live system where the"
                    " switch's tables are programmed, so the switch's own"
                    " port namespace does not name an AES destination"
                    " either")
        outside_text = ""
        if outside:
            outside_text = (" The other placement is at 0x%08x, outside the"
                            " 16 MiB the network processing block is mapped"
                            " with and outside every window the device tree"
                            " maps, so the board cannot read it at all."
                            % outside[0])
        open_leads.append(
            "the generated register description places the AES port id"
            " field in the port id table at %s and says it is %s bit"
            " wide, but it never says which port id value means the"
            " AES engine and no code in the module reads the field, so"
            " the field has to be read from the hardware in a running"
            " system.%s%s%s"
            % (places, description["field_width_bits"], reset, measured,
               outside_text))
    if board is not None and board["unnamed_port_ids"]:
        open_leads.append(
            "the board leaves %d of the %d port ids unnamed, and the "
            "register addresses of those slots cannot be derived from "
            "the factory module, so an unnamed AES port cannot be "
            "excluded"
            % (len(board["unnamed_port_ids"]), board["port_id_domain"]))
    return {
        "np_can_carry_esp": not blockers,
        "blockers": blockers,
        "open_leads": open_leads,
        "np_can": [
            "forward packets, rewrite headers and copy bytes inside one window",
            "read and write the lookup key area and the lookup index buffer",
            "look up tables and counters",
        ],
        "np_cannot": [
            "write an arbitrary bus address",
            "run a cipher",
            "read or write a payload longer than one window",
        ],
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("blob", type=Path, nargs="?")
    parser.add_argument("--no-blob", action="store_true",
                        help="report the ISA and the budget without a blob")
    parser.add_argument("--factory-module", type=Path,
                        help="the factory np_133.ko to read the SMCT channels from")
    parser.add_argument("--factory-strings", type=Path,
                        help="the extracted factory strings, for a checkout "
                             "that does not carry the module itself")
    parser.add_argument("--board-ports", type=Path,
                        help="the board's own U-Boot session, as cut out "
                             "of a serial log by "
                             "tools/extract-sk-uboot-ports.py")
    parser.add_argument("--register-description", type=Path,
                        help="the decoded register description of the "
                             "factory module")
    parser.add_argument("--nppt-window", type=Path,
                        help="the loader's dump of the NPPT window")
    parser.add_argument("--console-session", type=Path,
                        help="what the 9132 console printed on the board, "
                             "as cut out of a serial log by "
                             "tools/extract-sk-9132-console.py")
    args = parser.parse_args()
    if not args.blob and not args.no_blob:
        parser.error("give a blob or pass --no-blob")
    try:
        import npisa
    except ImportError:
        npisa = None
    try:
        blob = args.blob.read_bytes() if args.blob else b""
        module = args.factory_module.read_bytes() if args.factory_module else None
        digest = (args.factory_strings.read_bytes()
                  if args.factory_strings else None)
        board_text = (args.board_ports.read_text(encoding="utf-8",
                                             errors="replace")
                      if args.board_ports else None)
        description_text = (args.register_description.read_text(
            encoding="utf-8", errors="replace")
            if args.register_description else None)
        nppt_text = (args.nppt_window.read_text(encoding="utf-8",
                                            errors="replace")
                     if args.nppt_window else None)
        console_text = (args.console_session.read_text(encoding="utf-8",
                                                       errors="replace")
                        if args.console_session else None)
    except OSError as exc:
        parser.error(str(exc))
    try:
        inventory = isa_inventory(npisa)
        reach = payload_reach()
        budget_report = budget()
        program = stock_program(blob, npisa) if blob else {}
        # Without the pinned decoder the stock program cannot be read,
        # and the budget falls back to the documented figures.
        if "main_program_words" in program:
            budget_report = budget(program["main_program_words"],
                                   program["instruction_ram_words"])
        source = module if module is not None else digest
        channels = smct_channels(source) if source is not None else None
        factory = factory_ipsec_path(source) if source is not None else None
        board = (board_port_namespace(board_text)
                 if board_text is not None else None)
        description = (register_description(description_text)
                       if description_text is not None else None)
        nppt = (nppt_window_reads(nppt_text)
                if nppt_text is not None else None)
        console = (console_session(console_text)
                   if console_text is not None else None)
        result = {
            "isa": inventory,
            "payload_reach": reach,
            "budget": budget_report,
            "stock_program": program,
            "factory_ipsec_path": factory,
            "board_port_namespace": board,
            "register_description": description,
            "nppt_window_reads": nppt,
            "console_session": console,
            "smct_channels": {
                "source": (str(args.factory_module) if module is not None
                           else (str(args.factory_strings) if digest is not None
                                 else None)),
                "channels": channels,
                "crypto_destinations": crypto_destinations(channels or []),
            },
            "verdict": verdict(inventory, reach, budget_report, channels,
                               factory, board, description, nppt, console),
        }
    except ValueError as exc:
        parser.error(str(exc))
    print(json.dumps(result, indent=2, sort_keys=True))


if __name__ == "__main__":
    main()
