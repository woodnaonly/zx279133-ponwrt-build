#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Run the 7.3 line's DTS harness and its panel LED gate off-device.

The 6.18 line this file used to drive is retired: its workflow
(.github/workflows/build-sk-d840n.yml) keeps a retired marker and builds
nothing, so reading shell fragments out of it reads a job that no longer
exists.  The line that builds is the 7.3 one
(.github/workflows/build-sk-d840n-73.yml), and its build job is what this
file reads now.

What is deliberately not here: the old file also ran the 6.18 line's
"Clone sources" gate, which proved that the line pinned the Linux tree as
a git submodule and checked that pin before it built.  The 7.3 line does
not clone a submodule - its tree is a tarball pinned by sha256, and the
pin is checked by tools/prepare-sk-kernel-73.py, which is a script and not
a shell fragment this file could execute.  So nothing here claims to test
that pin; the gate that owns it is the one that runs that script.

The two gates this file drives are read out of the workflow and run as
they are written there.  The commands are not paraphrased: they are the
workflow's own lines, with the tool and the output path pointed
somewhere else.
"""
import argparse
import os
from pathlib import Path
import re
import shlex
import shutil
import struct
import subprocess
import sys
import tempfile
import traceback

import yaml

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
from fdtwalk import FDT

SHELL = shutil.which('bash') or 'C:/Program Files/Git/bin/bash.exe'
WORKFLOW = ROOT / '.github/workflows/build-sk-d840n-73.yml'
DTS_GATE = 'Gate: the board device tree compiles against the 7.3 tree'
LED_GATE = 'Gate: the panel LED topology and its kernel support'
BOARD_DTS = ROOT / 'kernel-overlays-73/arch/arm64/boot/dts/zte/zx279133-sk-d840n.dts'


def run(script, directory, env=None):
    # Actions enables errexit by default.  -e keeps that true here, so a
    # command that fails in the workflow's own script stops the step the
    # way it stops the build.
    return subprocess.run([SHELL, '-e', '-c', script], cwd=directory,
                          capture_output=True, text=True, timeout=30, env=env)


def child_env(directories=()):
    """The child's PATH, with the tools' own directories in front of it."""
    env = dict(os.environ)
    extra = [Path(d).as_posix() for d in directories if d]
    if extra:
        env['PATH'] = os.pathsep.join(extra + [env.get('PATH', '')])
    return env


def step_run(steps, name):
    for step in steps:
        if step.get('name') == name:
            return step['run']
    raise AssertionError('the workflow has no step named %r' % name)


def commands_of(block):
    """The run block's commands, verbatim; a backslash keeps the next line."""
    commands, current = [], []
    for line in block.split('\n'):
        if not line.strip():
            current = []
            continue
        current.append(line)
        if line.rstrip().endswith('\\'):
            continue
        commands.append('\n'.join(current))
        current = []
    if current:
        commands.append('\n'.join(current))
    return commands


def resolve(argv):
    """(the command as it shall read it, the directory that holds it)."""
    first = argv[0]
    if os.sep in first or '/' in first:
        path = Path(first)
        return (argv, path.parent) if path.is_file() else (None, None)
    found = shutil.which(first)
    if found:
        # Keep the name the workflow wrote - only the directory is put in
        # front of the child's PATH, so the command stays the workflow's
        # own text.
        return argv, Path(found).parent
    return None, None


def find_cpp(requested):
    """The preprocessor: the one asked for, else cpp, else clang -E."""
    if requested:
        resolved, directory = resolve(shlex.split(requested))
        if not resolved:
            raise SystemExit('::error::the preprocessor %r is not on this machine' % requested)
        return resolved, directory
    for candidate in ('cpp', 'clang -E', 'gcc -E'):
        resolved, directory = resolve(shlex.split(candidate))
        if resolved:
            return resolved, directory
    return None, None


def find_dtc(requested):
    """dtc on PATH, else the local build under work/ (docs/101, 8之十三)."""
    resolved, directory = resolve(requested)
    if resolved:
        return resolved, directory
    if requested == ['dtc']:
        for candidate in sorted(ROOT.glob('work/**/dtc.exe')):
            return [str(candidate)], candidate.parent
    return None, None


def tool_command(command, tool, name):
    """The workflow's command with its tool replaced; the rest is verbatim."""
    if command.startswith(name + ' '):
        return shlex.join(tool) + command[len(name):]
    return command


def compile_script(directory, tree, cpp, dtc, commands):
    """The workflow's own commands, pointed at a fake tree in a temp dir."""
    text = '\n'.join(tool_command(command, dtc, 'dtc') if command.startswith('dtc ')
                     else tool_command(command, cpp, 'cpp') if command.startswith('cpp ')
                     else command
                     for command in commands)
    # Keep all artifacts private to this test instead of writing CI's /tmp
    # filenames.  The commands and their flags remain verbatim.
    text = text.replace('/tmp/', directory.as_posix() + '/')
    variables = ('KT=%s\n' % shlex.quote(tree.as_posix()) +
                 'DTS="$KT/arch/arm64/boot/dts/zte"\n'
                 'PFX="$KT/scripts/dtc/include-prefixes"\n'
                 'f="$DTS/zx279133-sk-d840n.dts"\n')
    return variables + text + '\n'


def led_commands(dtb):
    """The three commands the LED gate runs, against the given blob."""
    return ('python3 tools/check-sk-lan1-led.py --dtb %s' % dtb,
            'python3 tests/test_sk_lan1_led.py --dtb %s' % dtb,
            'python3 tools/check-sk-lan1-led.py --kernel-config "$KC"')


def compile_tests(steps, cpp, cpp_dir, dtc, dtc_dir):
    block = step_run(steps, DTS_GATE)
    every = commands_of(block)
    cpp_command = next(c for c in every if c.startswith('cpp '))
    dtc_command = next(c for c in every if c.startswith('dtc ') and '-O dtb' in c)
    version_command = next(c for c in every if c.startswith('dtc ') and '--version' in c)
    size_command = next(c for c in every if c.startswith('test -s '))
    # The tree layout the workflow builds its paths out of.  The fake tree
    # below has the same shape, so these four lines are what the test
    # mirrors, and a workflow that changes them fails here instead of
    # quietly testing something else.
    for expected in ('KT="$KERNEL_TREE"',
                     'DTS=$KT/arch/arm64/boot/dts/zte',
                     'PFX=$KT/scripts/dtc/include-prefixes',
                     'f=$DTS/zx279133-sk-d840n.dts'):
        assert expected in block, 'the workflow no longer says %r' % expected
    with tempfile.TemporaryDirectory(prefix='sk-led-dtc-') as tmp:
        directory = Path(tmp)
        tree = directory / 'tree'
        dts = tree / 'arch/arm64/boot/dts/zte'
        dts.mkdir(parents=True)
        (tree / 'scripts/dtc/include-prefixes').mkdir(parents=True)
        (tree / 'include').mkdir(parents=True)
        (dts / 'panel.h').write_text(
            '#define PANEL_PIN 2\n#define ACTIVE_LOW 1\n'
            '#define GREEN 2\n#define LAN "lan"\n', encoding='utf-8')
        board = dts / 'zx279133-sk-d840n.dts'
        board.write_text('/dts-v1/;\n#include "panel.h"\n'
                         '/ { gpios = <PANEL_PIN ACTIVE_LOW>; '
                         'color = <GREEN>; function = LAN; '
                         'linux,default-trigger = "default-on"; };\n', encoding='utf-8')
        script = compile_script(directory, tree, cpp, dtc,
                                [version_command, cpp_command, dtc_command, size_command])
        env = child_env((cpp_dir, dtc_dir))
        result = run(script, directory, env=env)
        assert result.returncode == 0, result.stdout + result.stderr
        blob = (directory / 'sk-d840n.dtb').read_bytes()
        props, = [n['props'] for n in FDT(blob).nodes]
        assert props['gpios'] == struct.pack('>II', 2, 1), props
        assert props['color'] == struct.pack('>I', 2), props
        assert props['function'] == b'lan\0', props
        assert props['linux,default-trigger'] == b'default-on\0', props
        predefines = subprocess.run(cpp + ['-dM', '-x', 'assembler-with-cpp', '-'],
                                    input='', capture_output=True, text=True, timeout=30)
        assert predefines.returncode == 0, predefines.stderr
        if any(line.startswith('#define linux ') for line in predefines.stdout.splitlines()):
            # The original Linux failure: cpp's predefined linux=1 silently
            # renames a valid DT property; dtc accepts the resulting wrong
            # name.
            result = run(script.replace('-undef ', ''), directory, env=env)
            assert result.returncode == 0, result.stdout + result.stderr
            broken, = [n['props'] for n in FDT((directory / 'sk-d840n.dtb').read_bytes()).nodes]
            assert 'linux,default-trigger' not in broken, broken
            assert broken['1,default-trigger'] == b'default-on\0', broken
            print('PASS: removing -undef reproduces linux,default-trigger becoming 1,default-trigger')
        else:
            print('NOTE: the preprocessor has no Linux builtin; a Linux target is needed '
                  'for the macro-collision control')
        # Raw dtc cannot expand these includes and these macros.
        result = subprocess.run(dtc + ['-q', '-I', 'dts', '-O', 'dtb', '-o',
                                       str(directory / 'raw.dtb'), str(board)],
                                capture_output=True, text=True, timeout=30)
        assert result.returncode != 0, 'raw DTS incorrectly passed without preprocessing'
        # Compile the actual changed port, not only a hand-written LED
        # fixture.  #339 added leds before phy-mode and the synthetic DTB
        # tests missed DTS's requirement that properties precede all child
        # nodes.
        actual = BOARD_DTS.read_text(encoding='utf-8')
        start = actual.index('\t\t\tport@8 {')
        end = actual.index('\n\t\t\t};', start) + len('\n\t\t\t};')
        port = actual[start:end]
        prefix = ('/dts-v1/;\n#define LED_COLOR_ID_GREEN 2\n'
                  '#define LED_FUNCTION_LAN "lan"\n/ {\n')
        board.write_text(prefix + port + '\n};\n', encoding='utf-8')
        result = run(script, directory, env=env)
        assert result.returncode == 0, 'actual LAN1 port DTS rejected:\n' + result.stdout + result.stderr
        compiled = {node['path']: node['props']
                    for node in FDT((directory / 'sk-d840n.dtb').read_bytes()).nodes}
        assert compiled['/port@8']['phy-mode'] == b'2500base-x\0'
        assert compiled['/port@8/fixed-link']['speed'] == struct.pack('>I', 2500)
        assert compiled['/port@8/leds/led@0']['label'] == b'skyworth:green:lan1\0'
        property_line = '\n\t\t\t\tphy-mode = "2500base-x";'
        assert port.count(property_line) == 1
        broken_port = port.replace(property_line, '', 1).replace(
            '\n\t\t\t\t};', '\n\t\t\t\t};' + property_line, 1)
        board.write_text(prefix + broken_port + '\n};\n', encoding='utf-8')
        result = run(script, directory, env=env)
        assert result.returncode != 0, 'property after LAN1 subnode incorrectly accepted'
        assert 'Properties must precede subnodes' in result.stdout + result.stderr
        print('PASS: actual LAN1 port compiles and a property-after-subnode mutation reproduces #339')
        board.write_text('/dts-v1/;\n/ { broken = <; };\n', encoding='utf-8')
        result = run(script, directory, env=env)
        assert result.returncode != 0, 'invalid DTS incorrectly passed the gate'
        board.write_text('/dts-v1/;\n#include "missing.h"\n/ {};\n', encoding='utf-8')
        result = run(script, directory, env=env)
        assert result.returncode != 0, 'missing include incorrectly passed the gate'
    print('PASS: the workflow DTS harness expands real macros and rejects raw DTS, '
          'syntax and include failures')


def shape_tests(steps):
    """What the two gates say to each other, read out of the workflow."""
    compile_block = step_run(steps, DTS_GATE)
    led_block = step_run(steps, LED_GATE)
    dtc_command = next(c for c in commands_of(compile_block)
                       if c.startswith('dtc ') and '-O dtb' in c)
    written = re.search(r'-o\s+(\S+)', dtc_command).group(1)
    for command in led_commands(written):
        assert command in led_block, 'the LED gate does not run %r' % command
    assert led_block.lstrip().startswith('set -e'), 'the LED gate does not stop at the first failure'
    print('PASS: the LED gate reads the blob the DTS gate wrote (%s) and stops at '
          'the first failing check' % written)


def led_tests(steps, version):
    """The LED gate, run as the workflow runs it."""
    block = step_run(steps, LED_GATE)
    dtc_command = next(c for c in commands_of(step_run(steps, DTS_GATE))
                       if c.startswith('dtc ') and '-O dtb' in c)
    written = re.search(r'-o\s+(\S+)', dtc_command).group(1)
    commands = led_commands(written)
    python = shlex.quote(Path(sys.executable).as_posix())
    for statuses in ((0, 0, 0), (7, 9, 0), (0, 9, 0)):
        with tempfile.TemporaryDirectory(prefix='sk-led-gate-') as tmp:
            directory = Path(tmp)
            config = directory / ('openwrt/build_dir/target-a/linux-b/linux-%s/.config'
                               % version)
            config.parent.mkdir(parents=True)
            config.write_text('# CONFIG_ZTE_ZX279133_LAN1_LED is not set\n', encoding='utf-8')
            markers = directory / 'markers'
            markers.mkdir()
            env = child_env()
            env['KVER'] = version
            env['SK_LED_MARKER_DIR'] = markers.as_posix()
            script = block
            for index, (command, status) in enumerate(zip(commands, statuses)):
                env['SK_LED_STATUS_%d' % index] = str(status)
                program = ('import os,sys;'
                           "open(os.environ['SK_LED_MARKER_DIR'] + '/gate%d', 'w').close();"
                           "sys.exit(int(os.environ['SK_LED_STATUS_%d']))" % (index, index))
                script = script.replace(command, python + ' -c ' + shlex.quote(program))
            result = run(script, directory, env=env)
            failed = next((index for index, status in enumerate(statuses) if status),
                          len(statuses))
            expected = statuses[failed] if failed < len(statuses) else 0
            assert result.returncode == expected, (
                'the LED gate exited %d, expected %d\n%s%s'
                % (result.returncode, expected, result.stdout, result.stderr))
            for index in range(len(statuses)):
                marker = markers / ('gate%d' % index)
                if index <= failed:
                    assert marker.is_file(), 'the check %d did not run' % index
                else:
                    assert not marker.exists(), ('the check %d ran after the step had '
                                                 'already failed' % index)
    print('PASS: the LED gate keeps the status of the first failing check and runs '
          'nothing after it')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--cpp', default=None,
                        help='the preprocessor, e.g. "zig cc -E"; default: cpp, '
                             'else the first of clang -E and gcc -E this machine has')
    parser.add_argument('--dtc', nargs='+', default=['dtc'],
                        help='the device tree compiler, e.g. "dtc"')
    parser.add_argument('--require-tools', action='store_true',
                        help='fail instead of skipping when the preprocessor or dtc is missing')
    args = parser.parse_args()
    requested = []
    for item in args.dtc:
        requested.extend(shlex.split(item))
    document = yaml.safe_load(WORKFLOW.read_text(encoding='utf-8'))
    steps = document['jobs']['build']['steps']
    # The kernel version the workflow itself names, so the fixture below is
    # the tree the gate looks for and not a version written into a test.
    version = document['env']['KVER']
    shape_tests(steps)
    cpp, cpp_dir = find_cpp(args.cpp)
    dtc, dtc_dir = find_dtc(requested)
    if cpp is None or dtc is None:
        if args.require_tools:
            raise SystemExit('::error::this gate needs a preprocessor and a dtc: '
                             'cpp=%r dtc=%r' % (cpp, dtc))
        print('NOTE: no preprocessor (%r) and no dtc (%r) on this machine: the DTS '
              'harness is not exercised here' % (cpp, dtc))
    else:
        print('NOTE: the preprocessor is %r and the compiler is %r'
              % (' '.join(cpp), ' '.join(dtc)))
        compile_tests(steps, cpp, cpp_dir, dtc, dtc_dir)
    led_tests(steps, version)


if __name__ == '__main__':
    try:
        main()
    except Exception:
        # Public Actions annotations remain readable when raw logs require login.
        message = traceback.format_exc()[-6000:]
        message = message.replace('%', '%25').replace('\r', '').replace('\n', '%0A')
        print('::error::LED CI regression failed: ' + message, flush=True)
        raise
