#!/usr/bin/env python3
"""Exercise the native Linux runner's start-at-login setting against a stand-in systemctl."""
import argparse
import os
import pathlib
import shutil
import subprocess
import tempfile

from test_remote_runner_compatibility import Bridge

# Answers like systemd 249 and 252: a missing unit is only an error message.
SYSTEMCTL = r"""#!/bin/sh
echo "$*" >> "$UAM_FIXTURE/calls"
if test "$1" != --user; then echo "unexpected scope" >&2; exit 64; fi
if test -f "$UAM_FIXTURE/no-session"; then echo "Failed to connect to bus: No medium found" >&2; exit 1; fi
shift
for unit in "$@"; do :; done
file="$HOME/.config/systemd/user/$unit"
case "$1" in
daemon-reload) ;;
enable) test -f "$file" && touch "$UAM_FIXTURE/enabled" ;;
disable) rm -f "$UAM_FIXTURE/enabled" ;;
show) echo "$file" ;;
is-enabled)
  if ! test -f "$file"; then echo "Failed to get unit file state for $unit: No such file or directory" >&2; exit 1; fi
  if test -f "$UAM_FIXTURE/enabled"; then test "$2" = --quiet || echo enabled; exit 0; fi
  test "$2" = --quiet || echo disabled
  exit 1 ;;
*) exit 64 ;;
esac
"""


def refused(bridge, kind, **fields):
    try:
        bridge.request(kind, **fields)
    except RuntimeError as error:
        return str(error)
    raise AssertionError(f"{kind} succeeded without a user session")


def verify(runner):
    protocol = int(subprocess.check_output([str(runner.resolve()), "--protocol-version"], text=True))
    with tempfile.TemporaryDirectory(prefix="uam-runner-startup-") as temporary:
        root = pathlib.Path(temporary).resolve()
        home = root / "home"
        fixture = root / "fixture"
        tools = root / "tools"
        installed = home / ".local/share/uam/1.2.3/uam-runner"
        for directory in (home, fixture, tools, installed.parent):
            directory.mkdir(parents=True)
        shutil.copy2(runner, installed)
        (tools / "systemctl").write_text(SYSTEMCTL)
        (tools / "systemctl").chmod(0o700)
        environment = os.environ | {"HOME": str(home), "UAM_FIXTURE": str(fixture), "PATH": f"{tools}:/usr/bin:/bin"}
        units = home / ".config/systemd/user"
        saved = dict(os.environ)
        os.environ.update(environment)  # Bridge starts the helper with this process's environment.
        try:
            bridge = Bridge([str(installed), "bridge-direct"])
            try:
                bridge.request("hello", protocolVersion=protocol, nonce="startup-fixture")
                off = {"enabled": False, "status": "disabled"}
                on = {"enabled": True, "status": "enabled"}
                assert bridge.request("startup.observe")["result"] == off, "A host without an entry is not a failure"
                for _ in range(2):
                    assert bridge.request("startup.configure", enabled=True)["result"] == on
                assert bridge.request("startup.observe")["result"] == on
                (unit,) = units.iterdir()
                assert f'ExecStart="{installed}" start --socket ' in unit.read_text()

                (fixture / "no-session").touch()
                for reason in (refused(bridge, "startup.observe"), refused(bridge, "startup.configure", enabled=False)):
                    assert "No medium found" in reason, reason
                assert unit.exists(), "A refused change removed the entry"
                (fixture / "no-session").unlink()

                assert bridge.request("startup.configure", enabled=False)["result"] == off
                assert not unit.exists() and not (fixture / "enabled").exists()

                (tools / "systemctl").unlink()
                if not shutil.which("systemctl", path="/usr/bin:/bin"):
                    refused(bridge, "startup.configure", enabled=True)
                    assert not unit.exists(), "A host without systemd kept a login entry"
            finally:
                bridge.close()
            assert bridge.process.returncode == 0
        finally:
            os.environ.clear()
            os.environ.update(saved)
    print("PASS: native runner start at login is enabled, observed, refused without a user session and disabled")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", required=True, type=pathlib.Path)
    verify(parser.parse_args().runner)
