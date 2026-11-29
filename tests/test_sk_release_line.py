#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The control on the gate that says which line publishes.

A gate that says nothing is a gate that cannot fail, and a gate that
cannot fail is worse than no gate at all: it is a green light that means
nothing.

So every check in tools/check-sk-release-line.py is broken here, one at a
time, and the gate has to notice each of them.  The breakings are made on
the workflow text and the tree is parsed again afterwards, the same way the
gate parses it: a control that handed the gate a tree it had built itself
would only prove that the control and the gate agree about a tree the
control made up.
"""
import argparse
import contextlib
import importlib.util
import io
import sys
import unittest
from pathlib import Path

DEFAULT_ROOT = Path(__file__).resolve().parents[1]


def tree_and_args(argv):
    """The tree the control works on, and the arguments left for unittest.

    The gate takes --tree, and the control that watches the gate takes it
    too: a control that could only ever look at its own tree could not
    watch a gate that was pointed at another one.  This control was
    called with --tree by the workflow and did not take it, so the build
    died on the option instead of on the tree.
    """
    parser = argparse.ArgumentParser(description="the control on the release line gate")
    parser.add_argument("--tree", type=Path, default=None,
                        help="the repository the gate is checked against")
    args, rest = parser.parse_known_args(argv)
    root = args.tree.resolve() if args.tree else DEFAULT_ROOT
    return root, rest

LEGACY = "build-sk-d840n.yml"
PUBLISH = "build-sk-d840n-73.yml"

DOLLAR = "$"
MODE = DOLLAR + "{{ matrix.mode }}"

# The publish switch of the 7.3 line, as it is written in the workflow.
PUBLISH_INPUT = (
    "      publish_release:\n"
    "        description: '发布 Release（RAM 对照测试请关闭）'\n"
    "        required: false\n"
    "        default: true\n"
    "        type: boolean\n"
)

# A publish step of the 6.18 kind, put back into the 6.18 line.
PUBLISH_STEP = (
    "      - name: Publish release\n"
    "        uses: softprops/action-gh-release@v2\n"
)


def load_gate(tool):
    spec = importlib.util.spec_from_file_location("check_sk_release_line", tool)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


class ReleaseLineControl(unittest.TestCase):
    root = DEFAULT_ROOT

    @classmethod
    def setUpClass(cls):
        cls.gate = load_gate(cls.root / "tools/check-sk-release-line.py")
        cls.fixture = (cls.root / "tests/fixtures/sk-73-artifact-files.txt"
                       ).read_text(encoding="utf-8")
        base = cls.root / ".github" / "workflows"
        cls.texts = {path.name: path.read_text(encoding="utf-8")
                     for path in sorted(base.glob("*.yml"))}

    def run_gate(self, texts):
        with contextlib.redirect_stdout(io.StringIO()):
            report = self.gate.analyse(texts, self.fixture, self.root)
        return report.failures

    def mutate(self, name, old, new):
        texts = dict(self.texts)
        self.assertIn(old, texts[name], f"the text to break is not in {name}")
        texts[name] = texts[name].replace(old, new, 1)
        self.assertNotEqual(texts[name], self.texts[name], "the breaking did not happen")
        return texts

    def test_the_repository_passes_its_own_gate(self):
        self.assertEqual(self.run_gate(self.texts), [])

    def test_a_publish_step_in_the_6_18_line_is_noticed(self):
        texts = dict(self.texts)
        self.assertIn("\n      - uses: actions/checkout@v4\n", texts[LEGACY])
        texts[LEGACY] = texts[LEGACY].replace(
            "\n      - uses: actions/checkout@v4\n",
            "\n" + PUBLISH_STEP + "      - uses: actions/checkout@v4\n", 1)
        failures = self.run_gate(texts)
        self.assertIn("the 6.18 line publishes nothing", failures)
        self.assertIn("the 7.3 line is the only line that publishes", failures)

    def test_the_7_3_tag_without_the_line_in_it_is_noticed(self):
        texts = self.mutate(PUBLISH, "tag_name: skd840n_73_", "tag_name: skd840n_")
        self.assertIn("the 7.3 release tag says which line built it",
                      self.run_gate(texts))

    def test_a_6_18_only_file_in_the_7_3_release_is_noticed(self):
        texts = self.mutate(PUBLISH,
                            "            images/sysupgrade-report.json\n",
                            "            images/sysupgrade-report.json\n"
                            "            images/kernel-provenance.json\n")
        failures = self.run_gate(texts)
        self.assertIn("the 7.3 release does not ship a file only the 6.18 line builds",
                      failures)
        self.assertIn("the 7.3 release ships only files the 7.3 build produced",
                      failures)

    def test_the_7_3_line_without_the_publish_switch_is_noticed(self):
        texts = self.mutate(PUBLISH, PUBLISH_INPUT, "")
        self.assertIn("the 7.3 line offers the publish switch",
                      self.run_gate(texts))

    def test_the_7_3_body_naming_the_other_kernel_is_noticed(self):
        # Every mention of the kernel version goes, not only the one in the
        # title: the body names the kernel twice, and a breaking that leaves
        # the second mention standing would not break what the gate reads.
        texts = dict(self.texts)
        self.assertIn("7.3.6", texts[PUBLISH])
        texts[PUBLISH] = texts[PUBLISH].replace("7.3.6", "6.18.60")
        self.assertNotEqual(texts[PUBLISH], self.texts[PUBLISH], "the breaking did not happen")
        failures = self.run_gate(texts)
        self.assertIn("the 7.3 release body names the kernel it ships", failures)
        self.assertIn("the 7.3 release body does not name the other line's kernel",
                      failures)

    def test_a_publish_switch_in_the_6_18_line_is_noticed(self):
        # The retired line publishes nothing, so a switch on it would be a
        # lie - and a lie that looks like the release line's own switch.
        texts = dict(self.texts)
        self.assertIn("\n  workflow_dispatch:\n", texts[LEGACY])
        texts[LEGACY] = texts[LEGACY].replace(
            "\n  workflow_dispatch:\n",
            "\n  workflow_dispatch:\n    inputs:\n" + PUBLISH_INPUT, 1)
        self.assertIn("the 6.18 line has no publish switch",
                      self.run_gate(texts))

    def test_a_gate_called_with_an_option_it_does_not_take_is_noticed(self):
        # The run that found this: the workflow called this control with
        # --tree and the control did not take it, so the build died on the
        # option and never looked at the tree.  A gate that is called
        # wrong has to be noticed, not run.
        texts = self.mutate(PUBLISH,
                            "python3 tests/test_sk_release_line.py",
                            "python3 tests/test_sk_release_line.py --no-such-option")
        self.assertIn("the gates take the options they are given",
                      self.run_gate(texts))

    def test_a_gate_that_is_not_in_the_tree_is_noticed(self):
        texts = self.mutate(PUBLISH,
                            "python3 tests/test_sk_release_line.py",
                            "python3 tests/test_sk_release_line_absent.py")
        self.assertIn("the gates the workflows call are in the tree",
                      self.run_gate(texts))


def main(argv=None):
    argv = list(sys.argv[1:] if argv is None else argv)
    root, rest = tree_and_args(argv)
    ReleaseLineControl.root = root
    unittest.main(argv=[sys.argv[0]] + rest)


if __name__ == "__main__":
    main()
