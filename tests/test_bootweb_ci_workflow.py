"""The bootweb job must stay independent and fail closed at publication.

The job lives in the 7.3 line's workflow: the 6.18 line is retired and its
workflow carries no bootweb job any more, so every assertion below reads the
7.3 line - and the one that reads the retired line says what it expects to
find there.
"""
import ast
import json
from pathlib import Path
import re
from types import SimpleNamespace
import unittest

import yaml

ROOT = Path(__file__).resolve().parents[1]

# The line that owns the bootweb job.
WORKFLOW = ".github/workflows/build-sk-d840n-73.yml"
# The retired line.  It must not carry the job any more.
ARCHIVED_WORKFLOW = ".github/workflows/build-sk-d840n.yml"

# The nodes a workflow expression may use.  Anything else is a mistake in
# this file, not a workflow condition.
ALLOWED = (ast.Expression, ast.BoolOp, ast.Or, ast.And, ast.Compare, ast.Eq,
           ast.NotEq, ast.Attribute, ast.Name, ast.Load, ast.Constant)


def parse(expression):
    """Parse a workflow expression and refuse the nodes it may not use."""
    tree = ast.parse(expression.replace("||", "or").replace("&&", "and"), mode="eval")
    if any(not isinstance(node, ALLOWED) for node in ast.walk(tree)):
        raise ValueError("unexpected workflow expression: " + expression)
    return tree


def evaluate(expression, scope):
    """Evaluate a workflow expression against one scope."""
    return eval(compile(parse(expression), "<workflow-expression>", "eval"),
                {"__builtins__": {}}, scope)


def condition(expression, event, bootweb):
    """Evaluate a job's `if:` for one event and one value of the bootweb input."""
    scope = {"github": SimpleNamespace(event_name=event),
             "inputs": SimpleNamespace(bootweb=bootweb),
             "true": True, "false": False}
    return evaluate(expression, scope)


class UnwrapFromJSON(ast.NodeTransformer):
    """Replace fromJSON(x) with x, so that the selector can be evaluated."""

    def visit_Call(self, node):
        if isinstance(node.func, ast.Name) and node.func.id == "fromJSON":
            return node.args[0]
        return node


def matrix_modes(expression, ipsec_kat, mode=""):
    """Resolve the build matrix's mode list for one ipsec_kat + mode setting."""
    inner = expression.strip()
    if not (inner.startswith("${{") and inner.endswith("}}")):
        raise ValueError("the build matrix is not an expression")
    tree = ast.parse(inner[3:-2].strip().replace("||", "or").replace("&&", "and"),
                     mode="eval")
    tree = UnwrapFromJSON().visit(tree)
    ast.fix_missing_locations(tree)
    if any(not isinstance(node, ALLOWED) for node in ast.walk(tree)):
        raise ValueError("unexpected build matrix expression: " + expression)
    scope = {"inputs": SimpleNamespace(ipsec_kat=ipsec_kat, mode=mode),
             "true": True, "false": False}
    return json.loads(eval(compile(tree, "<build-matrix>", "eval"),
                           {"__builtins__": {}}, scope))


class BootwebWorkflowTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.text = (ROOT / WORKFLOW).read_text(encoding="utf-8")
        # BaseLoader deliberately keeps YAML 1.1's `on` and `true` as strings.
        cls.doc = yaml.load(cls.text, Loader=yaml.BaseLoader)
        cls.jobs = cls.doc["jobs"]
        cls.job = cls.jobs["bootweb"]

    def test_the_bootweb_job_runs_on_a_push_and_only_by_hand_when_it_is_asked_for(self):
        inputs = self.doc["on"]["workflow_dispatch"]["inputs"]
        # The 7.3 line builds both firmware modes by default (push or 'both')
        # and honours single-mode workflow_dispatch choices ('initramfs'/'flash').
        self.assertEqual(inputs["mode"]["default"], "both")
        self.assertEqual(set(inputs["mode"]["options"]), {"both", "initramfs", "flash"})
        self.assertEqual(inputs["bootweb"]["default"], "false")
        self.assertEqual(inputs["bootweb"]["type"], "boolean")
        for event, bootweb, runs in (("push", False, True),
                                     ("workflow_dispatch", True, True),
                                     ("workflow_dispatch", False, False)):
            with self.subTest(event=event, bootweb=bootweb):
                self.assertEqual(condition(self.job["if"], event, bootweb), runs)
        # The job is independent of the firmware job: a failure in the
        # firmware build does not take the candidate with it, and the
        # candidate does not hold the firmware build up.
        self.assertNotIn("needs", self.job)
        self.assertEqual(self.jobs["build"]["needs"], "check-gates")
        # The gate the build waits for has no condition of its own: it runs
        # on every push, so a candidate push is gated the same way.
        self.assertNotIn("if", self.jobs["check-gates"])

    def test_the_firmware_steps_remain_in_the_firmware_job(self):
        steps = self.jobs["build"]["steps"]
        self.assertGreater(len(steps), 30)
        names = {s.get("name") for s in steps}
        self.assertTrue({"Compile", "Publish the flash release",
                         "Publish the initramfs release"} <= names)
        # The 7.3 line is the release line, so both of its modes publish.
        self.assertNotEqual([s for s in steps if "action-gh-release" in s.get("uses", "")], [])
        # The matrix says which modes the build runs.  The IPsec KAT run
        # takes the flash mode out of it, and workflow_dispatch mode choices
        # narrow the matrix when initramfs or flash is explicitly selected.
        matrix = self.jobs["build"]["strategy"]["matrix"]["mode"]
        self.assertEqual(matrix_modes(matrix, False), ["initramfs", "flash"])
        self.assertEqual(matrix_modes(matrix, False, "both"), ["initramfs", "flash"])
        self.assertEqual(matrix_modes(matrix, False, "initramfs"), ["initramfs"])
        self.assertEqual(matrix_modes(matrix, False, "flash"), ["flash"])
        self.assertEqual(matrix_modes(matrix, True), ["initramfs"])
        self.assertEqual(matrix_modes(matrix, True, "both"), ["initramfs"])

    def test_the_retired_line_is_removed_and_only_73_carries_bootweb(self):
        # The retired 6.18 workflow is deleted; only the 7.3 line carries bootweb.
        self.assertFalse((ROOT / ARCHIVED_WORKFLOW).exists())
        for wf in sorted((ROOT / ".github/workflows").glob("*.yml")):
            if wf.name == Path(WORKFLOW).name:
                continue
            other = yaml.load(wf.read_text(encoding="utf-8"), Loader=yaml.BaseLoader)
            self.assertNotIn("bootweb", other.get("jobs") or {}, wf.name)

    def test_the_bootweb_tree_and_this_test_trigger_a_push(self):
        paths = self.doc["on"]["push"]["paths"]
        self.assertIn("bootweb/**", paths)
        self.assertIn("tests/test_bootweb_ci_workflow.py", paths)

    def test_the_runner_versions_and_the_dependency_cache_are_explicit(self):
        self.assertEqual(self.job["runs-on"], "windows-2022")
        self.assertEqual(self.job["defaults"]["run"]["shell"], "pwsh")
        steps = self.job["steps"]
        self.assertEqual(next(s for s in steps if s.get("uses", "").startswith("actions/setup-python@"))["with"]["python-version"], "3.13")
        self.assertEqual(next(s for s in steps if s.get("uses", "").startswith("actions/setup-node@"))["with"]["node-version"], "22")
        commands = "\n".join(s.get("run", "") for s in steps)
        self.assertIn("capstone==5.0.7", commands)
        self.assertIn("PyYAML==6.0.2", commands)
        cache = next(s for s in steps if s.get("uses", "").startswith("actions/cache@"))["with"]
        self.assertIn("dependencies.lock.json", cache["key"])
        self.assertNotIn("ci-native241", cache["path"])

    def test_the_candidate_is_uploaded_after_the_gate_and_not_published(self):
        steps = self.job["steps"]
        gate_index = next(i for i, s in enumerate(steps) if s.get("id") == "package_bootweb")
        gate = steps[gate_index]["run"]
        self.assertLess(gate.index("ci.py build"), gate.index("ci.py validate-dist"))
        self.assertLess(gate.index("ci.py validate-dist"), gate.index("validated=true"))
        self.assertEqual(gate.count("if ($LASTEXITCODE -ne 0)"), 2)
        # Every command of the gate is guarded, not only the first one: a
        # command whose failure was not checked would let the gate pass on a
        # failed build.
        gate_lines = [line.strip() for line in gate.splitlines() if line.strip()]
        for index, line in enumerate(gate_lines):
            if "ci.py" in line:
                with self.subTest(command=line):
                    self.assertIn("if ($LASTEXITCODE -ne 0)", gate_lines[index + 1])
        upload = next(s for s in steps if s.get("name") == "Upload validated bootweb outputs")
        self.assertGreater(steps.index(upload), gate_index)
        self.assertEqual(upload["if"],
                         "success() && steps.package_bootweb.outputs.validated == 'true'")
        for artifact in ("sk-d840n-bootweb-native241-candidate.tar",
                         "sk-d840n-bootweb-native241-tools.tgz",
                         "sha256sums-bootweb"):
            with self.subTest(artifact=artifact):
                self.assertIn(artifact, upload["with"]["path"])
        # The candidate is an artifact, not a release: the release line
        # publishes the firmware, and the candidate is tried out from the
        # artifact by whoever wants to.
        self.assertEqual([s for s in steps if "action-gh-release" in s.get("uses", "")], [])
        names = {s.get("name") for s in steps}
        self.assertNotIn("Publish bootweb candidate release", names)
        self.assertNotIn("Bootweb download summary", names)

    def test_the_failure_upload_is_reports_only_and_no_device_operation_runs(self):
        diagnostic = next(s for s in self.job["steps"] if s.get("name") == "Upload bootweb failure diagnostics")
        self.assertEqual(diagnostic["if"], "failure()")
        self.assertEqual(diagnostic["with"]["path"], "bootweb/.build/ci-native241/reports/")
        commands = "\n".join(s.get("run", "") for s in self.job["steps"])
        self.assertIsNone(re.search(r"installer_trial|ram_web|resident_live|--current-backup|--probe-report|--user-directed", commands))

    def test_the_job_is_gated_by_the_push_or_by_the_asked_for_input(self):
        # The rule the job's condition has to say out loud: a push builds the
        # candidate as usual, and a manual run builds it only when the input
        # asks for it.  Both halves have to be in the condition itself - a
        # condition that lost one of them would either never run the job or
        # always run it.
        expression = self.job["if"]
        self.assertIn("github.event_name != 'workflow_dispatch'", expression)
        self.assertIn("inputs.bootweb == true", expression)


if __name__ == "__main__":
    unittest.main()
