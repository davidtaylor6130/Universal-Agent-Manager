#!/usr/bin/env python3
"""Compile the real Computer Use companion against a pretend desktop and drive it the way a provider does."""

from __future__ import annotations

import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time


ROOT = pathlib.Path(__file__).resolve().parents[1]
JSON_INCLUDE = os.environ.get("UAM_NLOHMANN_INCLUDE") or next((ROOT / "Builds").glob("*/_deps/nlohmann_json-src/include"), None)

# One window of one application. Files beside the profile say what the pretend desktop does next.
DESKTOP = r'''#include "app/data_folder_transition.h"
#include "common/config/settings_store.h"
#include "common/paths/app_paths.h"
#include "computer_use/computer_use_mcp_server.h"
#include "computer_use/computer_use_platform.h"
#if defined(__APPLE__)
#include "computer_use/computer_use_install_macos.h"
#include "computer_use/computer_use_launch_macos.h"
#include "computer_use/computer_use_mcp_config.h"
#endif

#include <cstdlib>
#include <filesystem>
#include <fstream>

static std::filesystem::path Desktop() { return std::filesystem::path(std::getenv("UAM_DATA_DIR")) / "desktop"; }
static bool Has(const char* name) { return std::filesystem::exists(Desktop() / name); }
static void Log(const std::string& text) { std::ofstream(Desktop() / "log", std::ios::app) << text << '\n'; }

SettingsLoadResult SettingsStore::Load(const std::filesystem::path&, AppSettings& settings)
{
    settings.computer_use_globally_enabled = !Has("disabled");
    SettingsLoadResult result;
    result.loaded = true;
    return result;
}
std::filesystem::path AppPaths::SettingsFilePath(const std::filesystem::path& root) { return root / "settings.txt"; }
std::filesystem::path AppPaths::DefaultDataRootPath() { return {}; }

namespace uam
{
    bool DataFolderTransition::ProbeStartupRoot(const std::filesystem::path&, const std::optional<std::filesystem::path>&, std::filesystem::path&, std::string&, const std::function<void(const std::filesystem::path&)>&) { return false; }
    bool DataFolderTransition::CheckExternalSourceFence(const std::filesystem::path&, std::string&, bool, const std::function<void(const std::filesystem::path&)>&) { return true; }
}

namespace uam::computer_use
{
    bool IsPortableMcpChatId(std::string_view) { return true; }
    std::vector<Target> ListTargets(std::string*)
    {
        if (!Has("window")) return {};
        Target target;
        target.kind = "window";
        target.id = 42;
        target.process_id = 7;
        target.title = "Notes";
        target.width = target.height = 100;
        return {target};
    }
    std::optional<ApplicationIdentity> ResolveApplication(std::string_view, std::string*) { return std::nullopt; }
    bool LaunchApplication(const ApplicationIdentity&, std::string*) { return false; }
    Capture CaptureTarget(const std::string&, std::uint64_t, int, int)
    {
        Capture capture;
        capture.ok = Has("window");
        capture.png = "frame";
        capture.width = capture.height = 100;
        capture.desktop_width = capture.desktop_height = 100;
        capture.target_kind = "window";
        capture.target_id = 42;
        capture.process_id = 7;
        return capture;
    }
    bool AcquireControllerLock(std::string*) { return true; }
    void ReleaseControllerLock() {}
    bool EnsureCapturePermission(std::string* error)
    {
        if (!Has("no-permission")) return true;
        *error = "macOS denied Screen Recording.";
        return false;
    }
    bool EnsureActionPermission(std::string*) { return true; }
    bool RequestCapturePermission(std::string*) { return true; }
    bool RequestActionPermission(std::string*) { return true; }
    ApplicationIdentity ApplicationIdentityForTarget(const std::string&, std::uint64_t, std::uint64_t) { return {"com.example.notes", "Notes"}; }
    void ConfigureVirtualCursorIdentity(const std::string&, const std::string&) {}
    void HideVirtualCursor() { Log("hide"); }
    bool OpenPermissionSettings(const std::string&, std::string*) { return false; }
    bool ExecuteAction(const Action& action, const Capture&, const std::function<bool()>&, std::string*, bool*)
    {
        Log("execute " + action.kind);
        return true;
    }
    int RunWithUi(const std::function<int()>& work) { return work(); }
#if defined(__APPLE__)
    bool IsComputerUseInstallInvocation(const std::vector<std::string>&) { return false; }
    int RunComputerUseInstall() { return 1; }
    int RunIndependentComputerUse(const std::vector<std::string>&) { return 1; }
    bool AttachIndependentComputerUseSocket(const std::vector<std::string>&, std::string*) { return false; }
    std::string McpExecutablePath() { return {}; }
#endif
}

int main(int argc, char** argv)
{
    return uam::computer_use::RunMcpServer(std::vector<std::string>(argv, argv + argc));
}
'''


class Companion:
    """One companion process for one chat, with the files UAM would write for it."""

    def __init__(self, binary: pathlib.Path, root: pathlib.Path) -> None:
        self.session = root / "computer-use" / "chat"
        self.desktop = root / "desktop"
        self.session.mkdir(parents=True)
        self.desktop.mkdir()
        self.set_desktop("window", True)
        (self.session / "task.json").write_text(json.dumps({"id": "task", "prompt": "Write in Notes"}))
        self.arm()
        self.process = subprocess.Popen([str(binary), "--chat-id", "chat"], stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env={**os.environ, "UAM_DATA_DIR": str(root)})

    def set_desktop(self, name: str, present: bool) -> None:
        (self.desktop / name).touch() if present else (self.desktop / name).unlink(missing_ok=True)

    def arm(self) -> None:
        self.write_control({"state": "armed", "approvedApplications": ["com.example.notes"]})

    def write_control(self, control: dict) -> None:
        temporary = self.session / "control.tmp"
        temporary.write_text(json.dumps(control))
        temporary.replace(self.session / "control.json")

    def control(self) -> dict:
        return json.loads((self.session / "control.json").read_text())

    def log(self) -> list[str]:
        path = self.desktop / "log"
        return path.read_text().splitlines() if path.exists() else []

    def send(self, tool: str, arguments: dict) -> None:
        self.process.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "tools/call", "params": {"name": tool, "arguments": arguments}}) + "\n")
        self.process.stdin.flush()

    def answer(self) -> dict:
        return json.loads(self.process.stdout.readline())["result"]

    def call(self, tool: str, **arguments: object) -> tuple[bool, str, str]:
        """Returns whether the call succeeded, the text the agent reads and the current frame id."""
        self.send(tool, arguments)
        return self.read()

    def read(self) -> tuple[bool, str, str]:
        result = self.answer()
        return not result["isError"], result["content"][0]["text"], result["structuredContent"].get("frameId", "")

    def wait_for_hide(self, message: str, seconds: float = 10) -> None:
        deadline = time.monotonic() + seconds
        while self.log()[-1] != "hide":
            check(time.monotonic() < deadline, message)
            time.sleep(0.05)

    def close(self) -> None:
        if self.process.returncode is not None:
            return
        self.process.stdin.close()
        self.process.wait(timeout=10)
        self.process.stdout.close()


def check(condition: bool, message: str) -> None:
    if not condition:
        raise SystemExit(message)


def says_who_ended_it(text: str, reason: str) -> bool:
    return reason in text and "must turn it on again" in text and "by the user" not in text and "Retry computer_observe" not in text


def ended_control_names_its_real_reason(companion: Companion) -> None:
    ok, _, frame = companion.call("computer_observe", target="Notes")
    check(ok and companion.control()["state"] == "running", "an allowed window must be observed")
    companion.set_desktop("window", False)
    closed = "The approved window closed or now belongs to another application."
    ok, text, _ = companion.call("computer_observe")
    check(not ok and says_who_ended_it(text, closed), "a closed window must say why control ended and how it continues: " + text)
    check(companion.control() == {"state": "stopped", "reason": closed}, "the reason must be saved beside the stopped state")
    for tool, arguments in (("computer_observe", {"target": "Notes"}), ("computer_observe", {}), ("computer_action", {"action": "wait", "frameId": frame})):
        ok, text, _ = companion.call(tool, **arguments)
        check(not ok and says_who_ended_it(text, closed), "a later call must repeat the real reason: " + text)

    # The window also closes while nobody looks: after a wait, or before the agent names the application again.
    for name, wait in (("", True), ("Notes", False)):
        companion.set_desktop("window", True)
        companion.arm()
        _, _, frame = companion.call("computer_observe", target="Notes")
        if wait:
            companion.call("computer_action", action="wait", durationMs=0, frameId=frame)
        companion.set_desktop("window", False)
        ok, text, _ = companion.call("computer_observe", target=name)
        check(not ok and says_who_ended_it(text, closed) and companion.control()["state"] == "stopped", "a window closed between calls must end control: " + text)

    companion.set_desktop("window", True)
    companion.arm()
    check(companion.call("computer_observe", target="Notes")[0], "turning Computer Use on again must let the same task continue")

    companion.arm()
    companion.set_desktop("no-permission", True)
    for _ in range(2):
        ok, text, _ = companion.call("computer_observe", target="Notes")
        check(not ok and says_who_ended_it(text, "macOS denied Screen Recording."), "a missing permission must stay the stated reason: " + text)
    companion.set_desktop("no-permission", False)

    companion.write_control({"state": "stopped"})
    ok, text, _ = companion.call("computer_observe", target="Notes")
    check(not ok and says_who_ended_it(text, "Computer Use is off for this chat."), "a stop without a reason must not guess who did it: " + text)
    companion.arm()
    companion.set_desktop("disabled", True)
    ok, text, _ = companion.call("computer_observe", target="Notes")
    check(not ok and "turned off in UAM's Computer Use settings" in text, "the global setting must be named: " + text)
    companion.set_desktop("disabled", False)


def pausing_waits_for_the_user(companion: Companion) -> None:
    _, _, frame = companion.call("computer_observe", target="Notes")
    companion.write_control({**companion.control(), "state": "paused"})
    ok, text, _ = companion.call("computer_action", action="click", x=5, y=5, frameId=frame)
    check(not ok and "paused" in text and "Call computer_observe" in text and companion.log() == [], "a paused action must send no input and say how to wait: " + text)
    companion.send("computer_observe", {})
    time.sleep(0.6)
    companion.write_control({**companion.control(), "state": "running"})
    ok, text, resumed = companion.read()
    check(ok and resumed != frame, "observing must wait and continue with a new frame once resumed: " + text)
    ok, text, _ = companion.call("computer_action", action="click", x=5, y=5, frameId=resumed)
    check(ok and companion.log() == ["execute click"], "a resumed task must act again: " + text)

    # A pause and resume between two calls still makes the old screenshot unusable.
    companion.write_control({**companion.control(), "pauseCount": 1})
    ok, text, _ = companion.call("computer_action", action="click", x=5, y=5, frameId=str(int(resumed) + 1))
    check(not ok and "paused" in text and companion.log() == ["execute click"], "a screenshot from before a pause must not be acted on: " + text)
    _, _, frame = companion.call("computer_observe")
    ok, text, _ = companion.call("computer_action", action="click", x=5, y=5, frameId=frame)
    check(ok and companion.log()[-1] == "execute click", "a new screenshot after the pause must work: " + text)

    companion.write_control({**companion.control(), "state": "paused"})
    companion.send("computer_observe", {})
    time.sleep(0.6)
    companion.set_desktop("window", False)
    companion.write_control({**companion.control(), "state": "running"})
    ok, text, _ = companion.read()
    check(not ok and says_who_ended_it(text, "The approved window closed or now belongs to another application."), "a window closed during a pause must end control: " + text)
    companion.set_desktop("window", True)

    # Before any window is selected, and ending the wait by turning Computer Use off.
    companion.write_control({"state": "paused", "approvedApplications": ["com.example.notes"]})
    companion.send("computer_observe", {"target": "Notes"})
    time.sleep(0.6)
    companion.write_control({"state": "stopped"})
    ok, text, _ = companion.read()
    check(not ok and says_who_ended_it(text, "Computer Use is off for this chat."), "turning it off must end the wait: " + text)


def every_sent_action_is_listed(companion: Companion) -> None:
    _, _, frame = companion.call("computer_observe", target="Notes")
    companion.send("computer_action", {"action": "click", "x": 5, "y": 5, "frameId": frame})
    while companion.log() == []:
        time.sleep(0.005)
    companion.write_control({**companion.control(), "state": "paused"})
    ok, text, _ = companion.read()
    entries = [json.loads(line) for line in (companion.session / "history.jsonl").read_text().splitlines()]
    check("The action completed." in text and "Call computer_observe" in text, "an action followed by a pause must say that it ran and how to wait: " + text)
    check([entry["action"] for entry in entries].count("click") == 1, "input sent just before a pause must be in the history: " + text)


def cursor_leaves_the_screen(companion: Companion) -> None:
    def act() -> None:
        _, _, frame = companion.call("computer_observe", target="Notes")
        ok, text, _ = companion.call("computer_action", action="click", x=5, y=5, frameId=frame)
        check(ok and companion.log()[-1] == "execute click", "the action must run and leave its cursor shown: " + text)

    act()
    companion.write_control({**companion.control(), "state": "paused"})
    companion.wait_for_hide("pausing must hide the cursor without another tool call", 3)
    companion.write_control({**companion.control(), "state": "running"})
    act()
    companion.set_desktop("window", False)
    companion.call("computer_observe")
    check(companion.log()[-1] == "hide", "a closed window must hide the cursor")
    companion.set_desktop("window", True)
    companion.arm()
    act()
    companion.wait_for_hide("the cursor must leave shortly after the last action")
    act()
    companion.close()
    check(companion.log()[-1] == "hide", "the end of the task must hide the cursor")


CHECKS = (ended_control_names_its_real_reason, pausing_waits_for_the_user, every_sent_action_is_listed, cursor_leaves_the_screen)


def build(directory: pathlib.Path, compiler: str) -> pathlib.Path:
    features = (ROOT / "src/common/config/build_features.h").read_text()
    flags = [f"-D{name}=1" for name in sorted(set(re.findall(r"\bUAM_ENABLE_[A-Z_]+\b", features)) - {"UAM_ENABLE_RUNTIME_"})]
    (directory / "desktop.cpp").write_text(DESKTOP)
    objects = []
    builds = []
    for source in (ROOT / "src/computer_use/computer_use_mcp_server.cpp", directory / "desktop.cpp"):
        objects.append(str(directory / (source.stem + ".o")))
        builds.append(subprocess.Popen([compiler, "-std=c++20", *flags, "-I", str(ROOT / "src"), "-I", str(JSON_INCLUDE), "-c", str(source), "-o", objects[-1]]))
    if any([build.wait() for build in builds]):
        raise SystemExit("the companion did not compile")
    binary = directory / "companion"
    subprocess.run([compiler, *objects, "-pthread", "-o", str(binary)], check=True)
    return binary


def main() -> int:
    compiler = shutil.which("clang++") or shutil.which("c++")
    if compiler is None or JSON_INCLUDE is None:
        print("compiler or nlohmann/json.hpp unavailable", file=sys.stderr)
        return 2
    with tempfile.TemporaryDirectory(prefix="uam-companion-") as name:
        directory = pathlib.Path(name)
        binary = build(directory, compiler)
        for index, run in enumerate(CHECKS):
            companion = Companion(binary, directory / str(index))
            try:
                run(companion)
            finally:
                companion.close()
    print("Computer Use companion checks passed")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
