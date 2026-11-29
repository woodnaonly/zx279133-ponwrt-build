#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Extract the IPsec related strings of a factory NP driver.

The offline ESP gate has to run in CI, where the 5 MB factory module is not
available.  This tool writes a small text digest of the strings the gate
reasons about, so the same claims are checked against a committed artifact
and against the real module.

The filter is a fixed list of tokens; the digest keeps every printable run
that contains one of them, in file order, so the SMCT channel names keep
their leading name and the gate sees the same text it sees in the module.
"""

import argparse
import hashlib
from pathlib import Path
import re


TOKENS = (
    "ipsec", "aes", "gcm", "aead", "rfc4106", "cmac", "ccm", "khb",
    "qc_pd", "spi0", "spi1", "decrypt_sn", "smct", "pd_driver", "crypt",
    "se2ppu", "authenc", "port_id", "PORT_ID", "DN_PORTID", "BWPMOT",
    "idm_net", "raw_send", "crypto_ft", "ACTION_REASON", "USDF_",
)

PRINTABLE = re.compile(rb"[ -~]{4,}")
REPRODUCE = ("python tools/extract-sk-np-ipsec-strings.py "
             ".." + chr(92) + "pon" + chr(92) + "vendor-modules" + chr(92) +
             "np_133.ko -o pon" + chr(92) + "np-133-ipsec-strings.txt")


def digest_strings(blob):
    """Every printable run of the blob that carries an evidence token."""
    tokens = tuple(t.lower() for t in TOKENS)
    kept = []
    seen = set()
    total = 0
    for match in PRINTABLE.finditer(blob):
        total += 1
        text = match.group().decode("ascii")
        if not any(t in text.lower() for t in tokens):
            continue
        if text in seen:
            continue
        seen.add(text)
        kept.append(text)
    return kept, total


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("module", type=Path)
    parser.add_argument("-o", "--output", type=Path)
    args = parser.parse_args()
    blob = args.module.read_bytes()
    kept, total = digest_strings(blob)
    md5 = hashlib.md5(blob).hexdigest()
    sha = hashlib.sha256(blob).hexdigest()
    header = [
        "# IPsec evidence strings extracted from the factory NP driver.",
        "# source   : %s" % args.module,
        "# bytes    : %d" % len(blob),
        "# md5      : %s" % md5,
        "# sha256   : %s" % sha,
        "# printable runs in the module : %d" % total,
        "# runs kept by the token filter : %d" % len(kept),
        "# token filter : %s" % ", ".join(TOKENS),
        "# reproduce: %s" % REPRODUCE,
        "# The lines below are the printable runs themselves, one per line,",
        "# in file order.  They are data, not a claim: the gate re-reads them.",
    ]
    body = "\n".join(header + kept) + "\n"
    if args.output:
        args.output.write_text(body, encoding="utf-8", newline="\n")
        print("wrote %s (%d strings)" % (args.output, len(kept)))
    else:
        print(body, end="")


if __name__ == "__main__":
    main()