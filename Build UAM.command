#!/bin/sh
cd "$(dirname "$0")" || exit 1
# macOS has a python3 that only offers to install the command line tools, so try it instead of looking for it.
if python3 -c '' >/dev/null 2>&1; then
  exec python3 tools/build-configurator/configurator.py
fi
echo 'Python 3 is not installed, so the build menu opens here instead of in the browser.'
echo 'To use the browser page, run: xcode-select --install'
exec ./build.sh
