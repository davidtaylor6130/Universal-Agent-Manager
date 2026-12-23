#!/usr/bin/env python3
"""Exercise project-memory persistence on the actual native runner, including Linux."""
import argparse
import os
import pathlib
import subprocess
import sys
import tempfile

from test_remote_runner_compatibility import Bridge


def verify(runner):
    runner = runner.resolve()
    protocol = int(subprocess.check_output([str(runner), "--protocol-version"], text=True))
    with tempfile.TemporaryDirectory(prefix="uam-runner-memory-") as temporary:
        root = pathlib.Path(temporary).resolve()
        workspace, other = root / "workspace", root / "other"
        workspace.mkdir()
        other.mkdir()
        bridge = Bridge([str(runner), "bridge-direct"])
        try:
            hello = bridge.request("hello", protocolVersion=protocol, nonce="memory-fixture")
            assert hello["capabilities"]["projectMemory"]
            entry = bridge.request("memory.create", workspace=str(workspace), draft=dict(
                category="Lessons/User_Lessons", title="Private runner fixture",
                memory="Remember synthetic cedar", evidence="Synthetic fixture",
                confidence="high", sourceChatId="qa"))["result"]["entry"]
            entries = bridge.request("memory.list", workspace=str(workspace))["result"]["entries"]
            assert len(entries) == 1 and entries[0]["id"] == entry["id"]
            recall = bridge.request("context.memory", workspace=str(workspace), budget=512)["result"]["text"]
            assert "Remember synthetic cedar" in recall
            assert bridge.request("memory.list", workspace=str(other))["result"]["entries"] == []
            try:
                bridge.request("memory.delete", workspace=str(workspace), entryId="../outside.md")
            except RuntimeError:
                pass
            else:
                raise AssertionError("Memory deletion accepted a path outside its workspace")
            bridge.request("memory.delete", workspace=str(workspace), entryId=entry["id"])
            assert bridge.request("memory.list", workspace=str(workspace))["result"]["entries"] == []

            # One stray byte in a saved memory, or in its file name, costs neither the list nor the helper.
            category = other / ".UAM" / "Lessons" / "User_Lessons"
            category.mkdir(parents=True)
            text = b"# Caf\xe9 title\n\nCategory: Lessons/User_Lessons\nConfidence: high\n\n## Memory\n\n%s\n\n## Evidence\n\nFixture\n"
            (category / "latin.md").write_bytes(text % b"Order a caf\xe9 now")
            entries = bridge.request("memory.list", workspace=str(other))["result"]["entries"]
            assert [(entry["id"], entry["title"], entry["preview"]) for entry in entries] == [
                ("Lessons/User_Lessons/latin.md", "Caf\ufffd title", "Order a caf\ufffd now")], entries
            (category / "plain.md").write_bytes(text.replace(b"\xe9", b"e") % b"Readable name")
            recall = bridge.request("context.memory", workspace=str(other), budget=4096)["result"]["text"]
            assert "Order a caf\ufffd now" in recall and "Readable name" in recall, recall
            (category / "latin.md").unlink()
            if sys.platform == "linux":  # Only Linux file systems accept a name that is not text.
                with open(os.fsencode(category) + b"/caf\xe9.md", "wb") as file:
                    file.write(text.replace(b"\xe9", b"e") % b"Unreadable name")
            entries = bridge.request("memory.list", workspace=str(other))["result"]["entries"]
            assert [entry["preview"] for entry in entries] == ["Readable name"], entries
            recall = bridge.request("context.memory", workspace=str(other), budget=4096, detailReferences=True)["result"]["text"]
            assert "Readable name [details: " in recall and "Unreadable" not in recall, recall
            for index in range(199):  # A name nothing can show does not use up the limit of 200.
                (category / f"more-{index}.md").write_bytes(text.replace(b"\xe9", b"e") % b"More")
            assert len(bridge.request("memory.list", workspace=str(other))["result"]["entries"]) == 200
        finally:
            bridge.close()
        assert bridge.process.returncode == 0
    print("PASS: native runner memory persistence, recall, deletion, workspace isolation, unreadable text and path validation")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--runner", required=True, type=pathlib.Path)
    verify(parser.parse_args().runner)
