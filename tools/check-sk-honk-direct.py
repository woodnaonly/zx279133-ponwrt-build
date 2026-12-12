#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Compare saved ZX279133 ACL164 dumps, not merely nft eligibility counters."""
import argparse
import ipaddress
from pathlib import Path
import re
import sys

LINE = re.compile(
    r'id=(\d+) v([46]) proto=(\d+) (\[?[0-9a-fA-F:.]+\]?):(\d+)->'
    r'(\[?[0-9a-fA-F:.]+\]?):(\d+) out=\d+ .*#49=(\d+) age=\d+ pkts=(\d+) bytes=(\d+)')
PROTO = {'tcp': 6, 'udp': 17}


def flow(words):
    proto, src, sport, dst, dport = words
    src, dst = ipaddress.ip_address(src), ipaddress.ip_address(dst)
    if (src.version != dst.version or proto not in PROTO
            or not 1 <= int(sport) <= 65535 or not 1 <= int(dport) <= 65535):
        raise ValueError('expected tcp/udp and one complete numeric 5-tuple')
    return (PROTO[proto], src, int(sport), dst, int(dport))


def dump(path):
    s = Path(path).read_text(encoding='ascii')
    if s.count('[acl164_rules]') != 1 or not s.endswith('# end\n'):
        raise ValueError(f'{path}: missing or incomplete ACL164 dump')
    result = {}
    for line in s.removesuffix('# end\n').split('[acl164_rules]', 1)[1].strip().splitlines():
        if line.startswith('['):
            break
        if not line.strip():
            continue
        row = LINE.fullmatch(line.strip())
        if not row:
            raise ValueError(f'{path}: unknown ACL164 row')
        rid, af, proto, src, sport, dst, dport, index, packets, size = row.groups()
        src, dst = ipaddress.ip_address(src.strip('[]')), ipaddress.ip_address(dst.strip('[]'))
        if src.version != int(af) or dst.version != int(af):
            raise ValueError('unexpected address family')
        key = int(proto), src, int(sport), dst, int(dport)
        if key in result:
            raise ValueError(f'{path}: ambiguous duplicate tuple')
        result[key] = (int(rid), int(index), int(packets), int(size))
    return result


def check(args):
    direct, proxy = flow(args.direct), flow(args.proxy)
    if direct == proxy:
        raise ValueError('use distinct test flows')
    a, b, end = map(dump, (args.before, args.after, args.cleared))
    def reverse(key):
        proto, src, sport, dst, dport = key
        return proto, dst, dport, src, sport
    if any(proxy in sample or reverse(proxy) in sample for sample in (a, b, end)):
        raise ValueError('proxy tuple appears in hardware')
    if direct in end or reverse(direct) in end:
        raise ValueError('direct tuple remained after teardown')
    if direct not in a or direct not in b:
        raise ValueError('no continuous forward direct entry')
    v, w = a[direct], b[direct]
    if not v[1] or v[:2] != w[:2] or w[2] <= v[2] or w[3] <= v[3]:
        raise ValueError('STAT49 absent, changed, reset, or not advancing')
    print(f'ACL164 samples: direct +{w[2]-v[2]} packets +{w[3]-v[3]} bytes; '
          'proxy tuple not observed; direct tuple gone after teardown. '
          'Not proof of continuous exclusion or NAT-translated reverse direction.')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('before', 'after', 'cleared'):
        parser.add_argument(name)
    for name in ('direct', 'proxy'):
        parser.add_argument('--' + name, nargs=5, required=True,
                            metavar=('PROTO', 'SRC', 'SPORT', 'DST', 'DPORT'))
    try:
        check(parser.parse_args())
    except (OSError, ValueError) as error:
        sys.exit('inconclusive or failed: ' + str(error))
