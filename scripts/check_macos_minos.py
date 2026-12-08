#!/usr/bin/env python3
"""Fail when any Mach-O file in a macOS bundle needs a newer macOS than the bundle declares (#921).

Usage: check_macos_minos.py <bundle-or-directory> [--max 13.0]

Without --max the limit is LSMinimumSystemVersion from <bundle>/Contents/Info.plist. Every architecture slice of
every Mach-O file (app, CEF helpers, frameworks, runner, bundled tools) is read with `vtool -show-build`; a slice whose
LC_BUILD_VERSION minos (or LC_VERSION_MIN_MACOSX version) is above the limit, or that has neither, fails the check.
"""
import argparse
import plistlib
import re
import struct
import subprocess
import sys
from pathlib import Path

THIN_MAGICS = {0xFEEDFACE, 0xFEEDFACF, 0xCEFAEDFE, 0xCFFAEDFE}
FAT_MAGICS = {0xCAFEBABE, 0xCAFEBABF}


def is_macho(path):
    try:
        with open(path, 'rb') as handle:
            header = handle.read(8)
    except OSError:
        return False
    if len(header) < 8:
        return False
    magic = struct.unpack('>I', header[:4])[0]
    if magic in THIN_MAGICS:
        return True
    # Java class files share 0xCAFEBABE; their next word is a class-file version, far above any slice count.
    return magic in FAT_MAGICS and 0 < struct.unpack('>I', header[4:])[0] < 32


def version_tuple(text):
    return tuple(int(part) for part in text.split('.'))


def slice_minimums(path):
    """Returns {architecture: minimum macOS version or None} for every slice of a Mach-O file."""
    # otool -arch all falls back to otool-classic, which reads "Helper (GPU)" as an archive member; vtool does not.
    output = subprocess.run(['xcrun', 'vtool', '-show-build', str(path)], capture_output=True, text=True, check=True).stdout
    minimums = {}
    architecture = 'default'
    command = None
    for line in output.splitlines():
        stripped = line.strip()
        header = re.match(r'^.*\(architecture (\S+)\):$', line)
        if header:
            architecture = header.group(1)
            minimums.setdefault(architecture, None)
            continue
        minimums.setdefault(architecture, None)
        if stripped.startswith('cmd '):
            command = stripped.split()[1]
        elif command == 'LC_BUILD_VERSION' and stripped.startswith('minos '):
            minimums[architecture] = stripped.split()[1]
        elif command == 'LC_VERSION_MIN_MACOSX' and stripped.startswith('version '):
            minimums[architecture] = stripped.split()[1]
    return minimums


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('root', type=Path)
    parser.add_argument('--max', dest='maximum')
    options = parser.parse_args()
    maximum = options.maximum
    if maximum is None:
        with open(options.root / 'Contents' / 'Info.plist', 'rb') as handle:
            maximum = plistlib.load(handle)['LSMinimumSystemVersion']
    limit = version_tuple(maximum)
    checked = 0
    failures = []
    for path in sorted(options.root.rglob('*')):
        if path.is_symlink() or not path.is_file() or not is_macho(path):
            continue
        checked += 1
        for architecture, minimum in slice_minimums(path).items():
            if minimum is None:
                failures.append(f'{path} ({architecture}): no macOS minimum version load command')
            elif version_tuple(minimum) > limit:
                failures.append(f'{path} ({architecture}): minos {minimum} is above {maximum}')
    if checked == 0:
        print(f'No Mach-O files found under {options.root}.', file=sys.stderr)
        return 1
    for failure in failures:
        print(failure, file=sys.stderr)
    if failures:
        print(f'{len(failures)} Mach-O slice(s) need a newer macOS than {maximum}.', file=sys.stderr)
        return 1
    print(f'{checked} Mach-O file(s) under {options.root} run on macOS {maximum}.')
    return 0


if __name__ == '__main__':
    sys.exit(main())
