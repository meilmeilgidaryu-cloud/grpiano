"""Enforce repository-specific AI and CI runner constraints."""

from pathlib import Path
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
WORKFLOW_DIR = ROOT / ".github" / "workflows"


class RepositoryAgentPolicyTests(unittest.TestCase):
    def test_workflows_never_select_self_hosted_or_g1_runners(self):
        workflow_files = sorted(WORKFLOW_DIR.glob("*.yml"))
        workflow_files += sorted(WORKFLOW_DIR.glob("*.yaml"))
        self.assertTrue(workflow_files, "No GitHub Actions workflow files were found.")

        runner_specs = []
        for workflow in workflow_files:
            lines = workflow.read_text(encoding="utf-8").splitlines()
            for index, line in enumerate(lines):
                match = re.match(r"^\s*runs-on\s*:\s*(.*)$", line, flags=re.IGNORECASE)
                if not match:
                    continue

                spec = match.group(1).strip()
                # Support both scalar and YAML block/list runner declarations.
                if not spec:
                    continuation = []
                    for following in lines[index + 1 :]:
                        if following.strip() and not following[:1].isspace():
                            break
                        if following.strip():
                            continuation.append(following.strip())
                    spec = " ".join(continuation)

                normalized = spec.lower()
                with self.subTest(workflow=workflow.name, runner=spec):
                    self.assertNotIn("self-hosted", normalized)
                    self.assertNotRegex(normalized, r"(?<![a-z0-9_-])g1(?![a-z0-9_-])")
                runner_specs.append(normalized)

        self.assertTrue(runner_specs, "No runs-on declarations were found.")
        self.assertTrue(
            any("windows-2022" in runner for runner in runner_specs),
            "Windows x64 CI must retain a GitHub-hosted windows-2022 runner.",
        )


if __name__ == "__main__":
    unittest.main()
