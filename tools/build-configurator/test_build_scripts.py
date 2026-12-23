"""Runs build.sh, build.ps1 and run_uam.sh against recorded stand-ins for every tool; nothing is built or downloaded."""
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import unittest
import zipfile

ROOT = Path(__file__).resolve().parents[2]
PROVIDERS = ('GEMINI', 'CODEX', 'CLAUDE', 'OPENCODE', 'COPILOT', 'ANTIGRAVITY')
# UAM_TEST_BASH runs the scripts in another bash, such as the 3.2 that macOS ships.
BASH = os.environ.get('UAM_TEST_BASH') or shutil.which('bash')
PWSH = shutil.which('pwsh')
BASIC_TOOLS = ('cat', 'cp', 'dirname', 'find', 'grep', 'head', 'mkdir', 'rm', 'sort')

CMAKE = r'''#!/bin/sh
case "$1" in
--version) echo "cmake version ${STUB_CMAKE:-4.2.1}"; exit 0 ;;
--help) echo "${STUB_CMAKE_HELP:-* Visual Studio 18 2026          = Generates Visual Studio 2026 project files.}"; exit 0 ;;
-E) shift
    case "$1" in
    make_directory) mkdir -p "$2" ;;
    copy_if_different) cp "$2" "$3" ;;
    esac
    exit $? ;;
esac
echo "cmake $*" >> "$STUB_LOG"
case "$*" in
*local_build_version.cmake) echo 5.3.0-alpha-7 ;;
--build*) mkdir -p "$2/Release"
    for name in uam-runner uam-runner.exe uam-runner.sha256 uam-runner.version uam-runner.manifest.json; do echo "$2" > "$2/$name"; done
    if [ "$2" = Builds ]; then echo app > Builds/Release/universal_agent_manager.exe; fi ;;
-S*) mkdir -p "$4/CMakeFiles" "$4/_deps/cef-subbuild"; echo "CMAKE_GENERATOR:INTERNAL=Broken" > "$4/CMakeCache.txt"; echo x > "$4/_deps/cef-subbuild/CMakeCache.txt"
    if [ "$4" = "$STUB_CONFIGURE_FAILS" ]; then echo "CMake Error: no compiler" >&2; exit 1; fi ;;
esac
'''


class ScriptFixture(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name).resolve()
        self.source = self.root / 'source with space'
        self.bin = self.root / 'bin'
        self.log = self.root / 'log.txt'
        self.bin.mkdir()
        self.log.touch()
        for relative in ('build.sh', 'build.ps1', 'run_uam.sh', 'scripts/acquire_remote_runners.ps1', 'scripts/runner_source_contract.ps1'):
            target = self.source / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy(ROOT / relative, target)
        for relative, text in {'CMakeLists.txt': '# fixture\n', 'src/common/a.cpp': '// a\n', 'src/remote/runner_protocol.h': 'constexpr int kRunnerProtocolVersion = 3;\n',
                               'UI-V2/package.json': '{"version": "5.3.0"}\n'}.items():
            target = self.source / relative
            target.parent.mkdir(parents=True, exist_ok=True)
            target.write_text(text, newline='')
        for name in BASIC_TOOLS:
            self.tool(name, f'#!/bin/sh\nexec /usr/bin/env PATH="{os.environ["PATH"]}" {name} "$@"\n')
        self.tool('cmake', CMAKE)
        self.tool('node', '#!/bin/sh\necho "${STUB_NODE:-v24.1.0}"\n')

    def tool(self, name, text=None, folder=None):
        path = (folder or self.bin) / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text or f'#!/bin/sh\necho "{name} $*" >> "$STUB_LOG"\n')
        path.chmod(0o755)
        return path

    def start(self, command, answers='', **environment):
        env = {'PATH': str(self.bin), 'HOME': str(self.root), 'STUB_LOG': str(self.log), 'POWERSHELL_TELEMETRY_OPTOUT': '1', **{key: str(value) for key, value in environment.items()}}
        self.log.write_text('')
        result = subprocess.run([str(part) for part in command], cwd=self.root, input=answers, env=env, capture_output=True, text=True)
        result.log = self.log.read_text().splitlines()
        result.text = result.stdout + result.stderr
        return result

    def configures(self, result):
        return {line.split(' -B ')[1].split()[0]: line for line in result.log if line.startswith('cmake -S')}

    def assert_providers(self, line, excluded):
        for provider in PROVIDERS:
            self.assertIn(f'-DUAM_ENABLE_RUNTIME_{provider}_CLI={"OFF" if provider in excluded else "ON"}', line)

    def assert_first_configure_was_forgotten(self):
        builds = self.source / 'Builds'
        for name in ('CMakeCache.txt', 'CMakeFiles', '_deps/cef-subbuild/CMakeCache.txt'):
            self.assertFalse((builds / name).exists(), name)
        self.assertTrue((builds / '_deps/cef-subbuild').is_dir())


@unittest.skipUnless(BASH and os.name == 'posix', 'bash is not available')
class MacBuildScriptTests(ScriptFixture):
    def setUp(self):
        super().setUp()
        self.tool('uname', '#!/bin/sh\necho Darwin\n')
        self.tool('xcode-select', '#!/bin/sh\nexit 0\n')
        self.tool('xcrun', '#!/bin/sh\necho /usr/bin/clang++\n')
        for name in ('npm', 'zig', 'x86_64-w64-mingw32-g++'):
            self.tool(name)

    def build(self, *arguments, answers='', **environment):
        return self.start([BASH, self.source / 'build.sh', *arguments], answers, **environment)

    def test_every_provider_can_be_switched_off_for_the_app_and_every_helper(self):
        for number, provider in enumerate(PROVIDERS, 1):
            with self.subTest(provider=provider):
                result = self.build(answers=f'{number}\nb\n')
                self.assertEqual(result.returncode, 0, result.text)
                configures = self.configures(result)
                self.assertEqual(set(configures), {'Builds/runner-linux-x86_64', 'Builds/runner-linux-arm64', 'Builds/runner-windows-x86_64', 'Builds'})
                for line in configures.values():
                    self.assert_providers(line, {provider})
        self.assertIn('6) [ON] Antigravity CLI', result.stdout)
        self.assertEqual((self.source / 'Builds/remote-artifacts/linux-arm64/uam-runner').read_text(), 'Builds/runner-linux-arm64\n')

    def test_a_build_without_menu_takes_the_exclusions_as_options(self):
        result = self.build('--yes', '--without', 'antigravity,gemini', '--without', 'copilot')
        self.assertEqual(result.returncode, 0, result.text)
        self.assertNotIn('Q) Quit', result.stdout)
        for line in self.configures(result).values():
            self.assert_providers(line, {'ANTIGRAVITY', 'GEMINI', 'COPILOT'})
        self.assertIn('-DUAM_PACKAGE_REMOTE_RUNNERS=ON', self.configures(result)['Builds'])

    def test_at_least_one_known_provider_must_stay(self):
        for arguments, message in [(['--without', 'gemini,codex,claude,opencode,copilot,antigravity'], 'At least one provider'), (['--without', 'gemni'], "Unknown provider 'gemni'"),
                                   (['--without'], 'needs a provider name'), (['--fast'], 'Unknown option')]:
            result = self.build('--yes', *arguments)
            self.assertEqual(result.returncode, 1)
            self.assertIn(message, result.stderr)
            self.assertEqual(result.log, [])
        result = self.build(answers='1\n2\n3\n4\n5\n6\nb\n')
        self.assertIn('At least one provider must stay ON.', result.stdout)
        self.assert_providers(self.configures(result)['Builds'], set(PROVIDERS[:5]))

    def test_help_explains_each_option_and_changes_nothing(self):
        result = self.build('--help')
        self.assertEqual(result.returncode, 0)
        for option in re.findall(r'^        (--[a-z-]+)\)|\| (--help)\)', (ROOT / 'build.sh').read_text(), re.M):
            self.assertRegex(result.stdout, rf'(?m)^  {"".join(option)}\b.* {{2,}}\w+')
        self.assertEqual(result.log, [])

    def test_the_menu_stops_clearly_when_input_ends(self):
        result = self.build(answers='6\n')
        self.assertEqual(result.returncode, 1)
        self.assertIn('--yes', result.stderr)
        self.assertEqual(result.log, [])

    def test_every_missing_tool_is_listed_with_its_command_before_anything_changes(self):
        for name in ('cmake', 'node', 'npm', 'zig', 'x86_64-w64-mingw32-g++'):
            (self.bin / name).unlink()
        self.tool('xcode-select', '#!/bin/sh\nexit 2\n')
        result = self.build('--yes', CMAKE_GENERATOR='Ninja')
        self.assertEqual(result.returncode, 1)
        for command in ('xcode-select --install', 'brew install cmake', 'brew install node', 'brew install ninja', 'brew install zig', 'brew install mingw-w64', 'https://brew.sh'):
            self.assertIn(command, result.stdout)
        self.assertIn('Nothing was built', result.stderr)
        self.assertEqual(result.log, [])
        self.assertFalse((self.source / 'Builds').exists())

    def test_tools_that_are_too_old_are_refused_by_version(self):
        result = self.build('--yes', STUB_CMAKE='3.23.3', STUB_NODE='v20.18.0')
        self.assertEqual(result.returncode, 1)
        self.assertRegex(result.stdout, r'CMake 3\.24 or newer \(.*is 3\.23\.3\)')
        self.assertRegex(result.stdout, r'Node\.js 20\.19\+.*is v20\.18\.0')
        for version, accepted in {'v20.19.0': True, 'v21.7.0': False, 'v22.11.0': False, 'v22.12.0': True, 'v23.0.0': True, 'v18.20.0': False}.items():
            self.assertEqual(self.build('--yes', '--skip-ssh-helpers', STUB_NODE=version).returncode == 0, accepted, version)

    def test_ssh_helpers_can_be_left_out_without_zig_or_mingw(self):
        for name in ('zig', 'x86_64-w64-mingw32-g++'):
            (self.bin / name).unlink()
        for result in (self.build('--yes', '--skip-ssh-helpers'), self.build(answers='s\nb\n')):
            self.assertEqual(result.returncode, 0, result.text)
            self.assertEqual(list(self.configures(result)), ['Builds'])
            self.assertIn('-DUAM_PACKAGE_REMOTE_RUNNERS=OFF', self.configures(result)['Builds'])

    def test_a_folder_built_without_ssh_keeps_working(self):
        (self.source / 'Builds').mkdir()
        (self.source / 'Builds/CMakeCache.txt').write_text('UAM_ENABLE_SSH:BOOL=OFF\n')
        self.assertIn('-DUAM_PACKAGE_REMOTE_RUNNERS=OFF', self.configures(self.build('--yes'))['Builds'])
        (self.source / 'Builds/CMakeCache.txt').write_text('UAM_ENABLE_SSH:BOOL=OFF\n')
        result = self.build(answers='s\nb\n')
        self.assertIn('-DUAM_ENABLE_SSH=ON', self.configures(result)['Builds'])

    def test_a_folder_that_remembers_its_own_ninja_needs_no_other(self):
        ninja = self.tool('ninja', folder=self.root / 'ide with space')
        (self.source / 'Builds').mkdir()
        cache = f'CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_MAKE_PROGRAM:FILEPATH={ninja}\n'
        (self.source / 'Builds/CMakeCache.txt').write_text(cache)
        self.assertEqual(self.build('--yes', '--skip-ssh-helpers').returncode, 0)
        (self.source / 'Builds/CMakeCache.txt').write_text(cache)
        ninja.unlink()
        self.assertIn('brew install ninja', self.build('--yes', '--skip-ssh-helpers').stdout)

    def test_a_failed_first_configure_leaves_nothing_that_breaks_the_next_run(self):
        result = self.build('--yes', '--skip-ssh-helpers', STUB_CONFIGURE_FAILS='Builds')
        self.assertEqual(result.returncode, 1)
        self.assertIn('Nothing needs deleting', result.stderr)
        self.assert_first_configure_was_forgotten()
        self.assertEqual(self.build('--yes', '--skip-ssh-helpers').returncode, 0)
        # A folder that has worked before keeps its settings.
        self.assertEqual(self.build('--yes', '--skip-ssh-helpers', STUB_CONFIGURE_FAILS='Builds').returncode, 1)
        self.assertTrue((self.source / 'Builds/CMakeCache.txt').is_file())

    def test_launcher_names_a_build_command_that_exists(self):
        result = self.start([BASH, self.source / 'run_uam.sh'])
        self.assertEqual(result.returncode, 1)
        self.assertIn('./build.sh', result.stdout)
        options = re.findall(r'-D(UAM_\w+)', result.stdout)
        declared = ''.join((ROOT / name).read_text() for name in ('CMakeLists.txt', 'cmake/build_features.cmake'))
        self.assertEqual([option for option in options if not re.search(rf'(option|set)\({option}\b', declared)], [])
        self.assertIn('-DUAM_PACKAGE_REMOTE_RUNNERS=OFF', result.stdout)


@unittest.skipUnless(PWSH and os.name == 'posix', 'PowerShell is not available')
class WindowsBuildScriptTests(ScriptFixture):
    def setUp(self):
        super().setUp()
        self.programs = self.root / 'Program Files (x86)'
        self.studio = self.programs / 'Microsoft Visual Studio/18/BuildTools'
        self.compiler = self.root / 'compiler'
        self.tool('cl.exe', folder=self.compiler)
        # STUB_STUDIO is "<stable or preview> <full, or bare without the C++ workload>" for the one installed edition.
        self.tool('vswhere.exe', '''#!/bin/sh
echo "vswhere $*" >> "$STUB_LOG"
set -- $STUB_STUDIO "$*"
case "$1 $3" in "preview "*-prerelease*|"stable "*) ;; *) echo "[]"; exit 0 ;; esac
case "$2 $3" in "ssms "*-requires*|"ssms "*.Product.*) echo "[]"; exit 0 ;; esac
case "$2 $3" in "bare "*-requires*) echo "[]"; exit 0 ;; esac
echo "[{\\"installationPath\\": \\"$STUB_STUDIO_PATH\\", \\"productId\\": \\"Microsoft.VisualStudio.Product.BuildTools\\", \\"displayName\\": \\"Visual Studio Build Tools 2026\\"}]"
''', self.programs / 'Microsoft Visual Studio/Installer')
        self.tool('vcvars64.bat', 'fixture', self.studio / 'VC/Auxiliary/Build')
        self.tool('cmd', '#!/bin/sh\necho "cmd $*" >> "$STUB_LOG"\necho "VisualStudioVersion=18.0"\necho "PATH=$STUB_COMPILER:$PATH"\n')
        self.tool('gh', '#!/bin/sh\necho "gh $*" >> "$STUB_LOG"\nexit "${STUB_GH:-0}"\n')
        self.tool('npm.cmd')

    def build(self, *arguments, answers='', **environment):
        environment = {'ProgramFiles(x86)': self.programs, 'COMSPEC': self.bin / 'cmd', 'STUB_COMPILER': self.compiler, 'STUB_STUDIO': 'stable full', 'STUB_STUDIO_PATH': self.studio, **environment}
        return self.start([PWSH, '-NoProfile', '-File', self.source / 'build.ps1', *arguments], answers, **environment)

    def archives(self, name, content):
        folder = self.root / name
        folder.mkdir()
        records = ''.join(f'{path}:{hashlib.sha256((self.source / path).read_bytes()).hexdigest()}\n' for path in ('CMakeLists.txt', 'src/common/a.cpp', 'src/remote/runner_protocol.h'))
        manifest = json.dumps({'sourceFingerprint': hashlib.sha256(records.encode()).hexdigest(), 'protocolVersion': 3})
        for target in ('linux-arm64', 'linux-x86_64', 'windows-x86_64'):
            with zipfile.ZipFile(folder / f'UAM-runner-{target}.zip', 'w') as archive:
                archive.writestr('uam-runner.exe' if target.startswith('windows') else 'uam-runner', content)
                archive.writestr('uam-runner.sha256', hashlib.sha256(content.encode()).hexdigest())
                archive.writestr('uam-runner.version', '5.3.0')
                archive.writestr('uam-runner.manifest.json', manifest)
        return folder

    def test_antigravity_can_be_left_out_and_full_helpers_are_never_packaged_with_it(self):
        # Verified helpers with every provider are already here from an earlier full build.
        full = self.archives('full', 'every provider')
        self.assertEqual(self.build('-Yes', '-RemoteRunnerArchiveDirectory', full, '-Offline').returncode, 0)
        for result in (self.build(answers='6\nb\n'), self.build('-Yes', '-Without', 'antigravity'), self.build('-Yes', '-Without', 'antigravity', '-RemoteRunnerArchiveDirectory', full)):
            self.assertEqual(result.returncode, 0, result.text)
            self.assertIn('contain every provider', result.stdout)
            self.assert_providers(self.configures(result)['Builds'], {'ANTIGRAVITY'})
            self.assertIn('-DUAM_PACKAGE_REMOTE_RUNNERS=OFF', self.configures(result)['Builds'])

    def test_supplied_helpers_for_a_restricted_build_replace_older_ones_and_stay_apart(self):
        full, first, second = (self.archives(name, name) for name in ('full', 'first', 'second'))
        builds = self.source / 'Builds'
        self.assertEqual(self.build('-Yes', '-RemoteRunnerArchiveDirectory', full, '-Offline').returncode, 0)
        for archives in (first, second):
            result = self.build('-Yes', '-Without', 'antigravity,gemini', '-RemoteRunnerArchiveDirectory', archives, '-Offline')
            self.assertEqual(result.returncode, 0, result.text)
            self.assertIn('-DUAM_PACKAGE_REMOTE_RUNNERS=ON', self.configures(result)['Builds'])
            self.assertIn('/Builds/remote-artifacts-restricted', self.configures(result)['Builds'])
            self.assertEqual((builds / 'remote-artifacts-restricted/linux-arm64/uam-runner').read_text(), archives.name)
        self.assertEqual((builds / 'remote-artifacts/linux-arm64/uam-runner').read_text(), 'full')

    def test_helpers_that_do_not_match_this_source_stop_the_build_and_say_what_to_do(self):
        archives = self.archives('stale', 'old')
        (self.source / 'src/common/a.cpp').write_text('// changed since\n')
        result = self.build('-Yes', '-RemoteRunnerArchiveDirectory', archives, '-Offline')
        self.assertEqual(result.returncode, 1)
        for text in ('source mismatch', '-SkipSshHelpers', '-RemoteRunnerArchiveDirectory FOLDER -Offline'):
            self.assertIn(text, result.stdout)
        self.assertEqual(self.configures(result), {})
        result = self.build('-Yes', '-SkipSshHelpers')
        self.assertEqual(result.returncode, 0, result.text)
        self.assertIn('-DUAM_PACKAGE_REMOTE_RUNNERS=OFF', self.configures(result)['Builds'])

    def test_visual_studio_is_found_in_build_tools_and_preview_editions(self):
        for studio in ('stable full', 'preview full'):
            result = self.build('-Yes', '-SkipSshHelpers', STUB_STUDIO=studio)
            self.assertEqual(result.returncode, 0, result.text)
            self.assertTrue(any(line.startswith('cmd') and f'"{self.studio}/VC/Auxiliary/Build/vcvars64.bat"' in line for line in result.log), result.log)
            self.assertTrue(all('.BuildTools' in line and '[17.0,' in line for line in result.log if line.startswith('vswhere')))

    def test_visual_studio_without_the_compiler_gets_the_command_that_adds_it(self):
        result = self.build('-Yes', '-SkipSshHelpers', STUB_STUDIO='stable bare')
        self.assertEqual(result.returncode, 1)
        self.assertIn(f'setup.exe" modify --installPath "{self.studio}" --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended', result.stdout)

    def test_every_missing_tool_is_listed_with_its_command_before_anything_changes(self):
        for name in ('cmake', 'node', 'npm.cmd', 'gh'):
            (self.bin / name).unlink()
        shutil.rmtree(self.programs)
        result = self.build('-Yes', CMAKE_GENERATOR='Ninja')
        self.assertEqual(result.returncode, 1)
        for package in ('Microsoft.VisualStudio.BuildTools --override "--wait --passive --add Microsoft.VisualStudio.Workload.VCTools --includeRecommended"', 'Kitware.CMake', 'OpenJS.NodeJS.LTS', 'Ninja-build.Ninja', 'GitHub.cli'):
            self.assertIn(f'winget install --exact --id {package}', result.stdout)
        self.assertIn('Nothing was built', result.stdout)
        self.assertEqual(result.log, [])
        self.assertFalse((self.source / 'Builds').exists())

    def test_a_product_that_cannot_take_the_compiler_is_not_offered_for_it(self):
        result = self.build('-Yes', '-SkipSshHelpers', STUB_STUDIO='stable ssms')
        self.assertIn('winget install --exact --id Microsoft.VisualStudio.BuildTools', result.stdout)
        self.assertNotIn('setup.exe', result.stdout)

    def test_a_folder_built_without_ssh_can_have_it_back(self):
        (self.source / 'Builds').mkdir()
        (self.source / 'Builds/CMakeCache.txt').write_text('UAM_ENABLE_SSH:BOOL=OFF\n')
        result = self.build('-RemoteRunnerArchiveDirectory', self.archives('full', 'full'), '-Offline', answers='s\nb\n')
        self.assertIn('-DUAM_ENABLE_SSH=ON', self.configures(result)['Builds'])

    def test_a_folder_that_remembers_its_own_ninja_needs_no_other(self):
        ninja = self.tool('ninja', folder=self.root / 'ide with space')
        (self.source / 'Builds').mkdir()
        (self.source / 'Builds/CMakeCache.txt').write_text(f'CMAKE_GENERATOR:INTERNAL=Ninja\nCMAKE_MAKE_PROGRAM:FILEPATH={ninja}\n')
        result = self.build('-Yes', '-SkipSshHelpers')
        self.assertEqual(result.returncode, 0, result.text)

    def test_downloading_helpers_needs_a_github_sign_in(self):
        result = self.build('-Yes', STUB_GH='1')
        self.assertEqual(result.returncode, 1)
        self.assertIn('gh auth login', result.stdout)
        self.assertEqual(self.configures(result), {})

    def test_a_cmake_that_does_not_know_visual_studio_uses_ninja_instead_of_nmake(self):
        old = {'STUB_CMAKE': '3.31.0', 'STUB_CMAKE_HELP': '* Visual Studio 17 2022          = Generates Visual Studio 2022 project files.'}
        self.assertIn('winget install --exact --id Ninja-build.Ninja', self.build('-Yes', '-SkipSshHelpers', **old).stdout)
        self.tool('ninja')
        result = self.build('-Yes', '-SkipSshHelpers', **old)
        self.assertEqual(result.returncode, 0, result.text)
        self.assertIn('-G Ninja Multi-Config', self.configures(result)['Builds'])
        # A build folder keeps the generator it already has.
        self.assertNotIn('-G', self.configures(self.build('-Yes', '-SkipSshHelpers', **old))['Builds'])

    def test_a_failed_first_configure_leaves_nothing_that_breaks_the_next_run(self):
        result = self.build('-Yes', '-SkipSshHelpers', STUB_CONFIGURE_FAILS='Builds')
        self.assertEqual(result.returncode, 1)
        self.assertIn('Nothing needs deleting', result.stdout)
        self.assert_first_configure_was_forgotten()
        self.assertEqual(self.build('-Yes', '-SkipSshHelpers').returncode, 0)
        self.assertEqual(self.build('-Yes', '-SkipSshHelpers', STUB_CONFIGURE_FAILS='Builds').returncode, 1)
        self.assertTrue((self.source / 'Builds/CMakeCache.txt').is_file())

    def test_help_and_wrong_options_change_nothing(self):
        for option in ('-Help', '--help'):
            result = self.build(option)
            self.assertEqual(result.returncode, 0)
            for name in ('Yes', 'Without', 'SkipSshHelpers', 'RemoteRunnerArchiveDirectory', 'Offline', 'Help'):
                self.assertRegex(result.stdout, rf'(?m)^  -{name}\b')
        for arguments, message in [(['-Without', 'gemni'], "Unknown provider 'gemni'"), (['-Without', 'gemini,codex,claude,opencode,copilot,antigravity'], 'At least one provider')]:
            result = self.build('-Yes', *arguments)
            self.assertEqual(result.returncode, 1)
            self.assertIn(message, result.stdout)
        result = self.build(answers='')
        self.assertEqual(result.returncode, 1)
        self.assertIn('-Yes', result.stdout)
        self.assertEqual(result.log, [])


MINGW = shutil.which('x86_64-w64-mingw32-g++')


@unittest.skipUnless(MINGW, 'needs MinGW-w64')
class WindowsHelperCompilerTests(unittest.TestCase):
    def test_shared_file_code_links_with_the_compiler_build_sh_uses(self):
        with tempfile.TemporaryDirectory() as temp:
            folder = Path(temp)
            for name, extra in (('one', ''), ('two', 'int main() {}\n')):
                (folder / f'{name}.cpp').write_text('#include "common/utils/io_utils.h"\n'
                    f'int {name}(std::string& text) {{ return static_cast<int>(uam::io::TryReadTextFileStatus("x", text)); }}\n{extra}')
            result = subprocess.run([MINGW, '-std=c++20', '-DNOMINMAX', '-w', f'-I{ROOT / "src"}', 'one.cpp', 'two.cpp', '-o', 'two.exe'],
                                    cwd=folder, capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stderr[-2000:])


if __name__ == '__main__':
    unittest.main()
