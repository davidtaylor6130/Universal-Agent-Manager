import contextlib
import importlib.util
import io
import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import threading
import time
import unittest
from unittest.mock import patch

spec = importlib.util.spec_from_file_location('native_runner', Path(__file__).resolve().parents[1] / 'scripts/run_native_tests.py')
runner = importlib.util.module_from_spec(spec)
spec.loader.exec_module(runner)


class NativeRunnerTests(unittest.TestCase):
    def setUp(self):
        # Keep the fake flaky cases out of the real job summary and annotations when this runs in CI.
        kept = {key: value for key, value in os.environ.items() if key not in ('GITHUB_ACTIONS', 'GITHUB_STEP_SUMMARY')}
        environment = patch.dict(os.environ, kept, clear=True)
        environment.start()
        self.addCleanup(environment.stop)
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)
        folders = patch.object(runner, 'leak_folders', return_value=[self.temp])
        folders.start()
        self.addCleanup(folders.stop)

    def exercise(self, mode='pass', requested=()):
        names = [f'Case{index}' for index in range(75)]
        calls = []
        def execute(command, **kwargs):
            if command[1] == '--list-tests':
                return subprocess.CompletedProcess(command, 0, '\n'.join(names))
            batch = command[1:]
            calls.extend(batch)
            if mode == 'crash':
                return subprocess.CompletedProcess(command, 1, '')
            if mode in runner.LEAK_PREFIXES:
                (self.temp / f'{mode}{batch[0]}' / 'saved').mkdir(parents=True)
            if mode == 'missing':
                batch = batch[:-1]
            if mode == 'duplicate':
                batch = [*batch, batch[0]]
            return subprocess.CompletedProcess(command, 0, ''.join(f'[PASS] {name}\n' for name in batch))
        output = io.StringIO()
        with patch.object(runner.subprocess, 'run', side_effect=execute), contextlib.redirect_stdout(output), contextlib.redirect_stderr(io.StringIO()):
            result = runner.run_tests(Path('/fixture'), 2, requested)
        if not requested:
            expected = 75 if mode == 'pass' or mode in runner.LEAK_PREFIXES else 0 if mode == 'crash' else 56
            self.assertIn(f'Verified {expected}/75 native cases', output.getvalue())
        return result, calls, names

    def test_full_inventory_and_exact_selection(self):
        result, calls, names = self.exercise()
        self.assertEqual(result, 0)
        self.assertCountEqual(calls, names)
        result, calls, _ = self.exercise(requested=['Case3', 'Case7'])
        self.assertEqual(result, 0)
        self.assertCountEqual(calls, ['Case3', 'Case7'])

    @unittest.skipIf(sys.platform == 'win32', 'uses a shell script as the test program')
    def test_output_that_is_not_text_is_still_read(self):
        binary = self.temp / 'binary'
        binary.write_text('#!/bin/sh\n[ "$1" = --list-tests ] && echo Case0 && exit\nprintf "\\377\\n[PASS] Case0\\n"\n')
        binary.chmod(0o755)
        output = io.StringIO()
        with contextlib.redirect_stdout(output):
            self.assertEqual(runner.run_tests(binary, 1), 0)
        self.assertIn('\\xff', output.getvalue())

    def test_shards_partition_the_selection(self):
        names = [f'Case{index}' for index in range(75)]
        serial = {'Case4', 'Case5', 'Case6', 'Case70'}
        shards = []
        for index in range(1, 5):
            batches = []
            def execute(command, **kwargs):
                if command[1] == '--list-tests':
                    return subprocess.CompletedProcess(command, 0, '\n'.join(names))
                batches.append(command[1:])
                return subprocess.CompletedProcess(command, 0, ''.join(f'[PASS] {name}\n' for name in command[1:]))
            with patch.object(runner.subprocess, 'run', side_effect=execute), contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(runner.run_tests(Path('/fixture'), 2, serial=serial, shard=(index, 4)), 0)
            ran = [name for batch in batches for name in batch]
            # Serial cases still run alone, after the shard's parallel cases.
            alone = [batch[0] for batch in batches if len(batch) == 1 and batch[0] in serial]
            self.assertEqual(alone, [name for name in ran if name in serial])
            self.assertEqual(ran[len(ran) - len(alone):], alone)
            shards.append(ran)
        self.assertCountEqual([name for ran in shards for name in ran], names)
        self.assertEqual(len({name for ran in shards for name in ran}), len(names))
        self.assertTrue(all(18 <= len(ran) <= 19 for ran in shards))

    def test_serial_cases_run_alone_after_parallel_batches(self):
        names = [f'Case{index}' for index in range(75)]
        batches, running, overlapped, lock = [], [0], [], threading.Lock()
        def execute(command, **kwargs):
            if command[1] == '--list-tests':
                return subprocess.CompletedProcess(command, 0, '\n'.join(names))
            with lock:
                running[0] += 1
                overlapped.append((command[1:], running[0]))
            time.sleep(0.01)
            with lock:
                batches.append(command[1:])
                running[0] -= 1
            return subprocess.CompletedProcess(command, 0, ''.join(f'[PASS] {name}\n' for name in command[1:]))
        with patch.object(runner.subprocess, 'run', side_effect=execute), contextlib.redirect_stdout(io.StringIO()) as output:
            self.assertEqual(runner.run_tests(Path('/fixture'), 3, serial={'Case4', 'Case70', 'Absent'}), 0)
        self.assertIn('Serial cases not in this inventory: Absent', output.getvalue())
        self.assertEqual(batches[-2:], [['Case4'], ['Case70']])
        self.assertCountEqual([name for batch in batches[:-2] for name in batch], set(names) - {'Case4', 'Case70'})
        self.assertEqual([depth for batch, depth in overlapped if batch in (['Case4'], ['Case70'])], [1, 1])

    def test_incomplete_duplicate_and_failed_batches_fail(self):
        for mode in ['missing', 'duplicate', 'crash']:
            with self.subTest(mode=mode):
                self.assertEqual(self.exercise(mode)[0], 1)
        for names in [['Unknown'], ['Case3', 'Case3']]:
            with self.assertRaises(ValueError):
                self.exercise(requested=names)

    def test_new_temp_leftovers_fail_the_run(self):
        (self.temp / 'uam-runner-spool-before').mkdir()
        self.assertEqual(self.exercise()[0], 0)
        for prefix in runner.LEAK_PREFIXES:
            with self.subTest(prefix=prefix):
                self.assertEqual(self.exercise(prefix)[0], 1)

    def test_a_helper_stopped_while_starting_or_finishing_is_not_a_leak(self):
        # (files in the folder, expected result); the folder of a running helper always has its lock file.
        spool = 'uam-runner-spool-5b015110-f677-456d-9638-909e6aa915fb'
        for name, files, expected in [(spool, [], 0), (spool, ['.owner-lock.pending'], 0), (spool, ['.owner-lock'], 1),
                                      (spool, ['.owner-lock.pending', 'case.stdout'], 1), ('uam-runner-spool-location-7', [], 1)]:
            folder = self.temp / name
            def execute(command, **kwargs):
                if command[1] == '--list-tests':
                    return subprocess.CompletedProcess(command, 0, 'One')
                folder.mkdir()
                for file in files:
                    (folder / file).touch()
                return subprocess.CompletedProcess(command, 0, '[PASS] One\n')
            output, errors = io.StringIO(), io.StringIO()
            with self.subTest(name=name, files=files), patch.object(runner.subprocess, 'run', side_effect=execute), \
                    contextlib.redirect_stdout(output), contextlib.redirect_stderr(errors):
                self.assertEqual(runner.run_tests(Path('/fixture'), 1), expected)
                self.assertEqual(folder.exists(), bool(expected))
                if expected:
                    self.assertIn(f'{folder}: {", ".join(files) or "empty"}', errors.getvalue())
                    shutil.rmtree(folder)
                else:
                    self.assertIn(str(folder), output.getvalue())

    def test_retry_failed_once_reruns_only_failed_cases(self):
        attempts = {}
        def execute(command, **kwargs):
            if command[1] == '--list-tests':
                return subprocess.CompletedProcess(command, 0, 'Flaky\nSteady\nBroken')
            output = ''
            for name in command[1:]:
                attempts[name] = attempts.get(name, 0) + 1
                if name == 'Steady' or (name == 'Flaky' and attempts[name] > 1):
                    output += f'[PASS] {name}\n'
            return subprocess.CompletedProcess(command, 1 if 'Broken' in command or attempts.get('Flaky') == 1 else 0, output)
        for requested, expected in [(['Flaky', 'Steady'], 0), (['Flaky', 'Broken'], 1)]:
            attempts.clear()
            with self.subTest(requested=requested), patch.object(runner.subprocess, 'run', side_effect=execute), \
                    contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(runner.run_tests(Path('/fixture'), 1, requested, retry_failed_once=True), expected)
                self.assertEqual(attempts.get('Steady', 0), 1 if 'Steady' in requested else 0)
                self.assertEqual(attempts['Flaky'], 2)
        with patch.object(runner.subprocess, 'run', side_effect=execute), contextlib.redirect_stdout(io.StringIO()), \
                contextlib.redirect_stderr(io.StringIO()):
            attempts.clear()
            self.assertEqual(runner.run_tests(Path('/fixture'), 1, ['Flaky']), 1)

    extra_output = ''

    def run_bad_exit(self, exits, inventory='One\nTwo', failing=(), missing=(), **options):
        """Each batch prints a [PASS] or [FAIL] line per case, then its process ends with the next code in exits."""
        exits, batches = list(exits), []
        def execute(command, **kwargs):
            if command[1] == '--list-tests':
                return subprocess.CompletedProcess(command, 0, inventory)
            batches.append(command[1:])
            lines = [f'[FAIL] {name}: broken' if name in failing else f'[PASS] {name}' for name in command[1:] if name not in missing]
            return subprocess.CompletedProcess(command, exits.pop(0), ''.join(f'{line}\n' for line in lines) + self.extra_output)
        with patch.object(runner.subprocess, 'run', side_effect=execute), contextlib.redirect_stdout(io.StringIO()) as output, \
                contextlib.redirect_stderr(io.StringIO()) as errors:
            result = runner.run_tests(Path('/fixture'), 1, **options)
        self.assertEqual(exits, [])
        return result, batches, output.getvalue() + errors.getvalue()

    def test_process_failure_after_every_case_passed_is_retried_once_and_not_hidden(self):
        both = ['One', 'Two']
        for code in (1, -11, 0xC0000005):
            for quarantine in (None, {'Two': '#1'}):
                with self.subTest(code=code, quarantine=quarantine):
                    options = {'retry_failed_once': True, 'quarantine': quarantine}
                    result, batches, output = self.run_bad_exit([code, code], **options)
                    self.assertEqual((result, batches), (1, [both, both]))
                    self.assertIn('failed again on retry: process exit after Two (2 cases)', output)
                    result, batches, output = self.run_bad_exit([code, 0], **options)
                    self.assertEqual((result, batches), (0, [both, both]))
                    self.assertIn('FLAKY NATIVE TESTS: 1 failed, then passed on retry', output)
                    self.assertIn(f'their process exited with code {code}.', output)
                    self.assertEqual(self.run_bad_exit([code], quarantine=quarantine)[:2], (1, [both]))

    def test_process_crash_beside_a_reported_or_quarantined_failure_is_not_hidden(self):
        options = {'retry_failed_once': True, 'quarantine': {'Known': '#1'}, 'inventory': 'Known\nOne\nTwo', 'failing': ['Known']}
        # Exit code 1 belongs to the quarantined case, so nothing else is rerun.
        self.assertEqual(self.run_bad_exit([1, 1], **options)[:2], (0, [['Known', 'One', 'Two'], ['Known']]))
        # Any other code means the process also crashed; the cases that passed must then end cleanly without it.
        self.assertEqual(self.run_bad_exit([-6, 1, -6], **options)[:2], (1, [['Known', 'One', 'Two'], ['Known'], ['One', 'Two']]))
        self.assertEqual(self.run_bad_exit([-6, 1, 0], **options)[0], 0)
        # Without the retry a quarantined failure does not excuse the crash either.
        self.assertEqual(self.run_bad_exit([-6], **{**options, 'retry_failed_once': False})[0], 1)

    def test_failed_exit_check_beside_a_quarantined_failure_is_not_hidden(self):
        options = {'retry_failed_once': True, 'quarantine': {'Known': '#1'}, 'inventory': 'Known\nOne', 'failing': ['Known']}
        with patch.object(self, 'extra_output', '[FAIL] state pushes reused 1 cached value(s)\n'):
            self.assertEqual(self.run_bad_exit([1, 1, 1], **options)[:2], (1, [['Known', 'One'], ['Known'], ['One']]))

    def test_result_of_a_case_outside_the_batch_is_not_hidden(self):
        with patch.object(self, 'extra_output', '[PASS] Ghost\n'):
            self.assertEqual(self.run_bad_exit([0, 0], retry_failed_once=True)[:2], (1, [['One', 'Two'], ['One', 'Two']]))

    def test_programs_flush_each_result_so_a_crash_cannot_lose_it(self):
        tests = Path(__file__).resolve().parent
        for name in ('core_tests.cpp', 'remote_refresh_feedback_test_main.cpp', 'bootstrap_probe/main.cpp'):
            with self.subTest(program=name):
                passes = [line for line in (tests / name).read_text(encoding='utf-8').splitlines() if '"[PASS] "' in line]
                self.assertEqual(len(passes), 1)
                self.assertIn('<< std::flush;', passes[0])

    def test_crash_inside_a_case_retries_only_the_cases_without_a_result(self):
        result, batches, _ = self.run_bad_exit([-11, 1], missing=['Two'], retry_failed_once=True)
        self.assertEqual((result, batches), (1, [['One', 'Two'], ['Two']]))

    def test_quarantine_reports_only_listed_failures(self):
        def execute(command, **kwargs):
            if command[1] == '--list-tests':
                return subprocess.CompletedProcess(command, 0, 'Known\nOther\nSteady')
            output = ''.join(f'[PASS] {name}\n' for name in command[1:] if name == 'Steady')
            return subprocess.CompletedProcess(command, 0 if output and len(command) == 2 else 1, output)
        for requested, expected in [(['Known', 'Steady'], 0), (['Known', 'Other'], 1)]:
            with self.subTest(requested=requested), patch.object(runner.subprocess, 'run', side_effect=execute), \
                    contextlib.redirect_stdout(io.StringIO()) as output, contextlib.redirect_stderr(io.StringIO()):
                self.assertEqual(runner.run_tests(Path('/fixture'), 1, requested, True, {'Known': '#1'}), expected)
                self.assertIn('QUARANTINED: Known (#1)', output.getvalue())

    def run_flaky_fixture(self, inventory, first_output, returncode=1):
        attempted = set()
        def execute(command, **kwargs):
            if command[1] == '--list-tests':
                return subprocess.CompletedProcess(command, 0, inventory)
            if len(command) > 2 and not attempted.intersection(command[1:]):
                attempted.update(command[1:])
                return subprocess.CompletedProcess(command, returncode, first_output)
            passes = [name for name in command[1:] if name != 'Broken']
            return subprocess.CompletedProcess(command, 0 if passes else 1, ''.join(f'[PASS] {name}\n' for name in passes))
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            (root / 'binary').touch()
            (root / 'quarantine.txt').write_text('Known #12\n')
            environment = {'GITHUB_ACTIONS': 'true', 'GITHUB_STEP_SUMMARY': str(root / 'summary.md')}
            argv = ['run_native_tests.py', str(root / 'binary'), '--retry-failed-once', '--quarantine', str(root / 'quarantine.txt'),
                    '--flaky-report', str(root / 'nested/flaky.json')]
            with patch.object(runner.subprocess, 'run', side_effect=execute), patch.object(sys, 'argv', argv), patch.dict(os.environ, environment), \
                    contextlib.redirect_stdout(io.StringIO()) as output, contextlib.redirect_stderr(io.StringIO()):
                result = runner.main()
            report = root / 'nested/flaky.json'
            summary = root / 'summary.md'
            return (result, output.getvalue(), json.loads(report.read_text()) if report.exists() else None,
                    summary.read_text() if summary.exists() else None)

    def test_pass_on_retry_stays_green_and_is_reported(self):
        first = '[PASS] Steady\n[FAIL] Flaky: budget missed\n[FAIL] Flaky2: other\n[FAIL] Known: lease\n'
        result, output, report, summary = self.run_flaky_fixture('Flaky\nFlaky2\nKnown\nCrashed\nSteady', first)
        self.assertEqual(result, 0)
        self.assertEqual(report, [
            {'case': 'Flaky', 'firstFailure': ['[FAIL] Flaky: budget missed'], 'quarantine': None},
            {'case': 'Flaky2', 'firstFailure': ['[FAIL] Flaky2: other'], 'quarantine': None},
            {'case': 'Known', 'firstFailure': ['[FAIL] Known: lease'], 'quarantine': '#12'},
            {'case': 'Crashed', 'firstFailure': ['No [FAIL] line for this case; its batch exited with code 1.'], 'quarantine': None}])
        block = output[output.index('FLAKY NATIVE TESTS: 4 failed, then passed on retry'):]
        self.assertIn('Known (quarantined #12)\n    [FAIL] Known: lease', block)
        self.assertIn('::warning title=Flaky native test::Crashed\n', block)
        self.assertNotIn('Steady', block)
        self.assertIn('- `Known` (quarantined #12)', summary)
        self.assertIn('  [FAIL] Flaky: budget missed', summary)

    def test_flaky_case_is_still_reported_when_another_case_fails(self):
        result, output, report, _ = self.run_flaky_fixture('Flaky\nBroken', '[FAIL] Flaky: first\n[FAIL] Broken: always\n')
        self.assertEqual(result, 1)
        self.assertEqual([entry['case'] for entry in report], ['Flaky'])
        self.assertIn('::warning title=Flaky native test::Flaky', output)

    def test_no_flaky_output_when_nothing_flakes(self):
        result, output, report, summary = self.run_flaky_fixture('One\nTwo', '[PASS] One\n[PASS] Two\n', returncode=0)
        self.assertEqual((result, report, summary), (0, None, None))
        self.assertNotIn('FLAKY', output)
        self.assertNotIn('::warning', output)

    def test_empty_and_duplicate_inventory_are_rejected(self):
        for inventory in ['', 'Case1\nCase1', '[PASS] Case1']:
            result = subprocess.CompletedProcess([], 0, inventory)
            with patch.object(runner.subprocess, 'run', return_value=result), self.assertRaises(ValueError):
                runner.run_tests(Path('/fixture'), 2)


if __name__ == '__main__':
    unittest.main()
