import importlib.util
from pathlib import Path
import tempfile
import unittest
from unittest.mock import Mock, patch

spec = importlib.util.spec_from_file_location('configurator', Path(__file__).with_name('configurator.py'))
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)


class BuildConfiguratorTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.source = Path(self.temp.name)
        (self.source / 'CMakeLists.txt').touch()
        (self.source / 'UI-V2').mkdir()
        (self.source / 'UI-V2/package-lock.json').touch()

    def test_selected_configuration_builds_only_selected_providers_and_features(self):
        config = module.configuration({'source': str(self.source), 'providers': ['CODEX'], 'features': ['SSH']})
        prepare = module.commands(*config)[1][0]
        self.assertIn('-DUAM_ENABLE_RUNTIME_CODEX_CLI=ON', prepare)
        self.assertIn('-DUAM_ENABLE_RUNTIME_GEMINI_CLI=OFF', prepare)
        self.assertIn('-DUAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI=OFF', prepare)
        self.assertIn('-DUAM_ENABLE_COMPUTER_USE=OFF', prepare)
        self.assertIn('-DUAM_ENABLE_SSH=ON', prepare)
        self.assertEqual(config[1], (self.source / 'Builds/configured').resolve())

    def test_antigravity_can_be_selected_without_enabling_other_providers(self):
        config = module.configuration({'source': str(self.source), 'providers': ['ANTIGRAVITY'], 'features': []})
        prepare = module.commands(*config)[1][0]
        self.assertIn('-DUAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI=ON', prepare)
        for provider in ('GEMINI', 'CODEX', 'CLAUDE', 'OPENCODE', 'COPILOT'):
            self.assertIn(f'-DUAM_ENABLE_RUNTIME_{provider}_CLI=OFF', prepare)

    def test_browser_provider_choices_match_backend(self):
        from html.parser import HTMLParser

        class ProviderInputs(HTMLParser):
            choices = set()

            def handle_starttag(self, tag, attrs):
                values = dict(attrs)
                if tag == 'input' and values.get('name') == 'providers':
                    self.choices.add(values.get('value'))

        parser = ProviderInputs()
        parser.feed(Path(module.__file__).with_name('index.html').read_text())
        self.assertEqual(parser.choices, set(module.PROVIDERS))
        self.assertIn('ANTIGRAVITY', parser.choices)

    def test_refuses_arbitrary_output_existing_builds_and_symlink_escape(self):
        for folder in [str(self.source.parent / 'outside'), 'Builds', '../outside']:
            with self.assertRaises(ValueError):
                module.configuration({'source': str(self.source), 'build': folder})
        live = self.source / 'Builds/live'
        live.mkdir(parents=True)
        (live / 'CMakeCache.txt').touch()
        with self.assertRaises(ValueError):
            module.configuration({'source': str(self.source), 'build': 'Builds/live'})
        (self.source / 'Builds/link').symlink_to(self.source.parent, target_is_directory=True)
        with self.assertRaises(ValueError):
            module.configuration({'source': str(self.source), 'build': 'Builds/link/output'})

    def test_rejects_empty_unknown_or_malformed_options(self):
        for options in [{'providers': []}, {'providers': ['UNKNOWN']}, {'features': ['SHELL_COMMAND']}, {'source': []}, {'providers': 'CODEX'}]:
            with self.assertRaises(ValueError):
                module.configuration({'source': str(self.source), **options})

    def test_missing_prerequisites_offer_recovery(self):
        with patch.object(module.shutil, 'which', return_value=None), patch.object(module.platform, 'system', return_value='Linux'):
            errors = module.prerequisites()
            self.assertTrue(any('Node.js' in error for error in errors))
            self.assertTrue(any('CMake' in error for error in errors))
            self.assertTrue(any('macOS and Windows' in error for error in errors))

    def test_old_tools_fail_preflight_with_specific_versions(self):
        from types import SimpleNamespace
        def version(argv, **_):
            return SimpleNamespace(returncode=0, stdout='v20.0.0' if argv[0] == 'node' else 'cmake version 3.23.3')
        with patch.object(module.shutil, 'which', return_value='/fixture/tool'), patch.object(module.platform, 'system', return_value='Linux'), patch.object(module.subprocess, 'run', side_effect=version):
            errors = module.prerequisites()
            self.assertTrue(any('20.19+' in error for error in errors))
            self.assertTrue(any('CMake 3.24' in error for error in errors))

    def test_build_failure_does_not_claim_artifact_or_launch(self):
        config = module.configuration({'source': str(self.source)})
        module.STATE.update(running=True, artifact='', output='')
        with patch.object(module, 'reserve_local_build_version', return_value='4.9.0-alpha-18'), patch.object(module.subprocess, 'Popen', side_effect=OSError('fixture unavailable')):
            module.build(config)
        self.assertFalse(module.STATE['running'])
        self.assertEqual(module.STATE['artifact'], '')
        self.assertIn('fixture unavailable', module.STATE['message'])

    def test_a_failed_first_configure_leaves_nothing_that_breaks_the_next_build(self):
        config = module.configuration({'source': str(self.source)})
        destination = config[1]
        subbuild = destination / '_deps/cef-subbuild'
        left_over = [destination / 'CMakeCache.txt', destination / 'CMakeFiles/rules', subbuild / 'CMakeCache.txt']

        def run(argv, **_):
            if '-S' in argv or any('"-S"' in part for part in argv):
                for path in left_over:
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.touch()
                return Mock(stdout=[], **{'wait.return_value': 1})
            return Mock(stdout=[], **{'wait.return_value': 0})

        with patch.object(module, 'reserve_local_build_version', return_value='4.9.0-alpha-18'), patch.object(module.subprocess, 'Popen', side_effect=run):
            module.build(config)
            self.assertIn('Preparing the build failed', module.STATE['message'])
            self.assertEqual([path for path in left_over if path.exists()], [])
            self.assertTrue(subbuild.is_dir())
            # A folder that was configured before keeps its settings.
            left_over[0].touch()
            module.build(config)
        self.assertTrue(all(path.exists() for path in left_over))

    def test_visual_studio_search_includes_build_tools_and_falls_back_to_preview(self):
        finder = self.source / 'Microsoft Visual Studio/Installer/vswhere.exe'
        finder.parent.mkdir(parents=True)
        finder.touch()
        queries = []

        def search(argv, **_):
            queries.append(argv)
            return Mock(stdout='C:/VS Preview\n' if '-prerelease' in argv else '')

        with patch.dict(module.os.environ, {'ProgramFiles(x86)': str(self.source)}), patch.object(module.subprocess, 'run', side_effect=search):
            self.assertEqual(module.visual_studio('installationPath'), 'C:/VS Preview')
        self.assertEqual(len(queries), 2)
        self.assertNotIn('-prerelease', queries[0])
        self.assertTrue(all(query[query.index('-products') + 1] == '*' for query in queries))
        self.assertTrue(all('[17.0,' in query for query in queries))

    def test_cmake_must_know_the_installed_visual_studio(self):
        listing = Mock(stdout='* Visual Studio 17 2022          = Generates Visual Studio 2022 project files.')
        with patch.object(module.subprocess, 'run', return_value=listing):
            for version, known in [('17.0', True), ('18.0', False)]:
                with patch.dict(module.os.environ, {'VisualStudioVersion': version}):
                    module.os.environ.pop('CMAKE_GENERATOR', None)
                    self.assertEqual(module.cmake_knows_visual_studio(), known)

    def test_build_reserves_once_and_passes_the_same_version_to_configuration(self):
        config = module.configuration({'source': str(self.source)})
        destination = config[1]
        artifact = module.artifact_path(destination)
        artifact.parent.mkdir(parents=True, exist_ok=True)
        artifact.touch()
        process = Mock(stdout=[], **{'wait.return_value': 0})
        module.STATE.update(running=True, artifact='', output='', version='')
        with patch.object(module, 'reserve_local_build_version', return_value='4.9.0-alpha-18') as reserve, patch.object(module.subprocess, 'Popen', return_value=process) as launch:
            module.build(config)
        reserve.assert_called_once_with(config[0])
        self.assertEqual(launch.call_count, 3)
        self.assertIn('-DUAM_LOCAL_BUILD_VERSION=4.9.0-alpha-18', launch.call_args_list[1].args[0])
        self.assertEqual(module.STATE['version'], '4.9.0-alpha-18')
        self.assertEqual(module.STATE['artifact'], str(artifact))
        self.assertIn('4.9.0-alpha-18', (destination / 'configurator-build.log').read_text())

    def test_version_reservation_failure_prevents_build_commands(self):
        config = module.configuration({'source': str(self.source)})
        module.STATE.update(running=True, artifact='', output='', version='')
        with patch.object(module, 'reserve_local_build_version', side_effect=RuntimeError('Invalid local version counter')), patch.object(module.subprocess, 'Popen') as launch:
            module.build(config)
        launch.assert_not_called()
        self.assertFalse(module.STATE['running'])
        self.assertEqual(module.STATE['artifact'], '')
        self.assertIn('Invalid local version counter', module.STATE['message'])

    def test_launch_uses_direct_artifact_and_its_own_data_folder(self):
        artifact = module.artifact_path(self.source / 'Builds/configured')
        data = self.source / 'Builds/configured/data'
        with patch.object(module.subprocess, 'Popen') as launch:
            module.launch_artifact(str(artifact), str(data))
        args, kwargs = launch.call_args
        self.assertEqual(kwargs['env']['UAM_DATA_DIR'], str(data))
        self.assertEqual(kwargs['cwd'], data.parent)
        self.assertNotEqual(args[0][0], 'open')
        self.assertTrue(args[0][0].endswith('universal_agent_manager') or args[0][0].endswith('universal_agent_manager.exe'))

    def test_origin_validation_rejects_foreign_websites_and_dns_rebinding(self):
        handler = object.__new__(module.Handler)
        handler.server = type('Server', (), {'server_port': 1234})()
        handler.headers = {'Host': '127.0.0.1:1234', 'Origin': 'https://attacker.example'}
        self.assertFalse(handler.trusted())
        handler.headers = {'Host': 'attacker.example:1234'}
        self.assertFalse(handler.trusted())
        handler.headers = {'Host': '127.0.0.1:1234', 'Origin': 'http://127.0.0.1:1234'}
        self.assertTrue(handler.trusted())


if __name__ == '__main__':
    unittest.main()
