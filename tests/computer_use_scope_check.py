#!/usr/bin/env python3
"""Compile and exercise the production computer-use application-scope checks."""

from __future__ import annotations

import os
import pathlib
import shutil
import subprocess
import sys
import tempfile


ROOT = pathlib.Path(__file__).resolve().parents[1]
SOURCE = ROOT / "src/computer_use/computer_use_mcp_server.cpp"
JSON_INCLUDE = os.environ.get("UAM_NLOHMANN_INCLUDE") or next((ROOT / "Builds").glob("*/_deps/nlohmann_json-src/include"), None)


def extract(source: str, start_marker: str, end_marker: str) -> str:
    start = source.index(start_marker)
    end = source.index(end_marker, start)
    return source[start:end].rstrip()


HARNESS = r'''#include <nlohmann/json.hpp>

#include <filesystem>
#include <algorithm>
#include <chrono>
#include <functional>
#include <thread>
#include <vector>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace uam::computer_use {
struct ApplicationIdentity { std::string id; std::string title; };
struct Target { std::string kind; std::uint64_t id; std::uint64_t process_id; };
struct ComputerUseApplicationRule { std::string identity_kind; std::string identity; };
struct AppSettings { bool computer_use_globally_enabled = true; bool computer_use_allowlist_enabled = false; std::vector<ComputerUseApplicationRule> computer_use_allowed_applications; };
}

namespace test_state {
std::string task;
std::string control;
std::string request;
std::string history;
std::function<void()> while_waiting;
uam::computer_use::AppSettings settings;
bool policy_readable = true;
}

namespace uam::io {
bool TryReadTextFile(const std::filesystem::path& path, std::string& output, std::size_t)
{
    const std::string name = path.filename().string();
    if (name == "task.json") output = test_state::task;
    else if (name == "control.json") output = test_state::control;
    else if (name == "approval.json") output = test_state::request;
    else return false;
    return !output.empty();
}
bool AtomicWriteFile(const std::filesystem::path&, std::string_view text) { test_state::request = text; return true; }
}

namespace uam::paths {
bool PathExistsNoThrow(const std::filesystem::path&) { return !test_state::request.empty(); }
bool RemoveFileNoThrow(const std::filesystem::path&) { test_state::request.clear(); return true; }
}

namespace uam::time {
std::string SystemEpochMicrosecondsTokenNow() { static int next = 0; return std::to_string(++next); }
std::int64_t SystemEpochMillisecondsNow() { return 1000; }
}

namespace uam::strings {
std::string Trim(std::string_view value)
{
    const auto first = value.find_first_not_of(" \t\n\r");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\n\r");
    return std::string(value.substr(first, last - first + 1));
}

std::string ToLowerAscii(std::string_view value)
{
    std::string result(value);
    for (char& character : result)
        if (character >= 'A' && character <= 'Z') character = static_cast<char>(character - 'A' + 'a');
    return result;
}

std::string SafeLine(std::string_view value, std::size_t, bool) { return std::string(value); }

bool EqualsIgnoreCase(std::string_view left, std::string_view right) { return ToLowerAscii(left) == ToLowerAscii(right); }
}

namespace uam::computer_use {
std::optional<ApplicationIdentity> ResolveApplication(std::string_view query, std::string* = nullptr)
{
    if (query == "Safari") return ApplicationIdentity{"com.apple.Safari", "Safari"};
    if (query == "Firefox") return ApplicationIdentity{"org.mozilla.firefox", "Firefox"};
    return std::nullopt;
}

std::string JsonString(const nlohmann::json& value, std::string_view field, std::string fallback = {})
{
    const auto found = value.find(field);
    return found != value.end() && found->is_string() ? found->get<std::string>() : std::move(fallback);
}

APP_NAMED_METHOD

ApplicationIdentity ApplicationIdentityForTarget(const std::string&, std::uint64_t, std::uint64_t pid)
{
    return pid == 7 ? ApplicationIdentity{"org.mozilla.firefox", "Firefox"} : ApplicationIdentity{"com.universal-agent-manager", "Universal Agent Manager"};
}
bool LoadLivePolicy(AppSettings& settings)
{
    settings = test_state::settings;
    return test_state::policy_readable;
}

class Harness {
public:
    std::vector<Target> Visible(const std::vector<Target>& targets) const { return VisibleTargets(targets); }
    std::optional<std::string> CheckWindow(std::string task_id, std::uint64_t id, std::uint64_t pid) const
    {
        struct Window { std::uint64_t id; std::uint64_t process_id; } window{id, pid};
        const Window* requested = &window;
WINDOW_GUARD
        return std::nullopt;
    }

    std::optional<std::string> Check(const ApplicationIdentity& application, const std::string& query = {}) const
    {
        return ValidateApplicationScope(application, query);
    }

    std::optional<std::string> Approve(const ApplicationIdentity& application) { return RequireApplicationApproval(application, "task-1"); }
    std::optional<std::string> UseWindow(const Target& target) const { return ValidateTargetPolicy(target); }

private:
    static constexpr std::size_t kMaxControlBytes = 4096;
    static constexpr const char* kApprovedApplicationsField = "approvedApplications";
    static constexpr const char* kDeniedApplicationsField = "deniedApplications";
    static constexpr std::chrono::milliseconds kApplicationAnswerWait{600};
    static constexpr std::chrono::seconds kApplicationCardGrace{120};
    std::filesystem::path m_sessionDirectory = "/scope-check";
    std::filesystem::path m_controlFile = m_sessionDirectory / "control.json";
    std::filesystem::path m_applicationRequestFile = m_sessionDirectory / "approval.json";
    void Record(const std::string& action, const std::string& status, const std::string& detail) { test_state::history += action + " " + status + " " + detail + ";"; }
    /// The waiting call reads this first on every pass, so the user's answer is played from here.
    std::string ControlState() const
    {
        if (test_state::while_waiting && !test_state::request.empty()) std::exchange(test_state::while_waiting, nullptr)();
        return JsonString(nlohmann::json::parse(test_state::control, nullptr, false), "state", "stopped");
    }
    static std::string BlockedMessage(const std::string& state) { return "blocked: " + state; }

SCOPE_METHOD
POLICY_METHOD
APPROVAL_METHODS
VISIBLE_METHOD
};

bool Check(bool condition, const char* message)
{
    if (!condition) std::cerr << message << "\n";
    return condition;
}
}

int main()
{
    using uam::computer_use::ApplicationIdentity;
    using uam::computer_use::Harness;
    bool ok = true;
    const ApplicationIdentity firefox{"org.mozilla.firefox", "Firefox"};
    const ApplicationIdentity uam{"com.universal-agent-manager", "Universal Agent Manager"};
    const ApplicationIdentity safari{"com.apple.Safari", "Safari"};

    const std::vector<uam::computer_use::Target> windows{{"window", 42, 7}, {"window", 43, 8}, {"screen", 1, 0}};
    test_state::task = R"({"id":"task-1","prompt":"Try now?"})";
    test_state::control.clear();
    test_state::settings.computer_use_allowlist_enabled = false;
    ok &= uam::computer_use::Check(Harness{}.Visible(windows).size() == 2, "restriction off must list every application window regardless of latest task wording");
    test_state::settings.computer_use_allowed_applications = {{"bundleid", "org.mozilla.firefox"}};
    ok &= uam::computer_use::Check(Harness{}.Visible(windows).size() == 2, "saved allowlist must not restrict windows while disabled");
    test_state::settings.computer_use_allowlist_enabled = true;
    const std::vector<uam::computer_use::Target> allowed = Harness{}.Visible(windows);
    ok &= uam::computer_use::Check(allowed.size() == 1 && allowed.front().id == 42, "restriction on must list only the allowed application window");
    test_state::settings.computer_use_allowed_applications = {{"bundleid", "ORG.mozilla.firefox"}};
    ok &= uam::computer_use::Check(Harness{}.Visible(windows).size() == 1, "identity letter case must not break a saved application");
    test_state::settings.computer_use_allowed_applications.clear();
    ok &= uam::computer_use::Check(Harness{}.Visible(windows).empty(), "enabled empty allowlist must block all windows");
    test_state::settings.computer_use_allowlist_enabled = false;
    test_state::settings.computer_use_globally_enabled = false;
    ok &= uam::computer_use::Check(Harness{}.Visible(windows).empty(), "globally disabled policy must still block discovery");
    test_state::settings.computer_use_globally_enabled = true;
    test_state::policy_readable = false;
    ok &= uam::computer_use::Check(Harness{}.Visible(windows).empty(), "unreadable policy must still block discovery");
    test_state::policy_readable = true;

    test_state::task.clear();
    test_state::control.clear();
    ok &= uam::computer_use::Check(Harness{}.Check(firefox).has_value(), "missing task must deny");

    test_state::task = "not json";
    ok &= uam::computer_use::Check(Harness{}.Check(firefox).has_value(), "malformed task must deny");

    test_state::task = R"({"id":"task-1","prompt":"Open Firefox"})";
    test_state::control.clear();
    ok &= uam::computer_use::Check(Harness{}.Check(firefox) == std::nullopt, "named Firefox must permit");
    ok &= uam::computer_use::Check(Harness{}.Check(uam).has_value(), "unnamed UAM app must deny");
    const ApplicationIdentity chrome{R"(C:\Program Files\Google\Chrome\chrome.exe)", "Google Chrome"};
    test_state::task = R"({"id":"task-1","prompt":"Open the page in Chrome"})";
    ok &= uam::computer_use::Check(Harness{}.Check(chrome, "chrome") == std::nullopt, "the everyday part of an app name must permit");
    ok &= uam::computer_use::Check(Harness{}.Check(firefox, "chrome").has_value(), "a named app must not permit another app");
    ok &= uam::computer_use::Check(Harness{}.Check(chrome, "Google Chrome Beta").has_value(), "a target the message does not name must deny");
    test_state::task = R"({"id":"task-1","prompt":"Open Firefox"})";

    test_state::control = R"({"applicationId":"org.mozilla.firefox","applicationTitle":"Firefox","taskId":"task-1"})";
    ok &= uam::computer_use::Check(Harness{}.Check(safari).has_value(), "same-task Safari must deny");

    test_state::task = R"({"id":"task-2","prompt":"Open Safari"})";
    ok &= uam::computer_use::Check(Harness{}.Check(safari) == std::nullopt, "new task naming Safari must permit");

    test_state::task = R"({"id":"task-1","prompt":"Continue the work"})";
    ok &= uam::computer_use::Check(Harness{}.Check(firefox) == std::nullopt, "same-task Firefox continuation must permit");
    test_state::control = R"({"applicationId":"org.mozilla.firefox","taskId":"task-1","targetId":"42","targetProcessId":"7"})";
    ok &= uam::computer_use::Check(!Harness{}.CheckWindow("task-1", 42, 7), "same window must permit");
    ok &= uam::computer_use::Check(Harness{}.CheckWindow("task-1", 43, 7).has_value(), "same-task window switch must deny");
    ok &= uam::computer_use::Check(Harness{}.CheckWindow("task-1", 42, 8).has_value(), "changed owner must deny");
    ok &= uam::computer_use::Check(!Harness{}.CheckWindow("task-2", 43, 7), "new task can request another window");

    // Naming an app in the message is not enough: each app also needs the user's own answer.
    const auto ask = [&](const std::string& control, std::function<void()> while_waiting, const ApplicationIdentity& application) {
        test_state::task = R"({"id":"task-1","prompt":"Open Firefox and Safari"})";
        test_state::control = control;
        test_state::request.clear();
        test_state::history.clear();
        test_state::while_waiting = std::move(while_waiting);
        return Harness{}.Approve(application);
    };
    const std::string armed = R"({"state":"armed"})";
    const std::string allowed_firefox = R"({"state":"armed","approvedApplications":["org.mozilla.firefox"]})";
    const std::string denied_firefox = R"({"state":"armed","deniedApplications":["org.mozilla.firefox"]})";
    test_state::settings = {};
    std::string question;
    ok &= uam::computer_use::Check(!ask(armed, [&] { question = test_state::request; test_state::control = allowed_firefox; test_state::request.clear(); }, firefox), "an Allow saved while waiting must permit");
    const nlohmann::json card = nlohmann::json::parse(question, nullptr, false);
    ok &= uam::computer_use::Check(card.is_object() && card.value("applicationId", "") == "org.mozilla.firefox" && card.value("applicationTitle", "") == "Firefox" && card.value("expiresAt", 0) > 1000, "the card must name the app by its lasting identity");
    ok &= uam::computer_use::Check(test_state::request.empty() && test_state::history == "approval requested Firefox;approval allowed Firefox;", "an answered card must close");
    ok &= uam::computer_use::Check(!ask(allowed_firefox, {}, firefox) && test_state::history.empty(), "an allowed app must not be asked about again");
    ok &= uam::computer_use::Check(ask(allowed_firefox, {}, safari).has_value(), "allowing one app must not allow another");
    ok &= uam::computer_use::Check(ask(armed, [&] { test_state::control = denied_firefox; }, firefox).value_or("").find("denied") != std::string::npos && test_state::request.empty(), "a Deny must stop the request");
    ok &= uam::computer_use::Check(ask(denied_firefox, {}, firefox).value_or("").find("denied") != std::string::npos && test_state::history.empty(), "a denied app must not be asked about again for the same message");
    ok &= uam::computer_use::Check(ask(armed, [] { test_state::control = R"({"state":"stopped"})"; }, firefox).has_value() && test_state::request.empty(), "stopping Computer Use must close the card");
    ok &= uam::computer_use::Check(ask(R"({"state":"paused"})", {}, firefox).has_value() && test_state::history.empty(), "paused Computer Use must not open a card");
    ok &= uam::computer_use::Check(ask(armed, [] { test_state::task = R"({"id":"task-2","prompt":"Something else"})"; }, firefox).has_value() && test_state::request.empty(), "a new message must close the card");
    ok &= uam::computer_use::Check(ask(armed, [] { test_state::request.clear(); }, firefox).value_or("").find("withdrawn") != std::string::npos, "cancelling the turn must end the wait");
    ok &= uam::computer_use::Check(ask(armed, {}, firefox).value_or("").find("not answered yet") != std::string::npos && !test_state::request.empty(), "an unanswered card must stay open");
    const std::string open_request = nlohmann::json::parse(test_state::request).value("id", "");
    test_state::history.clear();
    test_state::while_waiting = [&] { question = test_state::request; test_state::control = allowed_firefox; };
    ok &= uam::computer_use::Check(!Harness{}.Approve(firefox) && nlohmann::json::parse(question).value("id", "") == open_request && test_state::history == "approval allowed Firefox;", "asking again must keep the card already open");

    test_state::settings.computer_use_allowed_applications = {{"bundleid", "org.mozilla.firefox"}};
    ok &= uam::computer_use::Check(!ask(armed, {}, firefox) && test_state::history.empty(), "an app saved in Computer Use Settings is already allowed");
    ok &= uam::computer_use::Check(!Harness{}.UseWindow(windows.front()), "a saved app's window may be used");
    test_state::settings.computer_use_allowed_applications.clear();
    ok &= uam::computer_use::Check(Harness{}.UseWindow(windows.front()).has_value(), "a window whose app nobody allowed must be blocked");
    test_state::control = allowed_firefox;
    ok &= uam::computer_use::Check(!Harness{}.UseWindow(windows.front()), "an allowed app's window may be used");
    return ok ? 0 : 1;
}
'''


def main() -> int:
    compiler = shutil.which("clang++") or shutil.which("c++")
    if compiler is None or JSON_INCLUDE is None:
        print("compiler or nlohmann/json.hpp unavailable", file=sys.stderr)
        return 2
    source = SOURCE.read_text()
    scope_method = extract(
        source,
        "\t\t\tstd::optional<std::string> ReadTask(nlohmann::json& task) const",
        "\t\t\tstd::optional<Target> ResolveRequestedTarget",
    )
    app_named_method = extract(
        source,
        "\tbool ApplicationNamedInTask(std::string_view prompt, std::string_view application)",
        "\n\tstd::optional<std::string> ConvertPointerCoordinates",
    )
    window_guard = extract(source, "\t\t\t\tstd::string previous_control_text;", "\t\t\t\tconst ApplicationIdentity application = ApplicationIdentityForTarget(requested->kind")
    policy_method = extract(source, "\t\t\tstd::optional<std::string> ValidateTargetPolicy(const Target& target, const AppSettings& settings) const", "\t\t\tstd::optional<std::string> ValidateTargetPolicy(const Target& target) const")
    approval_methods = extract(source, "\t\t\tstd::optional<std::string> ValidateTargetPolicy(const Target& target) const", "\t\t\tstd::vector<Target> VisibleTargets")
    visible_method = extract(source, "\t\t\tstd::vector<Target> VisibleTargets", "\t\t\tstd::string FormatTargetChoices")
    harness = HARNESS.replace("SCOPE_METHOD", scope_method).replace("APP_NAMED_METHOD", app_named_method).replace("WINDOW_GUARD", window_guard).replace("POLICY_METHOD", policy_method).replace("APPROVAL_METHODS", approval_methods).replace("VISIBLE_METHOD", visible_method)
    with tempfile.TemporaryDirectory(prefix="uam-scope-") as directory:
        source_path = pathlib.Path(directory) / "check.cpp"
        binary_path = pathlib.Path(directory) / "check"
        source_path.write_text(harness)
        result = subprocess.run(
            [compiler, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-I", str(JSON_INCLUDE), str(source_path), "-o", str(binary_path)],
            capture_output=True,
            text=True,
        )
        if result.returncode:
            print(result.stderr, file=sys.stderr, end="")
            return result.returncode
        result = subprocess.run([str(binary_path)], capture_output=True, text=True)
        print(result.stdout, end="")
        print(result.stderr, file=sys.stderr, end="")
        return result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
