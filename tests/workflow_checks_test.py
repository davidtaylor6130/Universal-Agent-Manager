"""The committed workflows pass the local check that docs/building.md describes, and the check finds what it should (needs PyYAML)."""
from pathlib import Path
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'scripts'))
import check_workflows  # noqa: E402

JOB = 'jobs:\n  one:\n    runs-on: ubuntu-latest\n    steps:\n      - run: echo\n'


class WorkflowChecksTests(unittest.TestCase):
    def release_branch_problems(self, trigger):
        with tempfile.TemporaryDirectory() as folder:
            (Path(folder) / 'example.yml').write_text(trigger + JOB)
            return check_workflows.problems(Path(folder))

    def test_release_branch_pushes_must_start_the_workflow(self):
        for branches in ('[main]', '[main, uam/v5-improvements, uam/v5.1-improvements]', '[uam/v5.3.0]', '[]', "['*']", "['uam/v*', '!uam/v*']"):
            with self.subTest(branches=branches):
                found = self.release_branch_problems(f'on:\n  push:\n    branches: {branches}\n')
                self.assertEqual(len(found), 1)
                self.assertIn('pushes to release branches (uam/v*) do not start it', found[0])

    def test_other_triggers_are_left_alone(self):
        for trigger in ("on:\n  push:\n    branches: [main, 'uam/v*']\n", "on:\n  push:\n    branches: ['**']\n", "on:\n  push:\n    tags: ['v*']\n", 'on: push\n',
                        'on:\n  push:\n', 'on: [push, pull_request]\n', 'on:\n  pull_request:\n'):
            with self.subTest(trigger=trigger):
                self.assertEqual(self.release_branch_problems(trigger), [])

    def test_configuring_needs_the_fetched_sources_restored_first(self):
        configure = '      - run: cmake -S . -B Builds/one -DX=ON\n'
        restore = '      - uses: actions/cache/restore@v4\n        with:\n          path: Builds/one/_deps\n'
        save = restore.replace('/restore@', '/save@')
        for steps, restored in ((restore + configure, True), (restore + configure + save, True), (configure, False), (configure + restore, False), (save + configure, False)):
            with self.subTest(steps=steps), tempfile.TemporaryDirectory() as folder:
                (Path(folder) / 'example.yml').write_text('on: push\njobs:\n  one:\n    runs-on: ubuntu-latest\n    steps:\n' + steps)
                found = check_workflows.problems(Path(folder))
                self.assertEqual(['before restoring Builds/one/_deps' in line for line in found], [] if restored else [True])

    def test_the_repositorys_own_workflows_pass(self):
        self.assertEqual(check_workflows.problems(ROOT / '.github/workflows'), [])

    def test_platform_check_workflows_cover_release_branches(self):
        workflows = ROOT / '.github/workflows'
        for name in ('ci.yml', 'build-flag-leaks.yml', 'computer-use-companion.yml'):
            with self.subTest(workflow=name):
                workflow = check_workflows.yaml.safe_load((workflows / name).read_text(encoding='utf-8'))
                self.assertIn('uam/v*', workflow[True]['push']['branches'])


if __name__ == '__main__':
    unittest.main()
