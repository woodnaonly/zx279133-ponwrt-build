#!/usr/bin/env python3
"""Contract test for the zrec recovery service - runs on the PC, no toolchain.

The first real compile of zrec.c happens ~40 minutes into a CI build, and the
first real load of the page happens over a serial console on a board that is
currently unreachable. Both are expensive places to discover that a key the
shell writes is not the key the server reads, or that a phase string has no
translation. Everything here is checkable from the four source files alone.
"""
import re
import shutil
import subprocess
import sys
from pathlib import Path

PKG = Path(__file__).resolve().parent.parent / "overlays/package/utils/zrec"
SERVER = (PKG / "src/zrec.c").read_text(encoding="utf-8")
OPS = (PKG / "files/usr/libexec/zrec-ops").read_text(encoding="utf-8")
RUNNER = (PKG / "files/usr/sbin/zrec-run").read_text(encoding="utf-8")
BRINGUP = (PKG / "files/usr/libexec/zrec-bringup").read_text(encoding="utf-8")
# Statement-order checks below must not be fooled by the header comments, which
# describe the very commands being ordered.
BRINGUP_CODE = "\n".join(l for l in BRINGUP.splitlines() if not l.lstrip().startswith("#"))
PREINIT = (PKG / "files/lib/preinit/85_zrec").read_text(encoding="utf-8")
BOOT = (PKG / "files/etc/rc.d/S21zrec").read_text(encoding="utf-8")
PAGE = (PKG / "files/www/zrec/index.html").read_text(encoding="utf-8")
MAKEFILE = (PKG / "Makefile").read_text(encoding="utf-8")

failures = []


def check(name, ok, detail=""):
    print(("PASS  " if ok else "FAIL  ") + name + ("  " + detail if detail else ""))
    if not ok:
        failures.append(name)


def _find_bash():
    found = shutil.which("bash")
    if found:
        return found
    for cand in (r"C:\Program Files\Git\bin\bash.exe", r"C:\Program Files\Git\usr\bin\bash.exe"):
        if Path(cand).is_file():
            return cand
    return "bash"


def _find_sh():
    found = shutil.which("sh")
    if found:
        return found
    for cand in (r"C:\Program Files\Git\usr\bin\sh.exe", r"C:\Program Files\Git\bin\sh.exe"):
        if Path(cand).is_file():
            return cand
    return _find_bash()


def sh_syntax(name, path):
    r_sh = subprocess.run([_find_sh(), "-n", str(path)], capture_output=True, text=True)
    check("sh -n syntax: " + name, r_sh.returncode == 0, r_sh.stderr.strip())
    r_bash = subprocess.run([_find_bash(), "-n", str(path)], capture_output=True, text=True)
    check("bash -n syntax: " + name, r_bash.returncode == 0, r_bash.stderr.strip())


def main():
    failures.clear()
    # 1. shell syntax of everything that runs on the board
    sh_syntax("zrec-ops", PKG / "files/usr/libexec/zrec-ops")
    sh_syntax("zrec-run", PKG / "files/usr/sbin/zrec-run")
    sh_syntax("zrec-bringup", PKG / "files/usr/libexec/zrec-bringup")
    sh_syntax("85_zrec", PKG / "files/lib/preinit/85_zrec")
    sh_syntax("S21zrec", PKG / "files/etc/rc.d/S21zrec")

    # 2. the verbs the page can post must exist in the server whitelist AND in ops
    page_ops = set(re.findall(r"operation:'([a-z-]+)'", PAGE)) | set(
        re.findall(r'data-action="([a-z-]+)"', PAGE))
    server_ops = set(re.findall(r'"([a-z-]+)"\s*[,\s]',
                                re.search(r"static const char \*const v\[\] = \{(.*?)\};",
                                          SERVER, re.S).group(1)))
    ops_handled = set()
    for m in re.findall(r"^(.+?)\)\n", OPS, re.M):
        for v in m.split("|"):
            v = v.strip().strip('"')
            if re.fullmatch(r"[a-z-]+", v):
                ops_handled.add(v)
    check("page posts only known verbs: %s" % sorted(page_ops),
          page_ops <= server_ops, str(sorted(page_ops - server_ops)))
    check("server whitelist is handled by zrec-ops",
          server_ops <= (ops_handled | {"cancel"}), str(sorted(server_ops - ops_handled - {"cancel"})))

    # 3. state keys: whatever shell code writes must be something the server reads
    written = set(re.findall(r"set_kv\s+([a-z_]+)", OPS)) | set(
        re.findall(r'printf .*>"?\$ZROOT/([a-z_]+)', RUNNER))
    read = set(re.findall(r'kv_(?:get|num|set)\("([a-z_]+)"', SERVER))
    check("ops writes only keys the server knows: %s" % sorted(written),
          written <= read, str(sorted(written - read)))
    # addr/netif are what /api/env shows, and they are the only written record of
    # "this board has a usable port" that survives without a browser.
    bringup_writes = set(re.findall(r'"\$ZROOT/(addr|netif)"', BRINGUP))
    check("zrec-bringup publishes addr and netif", {"addr", "netif"} <= bringup_writes,
          str(sorted({"addr", "netif"} - bringup_writes)))
    check("zrec-bringup is idempotent (a preinit hook plus rc.d must not stack loops)",
          "pidof zrec" in BRINGUP)
    check("rc.d entry delegates to bringup instead of duplicating it",
          "zrec-bringup" in BOOT and "/usr/sbin/zrec " not in BOOT)

    # run39 board rounds: the loop's serial console went mute about five seconds into
    # the boot - the moment the first version of this loop ran - and it had already
    # called `ip link set eth0 up`, which is also the command that took a healthy
    # `Link is Up 1Gbps` back down one second later. Three properties are now part
    # of the contract: leave a record before anything that can kill the console, put
    # the address on before forcing a link, and force a link only after the driver
    # has had its own chance at it and only where sysfs says there is no carrier.
    bc = BRINGUP_CODE.splitlines()
    link_at = [i for i, l in enumerate(bc) if "ip link set" in l]
    guarded = [i for i in link_at
               if any("$force" in bc[j] for j in range(max(0, i - 4), i))
               and any("carrier" in bc[j] for j in range(max(0, i - 3), i))]
    check("every ip link set is behind both the grace and a carrier read",
          bool(link_at) and guarded == link_at,
          "%d/%d guarded" % (len(guarded), len(link_at)))
    addr_at = BRINGUP_CODE.find('"$ZROOT/addr"')
    ip_at = min(BRINGUP_CODE.find("ip addr "), BRINGUP_CODE.find("ip link set"))
    check("zrec-bringup publishes its evidence before it touches a netdev",
          0 <= addr_at < ip_at, "addr@%d first ip@%d" % (addr_at, ip_at))
    up_at = BRINGUP_CODE.find("/proc/uptime")
    check("the link grace is measured from uptime, not from a loop counter",
          0 <= up_at < BRINGUP_CODE.find("ip link set"), "uptime@%d" % up_at)
    # The netdev list is rebuilt per iteration; the first version appended to a
    # list that was only cleared before the loop, so $ZROOT/netif ended up as
    # " eth0 eth1 eth0 eth1 eth0 eth1" and the change guard never fired.
    check("zrec-bringup rescans instead of accumulating the netdev list",
          BRINGUP.count("scan") >= 3 and "last=\"$nets $car\"" in BRINGUP)

    # /lib/preinit files are sourced by the init script: a top-level command there
    # runs during the boot, and a blocking one is a board that never finishes.
    preinit_calls = [l for l in PREINIT.splitlines()
                     if l and not l.startswith(("#", "boot_hook_add", "}", "zrec_recovery(", "\t"))]
    check("85_zrec only defines and registers: %s" % preinit_calls,
          preinit_calls == [], str(preinit_calls))
    check("85_zrec registers both hooks",
          "boot_hook_add preinit_main zrec_recovery" in PREINIT and
          "boot_hook_add failsafe zrec_recovery" in PREINIT)
    check("85_zrec calls bringup", "zrec-bringup" in PREINIT)

    # 4. phase strings must be translatable, or the status line shows a raw key
    phases = set(re.findall(r'(?:kv_set\("phase", "|set_kv phase )"?([a-z-]+)"?', SERVER)) | \
             set(re.findall(r'set_kv phase ([a-z-]+)', OPS)) | \
             set(re.findall(r'phase = "([a-z-]+)"', SERVER))
    dict_keys_block = re.search(r"const words=\{(.*?)\n\};", PAGE, re.S).group(1)
    keypat = re.compile(r"(?:^|[,{])\s*'?([a-zA-Z][a-zA-Z0-9-]*)'?:")
    zh_part = dict_keys_block.split("en:{")[0]
    zh = set(keypat.findall(zh_part[zh_part.index("zh:{") + 3:]))
    en = set(keypat.findall(dict_keys_block.split("en:{")[1]))
    dict_keys = zh & en
    check("every phase has a translation: %s" % sorted(phases),
          phases <= dict_keys, str(sorted(phases - dict_keys)))

    # 5. the two dictionaries must carry the same keys
    check("zh/en dictionaries match", zh == en,
          "zh-en=%s en-zh=%s" % (sorted(zh - en), sorted(en - zh)))

    # 6. every id the script touches and every data-t key must exist in the markup
    ids_in_dom = set(re.findall(r'id="([^"]+)"', PAGE))
    ids_used = set(re.findall(r"el\('([^']+)'\)", PAGE)) | set(re.findall(r"text\('([^']+)'", PAGE))
    check("no el()/text() target missing from the DOM: %s" % sorted(ids_used),
          ids_used <= ids_in_dom, str(sorted(ids_used - ids_in_dom)))
    data_t = set(re.findall(r'data-t="([^"]+)"', PAGE))
    check("every data-t key is in the dictionaries", data_t <= dict_keys,
          str(sorted(data_t - dict_keys)))

    # 7. routes the page calls must be routes the server answers
    routes = set(re.findall(r"/api/[a-z_-]+", PAGE))
    for r in sorted(routes):
        check("server answers %s" % r,
              ('"%s"' % r) in SERVER or ('"%s/"' % r) in SERVER, "")

    # 8. the package must actually install everything zrec expects at runtime
    for path in ["/usr/sbin/zrec", "/usr/sbin/zrec-run", "/usr/libexec/zrec-ops",
                 "/usr/libexec/zrec-bringup", "/lib/preinit/85_zrec",
                 "/etc/rc.d/S21zrec", "/www/zrec/index.html"]:
        check("Makefile installs %s" % path, path.split("/")[-1] in MAKEFILE, "")
    for const in re.findall(r'#define\s+(PAGE|OPS|RUNNER)\s+"([^"]+)"', SERVER):
        check("server path %s exists in the install list" % const[1],
              const[1].split("/")[-1] in MAKEFILE, "")

    # The delivery gate in the build workflow must look for exactly what the package
    # installs; otherwise it passes on files nobody shipped, or fails on a rename.
    wf = (PKG.parents[3] / ".github/workflows/build-sk-d840n-73.yml").read_text(encoding="utf-8")
    m = re.search(r'want="([^"]*zrec[^"]*)"', wf)
    check("build workflow carries a zrec delivery gate", bool(m), "")
    if m:
        for f in m.group(1).split():
            check("gate wants %s and the package installs it" % f,
                  f.split("/")[-1] in MAKEFILE, "")

    # 9. busybox-isms that broke other tools on this image
    check("no iflag= in dd (busybox dd has no iflag)", "iflag=" not in OPS)
    check("no 'local' in zrec-ops (keeps it ash-safe under set -u)",
          not re.search(r"^\s*local ", OPS, re.M))
    check("mtd argument order matches the proven flasher (image then label)",
          'mtd write "$src" "$target"' in OPS and 'mtd erase "$target"' in OPS)

    # 10. check-zrec.yml path triggers and non-pipefail negative tests
    zrec_wf = (PKG.parents[3] / ".github/workflows/check-zrec.yml").read_text(encoding="utf-8")
    for req_path in (".github/workflows/check-zrec.yml",
                     "overlays/package/utils/zrec/**",
                     "tests/test_zrec_contract.py"):
        check("check-zrec.yml triggers on %s" % req_path, req_path in zrec_wf)
    check("check-zrec.yml does not grant permissions: write-all",
          "permissions: write-all" not in zrec_wf)

    print()
    if failures:
        print("%d FAILED: %s" % (len(failures), ", ".join(failures)))
        return 1
    print("all zrec contract checks passed")
    return 0


def test_zrec_contract():
    assert main() == 0


if __name__ == "__main__":
    sys.exit(main())
