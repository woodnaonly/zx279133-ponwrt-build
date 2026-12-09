#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Every `run:` block in every workflow must parse as shell.

Wired into CI `check-gates` and collected by pytest via `test_workflow_shell_parses()`.

THE BUG THIS EXISTS FOR
-----------------------
The driver gate wraps a long awk program in shell single quotes. A comment inside that
program read "the gate's own offline rehearsal". The apostrophe closed the quote 53 lines
early, so the step could not run at all - and `bash` blamed an innocent `gsub()` 24 lines
further down. The gate that round 24 spent its effort repairing had never executed once.

Nothing caught it because:
  * YAML parsing only proves the YAML structure, not the shell inside `run:` blocks;
  * the YAML parser had no reason to look inside a block scalar.

CALIBRATION
-----------
A detector that has never fired is not evidence. Each of the two behaviours below is
checked against a case that must trip it, before it is trusted on the real files.
"""
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile

import yaml

REPO = Path(__file__).resolve().parents[1]
WF_DIR = REPO / '.github' / 'workflows'


def _find_bash():
    found = shutil.which('bash')
    if found:
        return found
    for cand in (r'C:\Program Files\Git\bin\bash.exe', r'C:\Program Files\Git\usr\bin\bash.exe'):
        if Path(cand).is_file():
            return cand
    return 'bash'

P = 0
F = 0


def ok(msg):
    global P
    P += 1
    print('  PASS %s' % msg)


def bad(msg, detail=''):
    global F
    F += 1
    print('  FAIL %s' % msg)
    for line in str(detail).splitlines()[:12]:
        print('       %s' % line)


def shparse(text, shell=None):
    if shell is None:
        shell = _find_bash()
    with tempfile.NamedTemporaryFile('w', suffix='.sh', delete=False,
                                     encoding='utf-8', newline='\n') as f:
        f.write(text)
        p = f.name
    try:
        r = subprocess.run([shell, '-n', p], capture_output=True, text=True)
        return r.returncode, (r.stderr or '').strip()
    finally:
        os.unlink(p)


def blocks():
    for name in sorted(os.listdir(WF_DIR)):
        if not name.endswith(('.yml', '.yaml')):
            continue
        doc = yaml.safe_load(open(os.path.join(WF_DIR, name), encoding='utf-8'))
        for jname, job in (doc.get('jobs') or {}).items():
            default_shell = ((job.get('defaults') or {}).get('run') or {}).get('shell') or ''
            for i, step in enumerate(job.get('steps') or []):
                run = step.get('run')
                step_shell = step.get('shell') or default_shell
                if run and step_shell not in ('pwsh', 'powershell', 'cmd'):
                    yield name, jname, i, (step.get('name') or step.get('uses')
                                           or '(unnamed)'), run


def main():
    global P, F
    P = 0
    F = 0
    print('=== 1. the detector can tell broken shell from clean shell ===')
    rc, _ = shparse('set -eu\necho ok\nfor i in 1 2; do echo "$i"; done\n')
    if rc == 0:
        ok('a clean script parses')
    else:
        bad('a clean script should parse', rc)
    rc, err = shparse("set -eu\necho 'unterminated\n")
    if rc != 0:
        ok('and an unterminated quote is reported (rc=%d)' % rc)
    else:
        bad('the detector cannot see an unterminated quote - it is useless')
    # the exact shape of the real bug: a comment apostrophe inside a quoted program
    tricky = """set -eu
awk '
  function f() { return 1 }
  # the gate's own rehearsal saw nothing
  BEGIN { print f() }
' /dev/null
"""
    rc, _ = shparse(tricky)
    if rc != 0:
        ok('and an apostrophe inside a quoted program is reported - the exact real failure')
    else:
        bad('the detector cannot see the failure that actually happened', rc)

    print('\n=== 2. every run: block in every workflow parses as shell ===')
    allb = list(blocks())
    nwf = len({b[0] for b in allb})
    print('     %d run: blocks across %d workflows' % (len(allb), nwf))
    if len(allb) >= 30:
        ok('the sweep found the workflows at all (%d blocks)' % len(allb))
    else:
        bad('only %d run: blocks found - the sweep is not reading the files' % len(allb))

    broken = []
    for name, jname, i, label, run in allb:
        rc, err = shparse(run)
        if rc != 0:
            broken.append((name, jname, i, label, err, run))

    if broken:
        for name, jname, i, label, err, run in broken:
            bad('%s :: %s :: step %d (%s) does not parse' % (name, jname, i, label),
                err.splitlines()[0] if err else '(no message)')
            m = re.search(r'line (\d+)', err)
            if m:
                lines = run.split('\n')
                ln = int(m.group(1))
                # Find the earliest apostrophe at or before the line bash complained about:
                # that is where the quote really closed, not where bash noticed.
                for k in range(min(ln, len(lines))):
                    if "'" in lines[k] and k > 0 and lines[k].lstrip().startswith('#'):
                        bad('  the apostrophe is on the step\'s line %d: %s' % (k + 1, lines[k].strip()))
                        break
    else:
        ok('all %d run: blocks parse as shell' % len(allb))

    print('\n=== 3. no apostrophe inside any single-quoted awk program ===')
    found = 0
    for name, jname, i, label, run in allb:
        lines = run.split('\n')
        inside = False
        for n, line in enumerate(lines, 1):
            opens = re.match(r"\s*awk\s+'", line)
            if opens:
                inside = True
                continue
            if inside:
                body = line
                # the closing delimiter itself is expected
                if re.match(r"^\s*'\s", line):
                    inside = False
                    continue
                if "'" in body and body.lstrip().startswith('#'):
                    found += 1
                    bad('%s :: step %d line %d: apostrophe inside a quoted program'
                        % (name, i, n), body.strip())
    if not found:
        ok('no comment inside a quoted awk program contains an apostrophe')

    print('\n=== 4. the driver gate step specifically ===')
    gate = [(n, j, i, l, r) for n, j, i, l, r in allb
            if n == 'build-sk-d840n-73.yml'
            and l == 'Gate: every compatible the device tree names has a driver']
    if len(gate) == 1:
        ok('the gate step is found, exactly one')
        n, j, i, l, r = gate[0]
        rc, err = shparse(r)
        if rc == 0:
            ok('and it parses')
        else:
            bad('the driver gate step does not parse', err)
        if 'tools/check-sk-dtb-compat.py' in r and '--dts' in r and '--image' in r:
            ok('and it invokes check-sk-dtb-compat.py with --dts and --image')
        else:
            bad('the gate step no longer invokes check-sk-dtb-compat.py with --dts/--image')
    else:
        bad('expected exactly one 7.3 compatible driver-gate step, found %d' % len(gate))

    print('\n=== %d passed, %d failed ===' % (P, F))
    return 1 if F else 0


def test_workflow_shell_parses():
    assert main() == 0


if __name__ == '__main__':
    sys.exit(main())
