"""The CMake check scripts reject what they promise to reject, with whichever supported CMake runs them."""
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CMAKE = sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith('-') else shutil.which('cmake')


class CMakeCheckScriptTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.temp = Path(temp.name)

    def run_script(self, script, source_root):
        return subprocess.run([CMAKE, f'-DSOURCE_ROOT={source_root}', '-P', str(ROOT / 'cmake' / script)],
                              cwd=self.temp, capture_output=True, text=True)

    def check_source(self, relative, text):
        tree = Path(tempfile.mkdtemp(dir=self.temp))
        path = tree / relative
        path.parent.mkdir(parents=True)
        path.write_bytes(text.encode())
        result = self.run_script('check_platform_ifdefs.cmake', tree)
        if result.returncode:
            self.assertIn('Violations:', result.stderr)
            self.assertIn(relative, result.stderr)
        return result.returncode == 0

    def test_platform_guard_rejects_every_spelling(self):
        for directive in ['#ifdef _WIN32', '#ifndef _WIN32', '#ifdef __APPLE__', '#if defined(_WIN32)', '#if !defined(_WIN32)',
                          '#if defined _WIN32', '#if _WIN32', '#  if defined(__APPLE__)', '\t#if defined(X) && defined(__APPLE__)',
                          '#if defined(X)\n#elif defined(__APPLE__)', '#if defined(X)\n#elifdef _WIN32',
                          '#if defined(X) || \\\n    defined(_WIN32)']:
            for ending in ('\n', '\r\n'):
                with self.subTest(directive=directive, ending=ending):
                    body = f'{directive}\nint value;\n#endif\n'
                    self.assertFalse(self.check_source('src/app/example.cpp', body.replace('\n', ending)))
                    self.assertFalse(self.check_source('src/app/example.h', ('int first;\n' + body).replace('\n', ending)))

    def test_platform_guard_accepts_other_code_and_platform_folders(self):
        for text in ['int value;\n', '#if defined(UAM_FEATURE)\n#endif // not _WIN32\n', '// #if defined(_WIN32) belongs in src/common/platform\n',
                     'const char* text = "_WIN32";\n']:
            with self.subTest(text=text):
                self.assertTrue(self.check_source('src/app/example.cpp', text))
        self.assertTrue(self.check_source('src/common/platform/example.cpp', '#if defined(_WIN32)\n#endif\n'))

    def test_platform_guard_passes_on_this_source_tree(self):
        result = self.run_script('check_platform_ifdefs.cmake', ROOT)
        self.assertEqual(result.returncode, 0, result.stderr)
        listed = [line for line in (ROOT / 'cmake/platform_ifdef_baseline.txt').read_text().splitlines() if not line.startswith('#')]
        self.assertEqual(listed, sorted(set(listed)))

    def test_remote_runner_validation_passes_on_every_supported_cmake(self):
        result = self.run_script('check_remote_runner_validation.cmake', ROOT)
        self.assertEqual(result.returncode, 0, result.stderr)
        # CMake 3.x without a policy version reads the quoted names in this script as variables, while CMake 4 never
        # does, so a newer CMake alone would not notice the line missing.
        script = (ROOT / 'cmake/check_remote_runner_validation.cmake').read_text()
        self.assertRegex(re.sub(r'(?m)^\s*#.*\n', '', script), r'\Acmake_minimum_required\(VERSION 3\.\d+\)')


if __name__ == '__main__':
    if not CMAKE:
        sys.exit('CMake is required.')
    unittest.main()
