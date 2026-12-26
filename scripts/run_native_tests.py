"""Run every selected native case once, in bounded, isolated processes."""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor, as_completed
from pathlib import Path
import json
import os
import re
import subprocess
import sys
import tempfile
import time

# Folders a case removes on every exit path; one left after the run fails it (#751).
LEAK_PREFIXES = ('uam-native-history-test-home-', 'uam-runner-spool-', 'uam-cold-local-admission-')


def failure_lines(name, output, returncode):
    """The decisive first-attempt lines for a case; a crash or incomplete batch leaves no [FAIL] line."""
    lines = [line[:500] for line in output.splitlines() if line.startswith(f'[FAIL] {name}:')]
    return lines or [f'No [FAIL] line for this case; its batch exited with code {returncode}.']


def report_flaky(flaky, first_failures, quarantine, report_path):
    """Name every pass-on-retry case in the log, annotations, job summary and report file; never changes the result."""
    entries = [{'case': name, 'firstFailure': first_failures[name], 'quarantine': quarantine.get(name)} for name in flaky]
    heading = f'FLAKY NATIVE TESTS: {len(flaky)} failed, then passed on retry'
    print(f'\n{"=" * 16} {heading} {"=" * 16}')
    summary = [f'### {heading}', '']
    for entry in entries:
        tag = f' (quarantined {entry["quarantine"]})' if entry['quarantine'] else ''
        print(entry['case'] + tag)
        print(*(f'    {line}' for line in entry['firstFailure']), sep='\n')
        summary += [f'- `{entry["case"]}`{tag}', '  ```text', *(f'  {line}' for line in entry['firstFailure']), '  ```']
        if os.environ.get('GITHUB_ACTIONS') == 'true':
            print(f'::warning title=Flaky native test::{entry["case"]}')
    print('=' * (len(heading) + 34), flush=True)
    try:
        if os.environ.get('GITHUB_STEP_SUMMARY'):
            with open(os.environ['GITHUB_STEP_SUMMARY'], 'a', encoding='utf-8') as summary_file:
                summary_file.write('\n'.join(summary) + '\n')
        if report_path:
            report_path.parent.mkdir(parents=True, exist_ok=True)
            report_path.write_text(json.dumps(entries, indent=2) + '\n', encoding='utf-8')
    except OSError as error:
        print(f'Could not write the flaky test report: {error}', file=sys.stderr)


def leak_folders(binary):
    """Where the cases' fs::temp_directory_path() resolves, and the binary's folder, where Windows runners spool."""
    if sys.platform == 'darwin':
        temp = '/tmp'
    elif os.name == 'nt':
        temp = os.environ.get('TMP') or os.environ.get('TEMP') or tempfile.gettempdir()
    else:
        temp = tempfile.gettempdir()
    return [Path(temp), binary.parent]


def temp_leftovers(folders):
    try:
        return {entry for folder in folders if folder.is_dir() for entry in folder.iterdir() if entry.name.startswith(LEAK_PREFIXES)}
    except OSError:
        return set()


def remove_unfinished_spool(folder):
    """Remove the folder of a helper that a case stopped while it was starting or finishing; True when it is gone.

    Only its lock file was missing or unfinished, so the test program leaves it alone. Any other content is a leak."""
    if not re.fullmatch(r'uam-runner-spool-[0-9a-fA-F]{8}(-[0-9a-fA-F]{4}){3}-[0-9a-fA-F]{12}', folder.name):
        return False
    try:
        if {entry.name for entry in folder.iterdir()} <= {'.owner-lock.pending'}:
            (folder / '.owner-lock.pending').unlink(missing_ok=True)
            folder.rmdir()
            print(f'Removed the empty folder of a helper stopped while starting or finishing: {folder}')
            return True
    except OSError:
        pass
    return False


def describe_leftover(folder):
    """The folder and up to 20 names in it, which tell what left it."""
    try:
        names = sorted(entry.name for entry in folder.iterdir())
    except OSError as error:
        return f'    {folder}: {error}'
    return f'    {folder}: {", ".join(names[:20]) or "empty"}{f" and {len(names) - 20} more" if len(names) > 20 else ""}'


def run_tests(binary, jobs, requested=(), retry_failed_once=False, quarantine=None, serial=frozenset(), shard=(1, 1), flaky_report=None):
    environment = os.environ.copy()
    if sys.platform == 'darwin':
        environment['TMPDIR'] = '/tmp'
    # ccache base_dir compiles __FILE__ relative to the build tree, not to a multi-config Release/ subfolder.
    workdir = next((d for d in binary.resolve().parents if (d / 'CMakeCache.txt').exists()), binary.parent)
    inventory = subprocess.run([str(binary), '--list-tests'], capture_output=True, text=True,
                               check=True, cwd=workdir, env=environment)
    names = inventory.stdout.splitlines()
    if not names or any(not name.isidentifier() for name in names) or len(set(names)) != len(names):
        raise ValueError('Native test inventory is empty, malformed or contains duplicate names.')
    selected = list(requested) if requested else names
    if len(set(selected)) != len(selected) or set(selected) - set(names):
        raise ValueError('Requested tests contain unknown or duplicate names.')
    if shard[1] > 1:
        # Every Nth case in inventory order, so each shard gets a similar mix of areas and serial cases.
        selected = selected[shard[0] - 1::shard[1]]
        print(f'Shard {shard[0]}/{shard[1]}: {len(selected)} cases.')
    if serial - set(names):
        print(f'Serial cases not in this inventory: {" ".join(sorted(serial - set(names)))}')
    # ponytail: a before/after diff, so a second suite running on the same machine at once can be blamed for its leftovers.
    folders = leak_folders(binary)
    existing = temp_leftovers(folders)
    started = time.perf_counter()
    passed = 0
    passed_names = set()
    retried_passes = set()
    first_failures = {}
    failed = False
    # Batches whose process failed although its cases passed, as (passed cases, exit code). Kept apart from failed,
    # which the case retry and the quarantine recalculate from case results alone.
    bad_exits = []
    flaky_exits = []

    def execute(batch):
        # A case may log damaged provider output, which is not valid text.
        return subprocess.run([str(binary), *batch], stdout=subprocess.PIPE,
                              stderr=subprocess.STDOUT, text=True, errors='backslashreplace', timeout=900,
                              cwd=workdir, env=environment)

    # Small batches balance slow process/timeout fixtures without one process per tiny assertion, and keep every batch
    # inside its fifteen minutes: some cases start hundreds of Git processes and take minutes on GitHub's Intel Macs. Cases with
    # tight wall-clock budgets then run one at a time, each in a fresh process with nothing else running.
    phases = [([name for name in selected if name not in serial], jobs, 4),
              ([name for name in selected if name in serial], 1, 1)]
    for phase_names, workers, size in phases:
        batches = [phase_names[index:index + size] for index in range(0, len(phase_names), size)]
        with ThreadPoolExecutor(max_workers=workers) as pool:
            pending = {pool.submit(execute, batch): batch for batch in batches}
            for future in as_completed(pending):
                batch = pending[future]
                try:
                    result = future.result()
                    print(result.stdout, end='', flush=True)
                    actual = [line[len('[PASS] '):] for line in result.stdout.splitlines()
                              if line.startswith('[PASS] ')]
                    counts = Counter(actual)
                    passed += sum(counts[name] == 1 for name in batch)
                    passed_names.update(name for name in batch if counts[name] == 1)
                    if result.returncode or counts != Counter(batch):
                        print(f'Batch failed or returned an incomplete inventory: {batch}', file=sys.stderr)
                        failed = True
                        first_failures.update((name, failure_lines(name, result.stdout, result.returncode))
                                              for name in batch if counts[name] != 1)
                        lines = result.stdout.splitlines()
                        reported = [name for name in batch if any(line.startswith(f'[FAIL] {name}:') for line in lines)]
                        clean = [name for name in batch if counts[name] == 1]
                        # The harness reports a failed exit check as [FAIL] without a case name.
                        outside = any(line.startswith('[FAIL] ') and not any(line.startswith(f'[FAIL] {name}:') for name in batch)
                                      for line in lines)
                        # A failed case explains exit code 1, and a case without a result explains a crash. Anything
                        # else went wrong outside the cases, for example in teardown after the last one.
                        if clean and set(clean) | set(reported) == set(batch) and \
                                (outside or not reported or result.returncode not in (0, 1)):
                            bad_exits.append((clean, result.returncode))
                except (OSError, subprocess.TimeoutExpired) as error:
                    print(f'Native test batch failed: {error}', file=sys.stderr)
                    failed = True
                    first_failures.update((name, [f'Its batch did not finish: {type(error).__name__}.']) for name in batch)
    print(f'Verified {passed}/{len(selected)} native cases in '
          f'{time.perf_counter() - started:.2f}s with {jobs} processes '
          f'({len(phases[1][0])} run serially).')
    if failed and retry_failed_once:
        # CI-only flake tolerance: each failed case gets exactly one fresh, isolated rerun.
        retry = [name for name in selected if name not in passed_names]
        if retry:
            print(f'Retrying {len(retry)} failed native cases once: {" ".join(retry)}', flush=True)
        failed = False
        for name in retry:
            try:
                result = execute([name])
                print(result.stdout, end='', flush=True)
                if not result.returncode and result.stdout.splitlines().count(f'[PASS] {name}') == 1:
                    retried_passes.add(name)
                if result.returncode or result.stdout.splitlines().count(f'[PASS] {name}') != 1:
                    print(f'Native case failed again on retry: {name}', file=sys.stderr)
                    failed = True
            except (OSError, subprocess.TimeoutExpired) as error:
                print(f'Native case retry failed: {name}: {error}', file=sys.stderr)
                failed = True
        if retry:
            print(f'Retry {"failed" if failed else "passed"} for {len(retry)} native cases.')
        # The cases of a badly ended process run together once more, and that process must also end cleanly.
        first_exits, bad_exits = bad_exits, []
        for names_run, returncode in first_exits:
            label = f'process exit after {names_run[-1]} ({len(names_run)} cases)'
            print(f'Retrying once: {label}, exit code {returncode}.', flush=True)
            try:
                result = execute(names_run)
                print(result.stdout, end='', flush=True)
                again = Counter(line[len('[PASS] '):] for line in result.stdout.splitlines() if line.startswith('[PASS] '))
                problem = None if not result.returncode and again == Counter(names_run) else f'exit code {result.returncode}'
            except (OSError, subprocess.TimeoutExpired) as error:
                problem = str(error)
            if problem:
                print(f'Native test process failed again on retry: {label}: {problem}', file=sys.stderr)
                bad_exits.append((names_run, returncode))
            else:
                flaky_exits.append(label)
                first_failures[label] = [f'These cases passed, but their process exited with code {returncode}.']
    if quarantine:
        still_failing = [name for name in selected if name not in passed_names and name not in retried_passes]
        for name in selected:
            if name in quarantine and name in passed_names:
                print(f'QUARANTINE PASSED: {name} ({quarantine[name]}); consider removing it from the list.')
        for name in still_failing:
            if name in quarantine:
                print(f'QUARANTINED: {name} ({quarantine[name]})')
        failed = any(name not in quarantine for name in still_failing) or (failed and not still_failing)
    leftovers = sorted(path for path in temp_leftovers(folders) - existing if not remove_unfinished_spool(path))
    if leftovers:
        print(f'Native cases left {len(leftovers)} temporary folder(s) behind (#751):', *map(describe_leftover, leftovers), sep='\n', file=sys.stderr)
        failed = True
    if retried_passes or flaky_exits:
        report_flaky([name for name in selected if name in retried_passes] + flaky_exits, first_failures, quarantine or {}, flaky_report)
    return 1 if failed or bad_exits else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__, fromfile_prefix_chars='@')
    parser.add_argument('binary', type=Path)
    parser.add_argument('names', nargs='*', help='Exact case names, or @file with one per line; omit to run the full inventory.')
    parser.add_argument('--jobs', type=int, default=2)
    parser.add_argument('--quarantine', type=Path,
                        help='CI-only list of "<case> #<issue>" lines whose failures are reported, not fatal.')
    parser.add_argument('--serial', type=Path,
                        help='List of case names with tight wall-clock budgets; they run one at a time after the rest.')
    parser.add_argument('--retry-failed-once', action='store_true',
                        help='Rerun each failed case, and the cases of a process that failed after they passed, once; for CI timing flakes only.')
    parser.add_argument('--flaky-report', type=Path, metavar='PATH',
                        help='Write a JSON list of cases that passed only on retry; no file is written when none did.')
    parser.add_argument('--shard', default='1/1', metavar='I/N',
                        help='Run only shard I of N; together the N shards run every selected case exactly once.')
    args = parser.parse_intermixed_args()
    if args.jobs < 1:
        parser.error('--jobs must be at least 1')
    try:
        shard = tuple(int(part) for part in args.shard.split('/'))
        if len(shard) != 2 or not 1 <= shard[0] <= shard[1]:
            raise ValueError
    except ValueError:
        parser.error('--shard must be I/N with 1 <= I <= N')
    try:
        quarantine = None
        if args.quarantine:
            quarantine = {}
            for line in args.quarantine.read_text().splitlines():
                if line.strip() and not line.startswith('#'):
                    name, issue = line.split()
                    quarantine[name] = issue
        serial = frozenset()
        if args.serial:
            serial = frozenset(line.split()[0] for line in args.serial.read_text().splitlines()
                               if line.strip() and not line.strip().startswith('#'))
        return run_tests(args.binary.resolve(strict=True), args.jobs, args.names, args.retry_failed_once, quarantine, serial, shard, args.flaky_report)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f'Native tests could not run: {error}', file=sys.stderr)
        return 1


if __name__ == '__main__':
    sys.exit(main())
