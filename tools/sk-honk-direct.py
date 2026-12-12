#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Prepare a limited, opt-in SK-D840N RAM experiment; never change live rules."""
import argparse
import difflib
import hashlib
import ipaddress
import json
import os
from pathlib import Path
import re
import sys
import tempfile

FW4 = Path('package/network/config/firewall4')
PIN = '3722eadc088c3ab81389596ca9796112b436583a'
PATCH = 'sk-patches/008-sk-honk-direct-only.patch'
TEMPLATE = 'root/usr/share/firewall4/templates/ruleset.uc'
OWNER = '# sk-honk-direct-v1 sha256: '
MARK = 0x00190000
CLASSIFIED = 0x40000000
# Context from pinned firewall4 after 003-fw4-no-multicast-offload.patch.
BROAD = '''{% if (length(flowtable_devices) > 0): %}
		meta nfproto ipv4 meta l4proto { tcp, udp } ip daddr != 224.0.0.0/4 flow offload @ft;
		meta nfproto ipv6 meta l4proto { tcp, udp } ip6 daddr != ff00::/8 flow offload @ft;
{% endif %}
'''
CONTEXT = '''	chain forward {
		type filter hook forward priority filter; policy {{ fw4.forward_policy(true) }};

''' + BROAD + """{% fw4.includes('chain-prepend', 'forward') %}
		ct state vmap { established : accept, related : accept{% if (fw4.default_option("drop_invalid")): %}, invalid : drop{% endif %} } comment "!fw4: Handle forwarded flows"
{% for (let rule in fw4.rules("forward")): %}
"""


def unique(pairs):
    obj = dict(pairs)
    if len(obj) != len(pairs):
        raise ValueError('duplicate JSON key')
    return obj


def address(value, client):
    if not isinstance(value, str) or '%' in value:
        raise ValueError('literal address required')
    ip = ipaddress.ip_address(value)
    def inside(*nets):
        return any(ip in ipaddress.ip_network(s) for s in nets)
    # Documentation ranges are permitted for isolated tests, never Fake-IP pools.
    if ip.version == 4:
        if client:
            ok = inside('10.0.0.0/8', '172.16.0.0/12', '192.168.0.0/16') and int(ip) % 256 not in (0, 255)
        else:
            ok = (ip.is_global or inside('192.0.2.0/24', '198.51.100.0/24', '203.0.113.0/24')) and not inside(
                '0.0.0.0/8', '224.0.0.0/3', '198.18.0.0/15', '192.0.0.0/24')
    else:
        ok = ((client and inside('fc00::/7')) or
              (inside('2000::/3') and (ip.is_global or inside('2001:db8::/32'))
               and not inside('2002::/16', '2001::/32')))
    if not ok:
        raise ValueError('unsupported client or peer address')
    return ip


def load_policy(path):
    data = json.loads(Path(path).read_text(encoding='utf-8'), object_pairs_hook=unique)
    if not isinstance(data, list) or not 1 <= len(data) <= 64:
        raise ValueError('expected 1..64 explicit direct entries')
    entries = []
    for row in data:
        if not isinstance(row, dict) or set(row) != {'client', 'mac', 'peer', 'proto', 'dport', 'wan'}:
            raise ValueError('need client, mac, peer, proto, dport and wan only')
        client, peer = address(row['client'], True), address(row['peer'], False)
        mac, proto, port, wan = (row[k] for k in ('mac', 'proto', 'dport', 'wan'))
        if client.version != peer.version or client == peer:
            raise ValueError('address family or peer mismatch')
        if (not isinstance(mac, str) or not re.fullmatch(r'(?:[0-9a-fA-F]{2}:){5}[0-9a-fA-F]{2}', mac)
                or int(mac[:2], 16) & 1 or mac == '00:00:00:00:00:00'):
            raise ValueError('need a unicast LAN MAC')
        if proto not in ('tcp', 'udp') or type(port) is not int or port not in (80, 443) and not 1024 <= port <= 65535:
            raise ValueError('expected TCP/UDP application service')
        if port in (1900, 4500, 5353, 5355, 8530, 12345):
            raise ValueError('reserved service')
        if (not isinstance(wan, str) or not re.fullmatch(r'eth0(?:\.[1-9][0-9]{0,3})?|pppoe-wan', wan)
                or '.' in wan and int(wan.split('.')[1]) > 4094):
            raise ValueError('unsupported WAN device')
        entry = client, mac.lower(), peer, proto, port, wan
        if entry in entries:
            raise ValueError('duplicate entry')
        entries.append(entry)
    return entries


def chain(entries):
    # This is a later *forward* base chain, not an allow verdict or a prerouting
    # shortcut. Never program flowtable entries from replies or a ct mark alone.
    lines = ['{% if (length(flowtable_devices) > 0 && fw4.default_option("flow_offloading_hw")): %}',
             '\tchain sk_honk_direct {',
             '\t\ttype filter hook forward priority 300; policy accept;',
             '\t\tct status dnat return',
             '\t\tct status expected return']
    for n, (src, mac, dst, proto, port, wan) in enumerate(entries, 1):
        ip = 'ip' if src.version == 4 else 'ip6'
        proto_guard = 'ip frag-off & 0x3fff == 0' if src.version == 4 else f'ip6 nexthdr {proto}'
        lines.append(
            f'\t\tiifname "br-lan" oifname "{wan}" ether saddr {mac} '
            f'meta mark 0x{CLASSIFIED | MARK:08x} ct mark 0 ct direction original '
            f'ct state established ct status seen-reply {ip} saddr {src} {ip} daddr {dst} '
            f'{proto_guard} {proto} sport 1024-65535 {proto} dport {port} '
            f'counter flow offload @ft comment "sk-honk-candidate-{n}"')
    lines += ['\t}', '{% endif %}', '']
    return '\n'.join(lines) + '\n'


def patch(entries):
    new = chain(entries) + CONTEXT.replace(BROAD, '')
    diff = ''.join(difflib.unified_diff(CONTEXT.splitlines(True), new.splitlines(True),
                                        'a/' + TEMPLATE, 'b/' + TEMPLATE))
    # A single hunk must cover both deleting the rules and adding their replacement.
    if diff.count('@@ -') != 1:
        raise ValueError('unexpected patch layout')
    diff = diff.replace('@@ -1,', '@@ -137,').replace(' +1,', ' +137,')
    return OWNER + hashlib.sha256(diff.encode()).hexdigest() + '\n' + diff


def stage(root, series, mode, honk):
    path = root / FW4 / PATCH
    enabled = os.environ.get('SK_HONK_DIRECT', '0')
    filename = os.environ.get('SK_HONK_DIRECT_POLICY', '')
    if enabled not in ('0', '1'):
        raise ValueError('SK_HONK_DIRECT must be 0 or 1')
    if path.is_symlink() or not path.resolve().is_relative_to(root.resolve()):
        raise ValueError('unsafe firewall patch location')
    if path.exists():
        header, _, body = path.read_text().partition('\n')
        if header != OWNER + hashlib.sha256(body.encode()).hexdigest():
            raise ValueError('refusing to replace unowned or changed patch')
    if enabled == '0':
        if filename:
            raise ValueError('SK_HONK_DIRECT_POLICY requires explicit SK_HONK_DIRECT=1')
        path.unlink(missing_ok=True)
        return
    if (series, mode, honk) != ('7.3', 'initramfs', '1'):
        raise ValueError('requires SK-D840N 7.3 RAM with Honk')
    if not Path(filename).is_absolute():
        raise ValueError('set an absolute SK_HONK_DIRECT_POLICY path')
    recipe = (root / FW4 / 'Makefile').read_text()
    if ('PKG_SOURCE_VERSION:=' + PIN not in recipe or 'PATCH_DIR:=./sk-patches' not in recipe
            or not (path.parent / '003-fw4-no-multicast-offload.patch').is_file()):
        raise ValueError('not the pinned SK firewall4 overlay')
    rendered = patch(load_policy(filename))
    with tempfile.NamedTemporaryFile(dir=path.parent, mode='w', delete=False) as tmp:
        tmp.write(rendered)
    os.replace(tmp.name, path)
    print('SK Honk direct-only fw4 profile staged (requires live HW probe and exact direct marks)')


def main():
    p = argparse.ArgumentParser(description=__doc__)
    modes = p.add_subparsers(dest='action', required=True)
    for mode in ('rules', 'chain'):
        modes.add_parser(mode).add_argument('policy')
    s = modes.add_parser('stage')
    s.add_argument('series')
    s.add_argument('mode')
    s.add_argument('honk')
    args = p.parse_args()
    if args.action == 'stage':
        stage(Path.cwd(), args.series, args.mode, args.honk)
    elif args.action == 'chain':
        print(chain(load_policy(args.policy)), end='')
    else:
        for src, mac, dst, proto, port, _ in load_policy(args.policy):
            print(f'sip({src}) && mac({mac}) && dip({dst}) && l4proto({proto}) && '
                  f'sport(1024-65535) && dport({port}) -> direct(mark: 0x{MARK:08x}, must)')


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError) as error:
        sys.exit(f'sk-honk-direct: {error}')
