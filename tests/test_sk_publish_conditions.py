#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-only
"""The 7.3 line's publish conditions, and the retired line's silence.

The 7.3 line publishes the release, and the conditions under which it does
so are read out of its own workflow file and evaluated here.  A condition
the gate does not model is a condition the gate cannot judge, so every
input a condition names has to be named here as well - the publish
condition of the 7.3 line grew an input (ipsec_kat), this gate kept
evaluating the old expression, and it died with a NameError instead of
saying which input it had never heard of.  It stayed that way until an
unrelated push started this line's build.

This file used to be part of tests/test_sk_tcp_optimization.py, which also
carried the 6.18 generation's driver contracts.  Those read the 6.18
driver tree, which went with the retired line; what describes the release
line does not depend on it, so it lives here.
"""
from pathlib import Path
import re
import unittest

import yaml

ROOT = Path(__file__).resolve().parents[1]


class PublishConditionTests(unittest.TestCase):
    def test_publish_switch_leaves_artifacts_available(self):
        doc = yaml.load((ROOT / ".github/workflows/build-sk-d840n-73.yml").read_text(encoding="utf-8"), Loader=yaml.BaseLoader)
        switch = doc["on"]["workflow_dispatch"]["inputs"]["publish_release"]
        self.assertEqual(switch["type"], "boolean")
        self.assertEqual(switch["default"], "true")
        published = 0
        for job in doc["jobs"].values():
            for step in job.get("steps", []):
                if "action-gh-release" in step.get("uses", ""):
                    published += 1
                    self.assertIn("inputs.publish_release != false", step["if"])
                if "upload-artifact" in step.get("uses", ""):
                    self.assertNotIn("inputs.publish_release", step.get("if", ""))
        self.assertEqual(published, 2)
        # The 6.18 line publishes nothing, so it has no switch either.
        legacy = yaml.load((ROOT / ".github/workflows/build-sk-d840n.yml").read_text(encoding="utf-8"), Loader=yaml.BaseLoader)
        dispatch = (legacy.get("on") or {}).get("workflow_dispatch") or {}
        self.assertNotIn("publish_release", dispatch.get("inputs") or {})
        self.assertEqual([s for job in legacy["jobs"].values()
                          for s in job.get("steps", [])
                          if "action-gh-release" in s.get("uses", "")], [])

    def test_disabled_publication_keeps_validated_firmware_downloadable(self):
        doc = yaml.load((ROOT / ".github/workflows/build-sk-d840n-73.yml").read_text(encoding="utf-8"), Loader=yaml.BaseLoader)
        steps = doc["jobs"]["build"]["steps"]
        for event in ("push", "workflow_dispatch"):
            for publish in (False, True):
                for ipsec_kat in (False, True):
                    for mode in ("flash", "initramfs"):
                        for step in steps:
                            name = step.get("name")
                            if name not in ("Publish the flash release", "Publish the initramfs release"):
                                continue
                            expr = step["if"].replace("success()", "True")
                            substitutions = {"github.event_name": event, "github.ref": "refs/heads/main",
                                             "inputs.publish_release": publish,
                                             "inputs.ipsec_kat": ipsec_kat,
                                             "matrix.mode": mode}
                            # An input the gate does not model is a condition the
                            # gate cannot judge, so it has to be named here.  The
                            # publish condition of the 7.3 line grew an input
                            # (ipsec_kat) and this gate kept evaluating the old
                            # expression, so it died with a NameError instead of
                            # saying which input it had never heard of - and it
                            # stayed that way until an unrelated push started
                            # this line's build.
                            modelled = {key.split(".")[-1] for key in substitutions}
                            unknown = sorted(set(re.findall(r"inputs\.(\w+)", expr)) - modelled)
                            self.assertEqual(unknown, [], (name, unknown))
                            for key, value in substitutions.items():
                                expr = expr.replace(key, repr(value))
                            expr = expr.replace("&&", " and ").replace("||", " or ")
                            expr = expr.replace("!= false", "!= False").replace("!= true", "!= True")
                            expr = expr.replace("!startsWith(", "not startsWith(")
                            try:
                                actual = eval(expr, {"__builtins__": {}, "startsWith": str.startswith})
                            except NameError as exc:
                                self.fail(f"the publish condition names something the gate does not model: {exc} ({name})")
                            wanted = "flash" if name.endswith("flash release") else "initramfs"
                            # The KAT variant is a diagnostic build: it publishes
                            # nothing, and it flashes nothing.
                            expected = mode == wanted and not ipsec_kat and (event == "push" or publish)
                            self.assertEqual(actual, expected, (event, publish, ipsec_kat, mode, name))

if __name__ == "__main__":
    unittest.main(verbosity=2)
