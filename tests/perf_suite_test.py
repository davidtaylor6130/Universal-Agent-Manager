"""Checks scripts/perf_suite.py parsing without a build: python3 tests/perf_suite_test.py"""
import json
import re
import sys
import tempfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'scripts'))
import perf_suite  # noqa: E402

# Every native case the suite runs still exists, so a rename cannot silently empty the report.
sources = (perf_suite.ROOT / 'tests' / 'interaction_performance_tests.cpp').read_text(encoding='utf-8')
for case, _, _ in perf_suite.NATIVE:
    assert f'UAM_TEST({case})' in sources, case

# The printed formats of the timed cases map to their metrics.
lines = {
    'PerformanceIdleInstallPushTick': '[TIMING] idle install 2000 chats: slices=1.5 ms digests=2 ms; push tick p50 unchanged=3.25 ms, one chat changed=4 ms, large loaded chat changed=5 ms',
    'PerformanceStreamingStatePushTick': '[TIMING] streaming push fixture: fingerprint p50=1 ms; ticks=62 calls=35 rebuilds=9 pushes=9 per-rebuild p50=2.5 ms; UI-thread push cost=40.1 ms/s, cheapest of 3 windows',
    'PerformanceSuiteUamRequestOverhead': '[SIZE] uam-control full catalogue: 4000 bytes, 20 tools',
}
lines['PerformanceMemoryPollOnLargeInstall'] = '[TIMING] memory poll, 2000 chats, 1000 queued: p50=5e-05 ms'
refresh = perf_suite.parse_native_output('PerformanceRefreshFullStateFingerprint', [
    '[SIZE] refresh full state 2000 chats: reply=1234567 bytes',
    '[TIMING] refresh full state 2000 chats: refresh p50=120.5 ms p95=130 ms; initial load p50=200 ms p95=210.25 ms '
    '(serialize and dump p50=110 ms, baseline seed p50=80 ms, freeing the rest of the reply p50=60 ms); samples=21'])
assert refresh == {'refresh_2000_p50_ms': 120.5, 'refresh_2000_p95_ms': 130.0, 'initial_load_state_2000_p50_ms': 200.0,
                   'initial_load_state_2000_p95_ms': 210.25, 'refresh_2000_reply_bytes': 1234567.0}, refresh
for case, line in lines.items():
    assert any(name == case and re.search(pattern.replace(r'[\d.]+', perf_suite.NUMBER), line) for name, pattern, _ in perf_suite.NATIVE), case

# All providers and contexts survive parsing, including zero-tool reviewers and explicit CLI exclusions.
exposure_lines = ['[SIZE] uam-control full catalogue: 9694 bytes, 17 tools',
                  '[SIZE] computer-use full catalogue: 4000 bytes, 5 tools']
for index, provider in enumerate(perf_suite.PROVIDERS):
    exposure_lines.append(f'[SIZE] {provider}-cli hello prompt text added: {index} bytes')
    for view in ('structured', 'cli'):
        for context in perf_suite.EXPOSURE_CONTEXTS:
            if view == 'cli' and context == 'goal_reviewer':
                exposure_lines.append(f'[SIZE] {provider}-cli {view} {context} status: unsupported (structured-only reviewer)')
            else:
                size, tools = (2, 0) if context == 'goal_reviewer' else (4000 + index, 10)
                exposure_lines.append(f'[SIZE] {provider}-cli {view} {context} uam-control exposure: {size} bytes, {tools} tools')
exposure = perf_suite.parse_native_output('PerformanceSuiteUamRequestOverhead', exposure_lines)
assert exposure['uam_control_catalog_bytes'] == 9694 and exposure['uam_control_catalog_tools'] == 17
assert exposure['computer_use_catalog_bytes'] == 4000
for index, provider in enumerate(perf_suite.PROVIDERS):
    assert exposure[f'{provider}_hello_prompt_added_bytes'] == index
    for view in ('structured', 'cli'):
        for context in perf_suite.EXPOSURE_CONTEXTS:
            prefix = f'uam_control_{provider}_{view}_{context}'
            if view == 'cli' and context == 'goal_reviewer':
                assert exposure[f'{prefix}_status'] == 'unsupported (structured-only reviewer)'
                assert f'{prefix}_schema_bytes' not in exposure
            else:
                assert exposure[f'{prefix}_schema_bytes_div4_estimate'] == exposure[f'{prefix}_schema_bytes'] / 4
    assert exposure[f'uam_control_{provider}_structured_goal_reviewer_tools'] == 0
    assert exposure[f'uam_control_{provider}_structured_goal_reviewer_schema_bytes'] == 2  # serialized []
# Missing provider output is missing evidence, never fabricated zero exposure.
assert 'codex_hello_prompt_added_bytes' not in perf_suite.parse_native_output(
    'PerformanceSuiteUamRequestOverhead', ['[SIZE] claude-cli hello prompt text added: 0 bytes'])

summary = perf_suite.summarize_ui(['\x1b[22m\x1b[39m[TIMING] input 3 to committed draft: 2 ms\r\n', '[TIMING] input 4 to committed draft: 4 ms',
                                   '[TIMING] history response to committed initial page (2000 messages): 9 ms', 'noise'])
assert summary['input N to committed draft'] == {'count': 2, 'p50': 3.0, 'p95': 4.0, 'max': 4.0}, summary
assert 'history response to committed initial page (2000 messages)' in summary

log = ('[performance] PollTick took 812 ms; stages=startup:600,runtimes:700,side_chats:3,terminals:1,push:100,awake:0 ms.\n'
       '[performance] PollTick summary over 60 s: samples=240 slow(>=50ms)=2; p50/p95/max ms total=4/80/812 stages=startup:0/0/600,runtimes:3/60/700,push:1/50/120.\n'
       '[performance] statePatch serialization took 160 ms, bytes=10, changedChats=1\n')
polls = perf_suite.slow_poll_metrics(log)
assert polls['slow_poll_count'] == 2 and polls['slow_poll_max_ms'] == 812 and polls['slow_poll_stage_runtimes_max_ms'] == 700 and polls['slow_poll_stage_startup_max_ms'] == 600, polls
assert polls['slow_patch_max_ms'] == 160 and polls['slow_poll_stage_push_max_ms'] == 120, polls

with tempfile.TemporaryDirectory() as folder:
    run, baseline = Path(folder) / 'run.json', Path(folder) / 'baseline.json'
    run.write_text(json.dumps({'meta': {'revision': 'abc'}, 'metrics': {'cold_start_ms': 3000, 'uam_control_tools_bytes': 4000,
                                                                        'ui_proxy_new_thread_ms': 20, 'push_2000_unchanged_ms': 12}}))
    baseline.write_text(json.dumps({'metrics': {'cold_start_ms': 2000, 'push_2000_unchanged_ms': 24}}))
    table = perf_suite.report([run], baseline)
    assert '| Cold start | ms | 3,000 | 2,000 | +50% | 2,740 | 1,800 |' in table, table
    assert '| New thread * (empty chat to usable composer) | ms | 20 |' in table and '| "hello" tokens | tokens | — |' in table, table
    assert '| `push_2000_unchanged_ms` | 12 | 24 | -50% |' in table, table
    # Context schemas never inherit the old ungated catalogue baseline, nor fill billable-token rows.
    run.write_text(json.dumps({'metrics': exposure}))
    baseline.write_text(json.dumps({'metrics': {'uam_control_tools_bytes': 9694, 'claude_hello_prompt_added_bytes': 2}}))
    table = perf_suite.report([run], baseline)
    assert 'legacy baseline measured the ungated tool catalogue' in table
    assert '| "hello" tokens | tokens | — | — |' in table and 'tokens †' not in table
    assert '| `uam_control_claude_structured_local_root_schema_bytes` | 4,000 | — |  |' in table
    assert '| `uam_control_claude_cli_goal_reviewer_status` | unsupported (structured-only reviewer) | — |  |' in table
    assert 'not billable tokens' in table and 'prompt caching' in table
    for provider in perf_suite.PROVIDERS:
        assert f'`{provider}_hello_prompt_added_bytes`' in table
    run.write_text(json.dumps({'metrics': {'windows_session': 0}}))
    assert 'session 0' in perf_suite.report([run], baseline)
    # The fixture turns every provider off and the app environment carries no credentials or real home.
    root = perf_suite.write_fixture(Path(folder) / 'data', chats=3, long_messages=5)
    assert 'provider_availability=' in (root / 'settings.txt').read_text() and '"enabled":true' not in (root / 'settings.txt').read_text()
    assert len(json.loads((root / 'chats' / 'perf-chat-0000.json').read_text())['messages']) == 5
    import os
    os.environ['GH_TOKEN'] = os.environ['ANTHROPIC_API_KEY'] = 'secret'
    environment = perf_suite.hermetic_environment(root)
    assert 'GH_TOKEN' not in environment and 'ANTHROPIC_API_KEY' not in environment and environment['UAM_DATA_DIR'] == str(root)
    assert environment['HOME'] != os.path.expanduser('~') and 'CLAUDE_CODE_OAUTH_TOKEN' not in environment
    os.environ['SYSTEMROOT'] = 'C:\\Windows'  # how Python on Windows spells it
    assert perf_suite.hermetic_environment(root).get('SYSTEMROOT') == 'C:\\Windows'
    # Empty rows (no Windows session on macOS) are hidden; a driven run without a desktop is flagged.
    run.write_text(json.dumps({'meta': {'driven': {'interactive': False}}, 'metrics': {'windows_session': None, 'first_word_ms': 300}}))
    table = perf_suite.report([run], baseline)
    assert 'windows_session' not in table and '| First word | ms | 300 |' in table and 'no interactive desktop' in table, table
    # The driven fixture turns on only OpenCode, whose executable (like every provider's) is the fake, and pins its two chats.
    import perf_driven
    root = perf_driven.driven_fixture(Path(folder) / 'driven', chats=3, long_messages=5)
    settings = (root / 'settings.txt').read_text()
    assert settings.count('"enabled":true') == 1 and '"providerId":"opencode-cli","executionHostId":"local","enabled":true' in settings
    assert all(json.loads((root / 'chats' / f'{chat}.json').read_text())['pinned'] for chat in (perf_driven.LONG_CHAT, perf_driven.SHORT_CHAT))
    shims = perf_driven.write_shims(Path(folder) / 'bin')
    assert all(any(shims.glob(name + '*')) for name in ('claude', 'codex', 'opencode')) and str(perf_driven.FAKE) in next(shims.iterdir()).read_text()
    assert perf_driven.percentile([5, 1, 3, 2, 4], 0.95) == 5 and perf_driven.percentile([], 0.95) is None
# Only Windows session 0 launches with the network-service sandbox off, and a report names those switches.
assert perf_suite.session0_switches({'windows_session': 0, 'interactive': False}) == ['--disable-features=NetworkServiceSandbox']
for info in ({'windows_session': 2, 'interactive': True}, {'windows_session': None, 'interactive': False},
             {'macos_session': 'Background', 'interactive': False}, {'interactive': False}):
    assert perf_suite.session0_switches(info) == [], info
with tempfile.TemporaryDirectory() as folder:
    run = Path(folder) / 'run.json'
    run.write_text(json.dumps({'meta': {'app': {'session0_switches': ['--disable-features=NetworkServiceSandbox']}}, 'metrics': {'cold_start_ms': 900}}))
    assert 'launched the app with --disable-features=NetworkServiceSandbox' in perf_suite.report([run], None)
print('perf suite checks: ok')
