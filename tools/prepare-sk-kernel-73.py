#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""Prepare the Linux 7.3 tree this board builds against.

The 6.18 line got its driver from cnjn's kernel fork, so the tree was a
submodule and the only thing to do was to move it forward with official
stable patches.  The 7.3 line is different: cnjn ships the ZX279133 NPU
driver as a patch series (target/linux/zte/patches-7.3) that is applied to a
VANILLA kernel, and OpenWrt's own zte target refuses to build it from an
external tree.  So this tool does the whole preparation itself:

  1. fetch linux-7.3.8.tar.xz and refuse it unless its sha256 matches the
     pinned value (the mirrors are interchangeable; the hash is not),
  2. apply the vendored patch series, one patch at a time, with
     `git apply --check` first and no fuzz, no rejects and no whole-file
     overlays, and with the checkout kept out of git's reach so that a
     patch cannot be dropped without a word,
  3. rewrite OpenWrt's kernel metadata so it names 7.3.8 and the tarball's
     hash, instead of the 7.3.1 its tree was pinned to.

The result is the tree the build hangs on: `CONFIG_EXTERNAL_KERNEL_TREE`
points at it, and OpenWrt symlinks it as its linux directory without
touching it.  Every step is recorded in the provenance file.
"""
import argparse
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import re
import shutil
import subprocess
import tarfile
import time
import urllib.request

ROOT = Path(__file__).resolve().parents[1]
LOCK = ROOT / "configs/sk-d840n-73.json"
MARKER_NAME = ".sk-series-applied.json"

# The driver's own files, with the hashes that go into the provenance
# file.  They are the files the gates read, so two runs' trees can be
# compared without shipping either tree.
FINGERPRINT_FILES = (
    "drivers/net/ethernet/zte/zx279133-idm.c",
    "drivers/net/ethernet/zte/zx279133-main.c",
    "drivers/net/ethernet/zte/zx279133-netdev.c",
    "drivers/net/ethernet/zte/zx279133-np.c",
    "drivers/net/ethernet/zte/zx279133.h",
)


def require(condition, message):
    if not condition:
        raise ValueError(message)


def load_lock(path=LOCK):
    lock = json.loads(path.read_text(encoding="utf-8"))
    require(re.fullmatch(r"\d+\.\d+\.\d+", lock["version"]), "invalid kernel version")
    require(re.fullmatch(r"[0-9a-f]{64}", lock["source_tar_sha256"]), "invalid tarball SHA256")
    require(lock["mirrors"], "no mirror configured")
    manifest_path = ROOT / lock["manifest"]
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    require(manifest["upstream_commit"] == lock["upstream"]["commit"],
            "manifest and lock disagree about the upstream commit")
    require(manifest["kernel_patchver"] == lock["line"],
            "manifest and lock disagree about the patch series")
    patches = []
    for item in manifest["patches"]:
        name = item["file"]
        require(name.endswith(".patch") and "/" not in name and ".." not in name,
                f"unsafe patch name: {name}")
        payload = (ROOT / lock["patches_dir"] / name).read_bytes()
        require(len(payload) == item["bytes"], f"patch size changed: {name}")
        require(hashlib.sha256(payload).hexdigest() == item["sha256"],
                f"patch SHA256 changed: {name}")
        patches.append((name, payload))
    require(patches, "empty patch series")
    lock["patches"] = patches
    lock["manifest_sha256"] = hashlib.sha256(manifest_path.read_bytes()).hexdigest()

    # Our own patches, applied after the vendored series.  They are optional:
    # a tree that only carries cnjn's series is still a tree this lock
    # describes, and the difference is recorded in the provenance file.
    local = []
    local_manifest_path = ROOT / lock["local_manifest"]
    if local_manifest_path.exists():
        local_manifest = json.loads(local_manifest_path.read_text(encoding="utf-8"))
        require(local_manifest["base"]["version"] == lock["version"],
                "the local series targets a different kernel version")
        require(local_manifest["base"]["source_tar_sha256"] == lock["source_tar_sha256"],
                "the local series targets a different base tarball")
        for item in local_manifest["patches"]:
            name = item["file"]
            require(name.endswith(".patch") and "/" not in name and ".." not in name,
                    f"unsafe patch name: {name}")
            payload = (ROOT / lock["local_patches_dir"] / name).read_bytes()
            require(len(payload) == item["bytes"], f"local patch size changed: {name}")
            require(hashlib.sha256(payload).hexdigest() == item["sha256"],
                    f"local patch SHA256 changed: {name}")
            local.append((name, payload))
        lock["local_manifest_sha256"] = hashlib.sha256(
            local_manifest_path.read_bytes()).hexdigest()
    lock["local_patches"] = local
    return lock


def kernel_version(tree):
    source = (tree / "Makefile").read_text(encoding="utf-8")
    values = []
    for key in ("VERSION", "PATCHLEVEL", "SUBLEVEL", "EXTRAVERSION"):
        hits = re.findall(r"^" + key + r"[ \t]*=[ \t]*([^\n]*)", source, re.M)
        require(len(hits) == 1, f"ambiguous kernel {key}")
        values.append(hits[0].strip())
    return ".".join(values[:3]) + values[3]


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


def fetch_tarball(lock, cache):
    """Download the pinned tarball, or return the verified cached copy."""
    cache.mkdir(parents=True, exist_ok=True)
    destination = cache / lock["source_tar"]
    if destination.exists() and destination.stat().st_size == lock["source_tar_bytes"]:
        digest = sha256_file(destination)
        require(digest == lock["source_tar_sha256"], "cached tarball SHA256 mismatch")
        print(f"Verified cached {lock['source_tar']}", flush=True)
        return destination
    last = None
    for base in lock["mirrors"]:
        url = base.rstrip("/") + "/" + lock["source_tar"]
        for attempt in range(3):
            try:
                print(f"Fetching {url}", flush=True)
                with urllib.request.urlopen(url, timeout=180) as response:
                    data = response.read()
                break
            except OSError as exc:
                last = exc
                data = None
                time.sleep(3)
        if data is None:
            continue
        require(len(data) == lock["source_tar_bytes"],
                f"downloaded size differs from the lock: {url}")
        require(hashlib.sha256(data).hexdigest() == lock["source_tar_sha256"],
                f"downloaded SHA256 differs from the lock: {url}")
        destination.write_bytes(data)
        print(f"Verified {lock['source_tar']}: {len(data)} bytes from {url}", flush=True)
        return destination
    raise ValueError(f"no mirror delivered the pinned tarball: {last}")


def extract(tarball, tree, version):
    """Extract the tarball so that <tree>/Makefile is the kernel's."""
    tree = tree.resolve()
    if (tree / "Makefile").exists():
        require(kernel_version(tree) == version, f"existing tree is not Linux {version}")
        print(f"Reusing existing tree {tree}", flush=True)
        return tree
    tree.parent.mkdir(parents=True, exist_ok=True)
    staging = tree.parent / (tree.name + ".unpack")
    if staging.exists():
        shutil.rmtree(staging)
    staging.mkdir(parents=True)
    print(f"Extracting {tarball.name}", flush=True)
    with tarfile.open(tarball, "r:xz") as archive:
        for member in archive.getmembers():
            name = PurePosixPath(member.name)
            require(not name.is_absolute() and ".." not in name.parts,
                    f"unsafe path in tarball: {member.name}")
        archive.extractall(staging)
    source = staging / ("linux-" + version)
    require(source.is_dir(), f"tarball did not contain linux-{version}/")
    shutil.move(str(source), str(tree))
    shutil.rmtree(staging, ignore_errors=True)
    require((tree / "Makefile").exists(), "extracted tree has no Makefile")
    return tree


def patch_sections(payload):
    """The files a unified diff writes to, with the lines it adds.

    `git apply` reports success when the hunks matched.  That is not the
    same promise as "the content is in the file the gates will read", so
    the additions are collected here and looked up in the tree afterwards.
    """
    sections = []
    current = None
    text = payload.decode("utf-8", errors="replace")
    for line in text.split("\n"):
        if line.startswith("+++ "):
            path = line[4:].strip()
            if path.startswith("b/"):
                path = path[2:]
            current = {"path": path, "added": []}
            sections.append(current)
        elif current is not None and line.startswith("+"):
            current["added"].append(line[1:])
    return sections


def patch_targets(payload):
    """The files a unified diff writes to."""
    targets = []
    for section in patch_sections(payload):
        rel = section["path"]
        if rel != "/dev/null" and rel not in targets:
            targets.append(rel)
    return targets


def verify_patch_content(tree, name, payload):
    """The lines a patch adds have to be in the file the patch names.

    A patch that reports success but leaves the tree without the change
    is the worst kind of half-applied patch: the tree still compiles,
    the build still runs, and the driver is quietly the older one.  So
    the check is against the tree, not against git's exit code.
    """
    problems = []
    for section in patch_sections(payload):
        rel = section["path"]
        if rel == "/dev/null":
            continue
        path = tree / rel
        if not path.is_file():
            problems.append(f"{name} writes {rel}, which is not in the tree")
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        missing = [line for line in section["added"]
                   if line and line not in text]
        if missing:
            problems.append(f"{name} adds to {rel} but the tree does not "
                            f"carry {missing[0][:70]!r}")
    return problems


def fingerprint(tree, rel):
    """What a driver file in the prepared tree amounts to."""
    path = tree / rel
    if not path.is_file():
        return {"present": False}
    data = path.read_bytes()
    return {
        "present": True,
        "sha256": hashlib.sha256(data).hexdigest(),
        "bytes": len(data),
        "lines": data.count(b"\n"),
    }


def file_digest(tree, rel):
    """The hash of a file in the tree, or None when it is not there."""
    path = tree / rel
    if not path.is_file():
        return None
    return hashlib.sha256(path.read_bytes()).hexdigest()


def find_line(tree, needle, limit=6):
    """Where a line turns up in the tree instead.

    A patch that applied without landing is a question with three
    possible answers: the file was never written, the file was written
    with something else in it, or the content turned up somewhere else
    altogether.  The first two are about hashes, the third is about
    where the text went.
    """
    found = []
    roots = (tree / "drivers" / "net" / "ethernet" / "zte",
             tree / ".sk-series")
    for root in roots:
        if not root.is_dir():
            continue
        for path in sorted(root.rglob("*")):
            if not path.is_file():
                continue
            try:
                text = path.read_text(encoding="utf-8", errors="replace")
            except OSError:
                continue
            if needle in text:
                found.append(path.relative_to(tree).as_posix())
                if len(found) >= limit:
                    return found
    return found


def diagnose_undelivered(tree, name, payload, before):
    """What happened to a patch that applied without landing."""
    lines = []
    for section in patch_sections(payload):
        rel = section["path"]
        if rel == "/dev/null":
            continue
        after = file_digest(tree, rel)
        was = before.get(rel)
        state = "was not in the tree" if was is None else (
            "did not change at all" if was == after else "changed")
        lines.append(f"  {rel}: {state}")
        if was is not None:
            lines.append(f"    before {was}")
            lines.append(f"    after  {after}")
    for section in patch_sections(payload):
        rel = section["path"]
        if rel == "/dev/null":
            continue
        path = tree / rel
        if not path.is_file():
            continue
        text = path.read_text(encoding="utf-8", errors="replace")
        missing = [line for line in section["added"]
                   if line and len(line.strip()) >= 8 and line not in text]
        if not missing:
            continue
        needle = missing[0]
        places = find_line(tree, needle)
        if places:
            lines.append(f"  the line {needle.strip()[:60]!r} is in "
                         + ", ".join(places))
        else:
            lines.append(f"  the line {needle.strip()[:60]!r} is nowhere "
                         "in the driver's own files")
    return lines


def apply_context(tree):
    """The environment an apply has to run in.

    `git apply` inside a repository resolves a patch that carries a
    `diff --git` header against the repository root.  The kernel tree is
    a directory inside the checkout, so such a patch falls outside the
    current subdirectory and git drops it without a word: exit code 0,
    nothing written.  A patch without that header is resolved against the
    current directory and lands.  That is how two patches of this series
    stayed out of the tree for three builds without anybody noticing, and
    the tree the build compiled was quietly the older driver.

    The ceiling keeps git from discovering the checkout at all, so the
    patch is resolved against the tree and lands whatever shape it has.
    """
    env = dict(os.environ)
    dirs = [str(tree.parent)]
    existing = os.environ.get("GIT_CEILING_DIRECTORIES")
    if existing:
        dirs.append(existing)
    env["GIT_CEILING_DIRECTORIES"] = os.pathsep.join(dirs)
    return env


def apply_one_patch(tree, origin, name, payload, env):
    """Apply one patch to the tree, or refuse to go on.

    The patch has to land.  git says it out loud when it drops a patch
    file, and the tree has to show the lines the patch adds.
    """
    path = tree / ".sk-series" / origin / name
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(payload)
    # The patch is named relative to the tree and the apply runs with the
    # tree as its working directory: the checkout must not be able to
    # decide where the patch lands.
    patch_rel = path.relative_to(tree).as_posix()
    # What the files look like before the patch goes in: an apply that
    # reports success and changes nothing is the failure this is here
    # to name.
    before = {rel: file_digest(tree, rel)
              for rel in patch_targets(payload)}
    check = subprocess.run(
        ["git", "-c", "core.autocrlf=false", "-C", str(tree), "apply",
         "--check", "--whitespace=nowarn", patch_rel],
        capture_output=True, text=True, encoding="utf-8", errors="replace",
        cwd=str(tree), env=env)
    if check.returncode != 0:
        raise ValueError(f"{origin}/{name} does not apply cleanly:\n{check.stderr.strip()}")
    run = subprocess.run(
        ["git", "-c", "core.autocrlf=false", "-C", str(tree), "apply",
         "--verbose", "--whitespace=nowarn", patch_rel],
        capture_output=True, text=True, encoding="utf-8", errors="replace",
        cwd=str(tree), env=env)
    if run.returncode != 0:
        raise ValueError(f"{origin}/{name} failed to apply:\n{run.stderr.strip()}")
    # git says it out loud when it drops a patch file.  It says nothing
    # when the patch carries no hunks, so the exit code alone is no
    # promise that the tree changed.
    skipped = [line.strip() for line in (run.stderr + run.stdout).splitlines()
               if "Skipped patch" in line]
    if skipped:
        raise ValueError(f"{origin}/{name} was dropped by git without "
                         "writing anything:\n" + "\n".join(skipped)
                         + "\nthe checkout around the tree must not be able "
                           "to decide where a patch lands")
    # git said the hunks matched.  The tree has to show it: this is
    # where a series that applied without landing is caught, before
    # the build spends an hour compiling the older driver.
    problems = verify_patch_content(tree, name, payload)
    if problems:
        after = {rel: file_digest(tree, rel)
                 for rel in patch_targets(payload)}
        detail = diagnose_undelivered(tree, name, payload, before)
        raise ValueError(f"{origin}/{name} applied but the tree does not "
                         f"carry it:\n" + "\n".join(problems)
                         + "\nwhat the files looked like:\n"
                         + "\n".join(detail)
                         + "\nafter the patch:\n"
                         + "\n".join(f"  {rel}: {digest}"
                                    for rel, digest in after.items()))


def apply_series(tree, series, marker_payload):
    """Apply the series, one patch at a time, refusing anything that does not
    apply cleanly.  A partially applied driver is worse than no driver: the
    tree would still compile and the board would still boot.

    Idempotency is decided by a marker file written after a complete run, not
    by asking git whether each patch reverses: two patches in this series
    touch the same file (450 and 460 both edit nf_flow_table_offload.c), so
    the later one stops the earlier one from reversing cleanly and the tree
    would look half-applied when it is complete."""
    marker = tree / MARKER_NAME
    if marker.exists():
        try:
            state = json.loads(marker.read_text(encoding="utf-8"))
        except ValueError:
            state = {}
        require(state.get("manifest_sha256") == marker_payload["manifest_sha256"],
                "the tree carries a series marker from a different manifest")
        require(state.get("local_manifest_sha256") == marker_payload["local_manifest_sha256"],
                "the tree carries a series marker from a different local manifest")
        require(state.get("version") == marker_payload["version"],
                "the tree carries a series marker for a different kernel version")
        print(f"Series already applied in {tree} (marker {MARKER_NAME})", flush=True)
        return [], [name for _, name, _ in series]

    # A tree that already carries the driver but no marker was prepared by
    # something else.  Applying the series on top of it would half-work, so
    # refuse instead.
    driver = tree / "drivers/net/ethernet/zte/zx279133.h"
    if driver.exists():
        raise ValueError(
            f"{tree} already carries the ZX279133 driver but no {MARKER_NAME}; "
            "it was prepared by another tool - refusing to apply the series twice")

    applied = []
    env = apply_context(tree)
    for origin, name, payload in series:
        apply_one_patch(tree, origin, name, payload, env)
        applied.append(f"{origin}/{name}")
        print(f"Applied {origin}/{name}", flush=True)

    # A positive check, not just "git said OK": the series is supposed to
    # leave a driver, a board tree and the DSA tagger behind, and a tree
    # without them is not the tree this lock describes.
    for required in ("drivers/net/ethernet/zte/zx279133.h",
                     "drivers/net/ethernet/zte/zx279133-host.c",
                     "drivers/net/ethernet/zte/zx279133-native.c",
                     "drivers/net/ethernet/zte/zx279133-offload.c",
                     "arch/arm64/boot/dts/zte/zx279133.dtsi",
                     "net/dsa/tag_zx279133_rtl8372n.c"):
        require((tree / required).exists(), f"the applied series did not produce {required}")
    marker.write_text(json.dumps(marker_payload, indent=2) + "\n", encoding="utf-8")
    return applied, []


def update_openwrt_version(openwrt, lock):
    """Point OpenWrt's metadata at the version this tree actually is."""
    spec = lock["openwrt"]
    path = openwrt / spec["version_file"]
    require(path.exists(), f"OpenWrt tree has no {spec['version_file']}")
    source = path.read_text(encoding="utf-8")
    series, sublevel = lock["version"].rsplit(".", 1)
    pattern = r"^" + re.escape(spec["version_line"]) + r"[ \t]*=.*$"
    require(len(re.findall(pattern, source, re.M)) == 1,
            "missing/ambiguous OpenWrt kernel version line")
    source = re.sub(pattern, f"{spec['version_line']} = .{sublevel}", source, flags=re.M)
    source = re.sub(r"^" + re.escape(spec["hash_line"]) + r"[ \t]*=.*\n?", "", source, flags=re.M)
    source = source.rstrip() + f"\n{spec['hash_line']} = {lock['source_tar_sha256']}\n"
    path.write_text(source, encoding="utf-8", newline="\n")
    print(f"Pinned OpenWrt metadata to Linux {lock['version']}", flush=True)


def check_built(tree, version, rootfs=None):
    require(kernel_version(tree) == version, "built Makefile has a different version")
    release = (tree / "include/config/kernel.release").read_text(encoding="utf-8").strip()
    require(re.fullmatch(re.escape(version) + r"(?:[+-].*)?", release), "built kernel release differs")
    image = (tree / "arch/arm64/boot/Image").read_bytes()
    require(re.search(rb"Linux version " + re.escape(release.encode()) + rb"[ \x00]", image),
            "raw Image banner does not match kernel.release")
    if rootfs is not None:
        modules = rootfs / "lib/modules"
        require(modules.is_dir(), "rootfs has no module directory")
        require({p.name for p in modules.iterdir() if p.is_dir()} == {release},
                "rootfs module directory does not match the built kernel")
    print(f"Verified actual Image and module release: {release}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--tree", type=Path,
                        help="directory that will hold the prepared kernel tree")
    parser.add_argument("--cache", type=Path, default=ROOT / "work/linux-7.3")
    parser.add_argument("--version", help="workflow KVER; must agree with the lock")
    parser.add_argument("--report", type=Path, default=Path("kernel-provenance-73.json"))
    parser.add_argument("--download-only", action="store_true")
    parser.add_argument("--check-built", type=Path)
    parser.add_argument("--rootfs", type=Path)
    parser.add_argument("--openwrt", type=Path)
    args = parser.parse_args()

    lock = load_lock()
    require(not args.version or args.version == lock["version"],
            "workflow KVER differs from the 7.3 lock")

    if args.check_built:
        check_built(args.check_built, lock["version"], args.rootfs)
        return

    tarball = fetch_tarball(lock, args.cache)
    if args.download_only:
        print(f"Verified tarball and {len(lock['patches'])} patches; no tree touched")
        return

    require(args.tree is not None, "--tree is required")
    tree = extract(tarball, args.tree, lock["version"])
    require(kernel_version(tree) == lock["version"],
            f"tree is Linux {kernel_version(tree)}, expected {lock['version']}")
    series = ([("vendored", name, payload) for name, payload in lock["patches"]] +
              [("local", name, payload) for name, payload in lock["local_patches"]])
    marker_payload = {
        "version": lock["version"],
        "manifest_sha256": lock["manifest_sha256"],
        "local_manifest_sha256": lock.get("local_manifest_sha256"),
        "patches": ["%s/%s" % (origin, name) for origin, name, _ in series],
    }
    applied, skipped = apply_series(tree, series, marker_payload)
    if args.openwrt:
        update_openwrt_version(args.openwrt, lock)

    report = {
        "line": lock["line"],
        "version": lock["version"],
        "source_tar": lock["source_tar"],
        "source_tar_sha256": lock["source_tar_sha256"],
        "source_tar_bytes": lock["source_tar_bytes"],
        "upstream": lock["upstream"],
        "manifest": lock["manifest"],
        "manifest_sha256": lock["manifest_sha256"],
        "local_manifest": lock["local_manifest"],
        "local_manifest_sha256": lock.get("local_manifest_sha256"),
        "patches_applied": applied,
        "patches_already_present": skipped,
        "source_directory": tree.as_posix(),
        # What the driver files in this tree amount to.  A run that says
        # it applied a patch and a tree that does not carry it are two
        # different stories, and these hashes say which one this was.
        "tree_files": {rel: fingerprint(tree, rel)
                       for rel in FINGERPRINT_FILES},
    }
    args.report.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print(f"Prepared Linux {lock['version']} with {len(applied)} patches"
          + (f" ({len(skipped)} already present)" if skipped else ""))


if __name__ == "__main__":
    main()
