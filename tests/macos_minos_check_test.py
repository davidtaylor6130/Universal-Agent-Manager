"""The shipped-bundle macOS minimum check accepts 13.0 binaries and rejects newer ones (#921).

Builds two one-line programs with the C compiler; no UAM code is compiled.
"""
import argparse
import plistlib
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
CHECK = ROOT / 'scripts' / 'check_macos_minos.py'
COMPILER = 'cc'


class MacosMinosCheckTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.bundle = Path(self.temp.name) / 'Sample.app'
        (self.bundle / 'Contents' / 'MacOS').mkdir(parents=True)
        with open(self.bundle / 'Contents' / 'Info.plist', 'wb') as handle:
            plistlib.dump({'LSMinimumSystemVersion': '13.0'}, handle)
        self.source = Path(self.temp.name) / 'main.c'
        self.source.write_text('int main(void) { return 0; }\n')

    def tearDown(self):
        self.temp.cleanup()

    def compile(self, relative, minimum):
        output = self.bundle / relative
        output.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run([COMPILER, f'-mmacosx-version-min={minimum}', '-o', str(output), str(self.source)], check=True)

    def check(self):
        return subprocess.run([sys.executable, str(CHECK), str(self.bundle)], capture_output=True, text=True)

    def test_accepts_binaries_at_the_declared_minimum(self):
        self.compile('Contents/MacOS/Sample', '13.0')
        self.compile('Contents/Frameworks/Sample Helper.app/Contents/MacOS/Sample Helper', '12.0')
        result = self.check()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('2 Mach-O file(s)', result.stdout)

    def test_rejects_a_nested_binary_above_the_declared_minimum(self):
        self.compile('Contents/MacOS/Sample', '13.0')
        self.compile('Contents/Resources/remote/uam-runner', '14.0')
        result = self.check()
        self.assertEqual(result.returncode, 1)
        self.assertIn('uam-runner', result.stderr)
        self.assertIn('minos 14.0 is above 13.0', result.stderr)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--compiler', default='cc')
    options, remaining = parser.parse_known_args()
    COMPILER = options.compiler
    unittest.main(argv=[sys.argv[0], *remaining])
