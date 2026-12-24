#pragma once

#include "app/chat_domain_service.h"
#include "app/agent_definition_service.h"
#include "app/agent_run_ledger.h"
#include "app/agent_run_scheduler.h"
#include "app/chat_lifecycle_service.h"
#include "app/computer_use_service.h"
#include "app/git_worktree_service.h"
#include "app/goal_service.h"
#include "app/markdown_store_service.h"
#include "app/memory_library_service.h"
#include "app/memory_service.h"
#include "app/native_session_link_service.h"
#include "app/provider_model_catalog_service.h"
#include "app/provider_worker_command.h"
#include "app/provider_profile_migration_service.h"
#include "app/provider_resolution_service.h"
#include "app/runtime_orchestration_services.h"
#include "app/shell_action_service.h"
#include "app/vcs_commit_service.h"
#include "app/worktree_launch_preparation_service.h"
#include "common/chat/chat_branching.h"
#include "common/chat/chat_folder_store.h"
#include "common/chat/chat_ids.h"
#include "common/chat/native_chat_identity.h"
#include "common/chat/chat_repository.h"
#include "common/config/approval_modes.h"
#include "common/config/editor_file_associations.h"
#include "common/config/execution_host_config.h"
#include "common/config/frontend_actions.h"
#include "common/config/line_value_codec.h"
#include "common/config/settings_normalization.h"
#include "common/config/settings_frontend_json.h"
#include "common/config/settings_store.h"
#include "common/constants/app_constants.h"
#include "common/memory/memory_categories.h"
#include "common/paths/app_paths.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/platform/platform_services.h"
#include "common/platform/platform_state_fields.h"
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
#endif
#include "common/provider/provider_ids.h"
#include "common/provider/provider_profile.h"
#include "common/provider/provider_profile_constants.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_attention_kind.h"
#include "common/runtime/acp/acp_claude_stream.h"
#include "common/runtime/acp/acp_content.h"
#include "common/runtime/acp/acp_json_rpc.h"
#include "common/runtime/acp/acp_model_json.h"
#include "common/runtime/acp/acp_permissions.h"
#include "common/runtime/acp/acp_polling.h"
#include "common/runtime/acp/acp_protocol_methods.h"
#include "common/runtime/acp/acp_request_defaults.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "common/runtime/acp/acp_statuses.h"
#include "common/runtime/acp/acp_stream_types.h"
#include "common/runtime/acp/acp_tool_items.h"
#include "common/runtime/acp/acp_tool_kinds.h"
#include "common/security/command_safety.h"
#include "common/runtime/app_time.h"
#include "common/runtime/json_runtime.h"
#include "common/runtime/provider_cli_compatibility_service.h"
#include "common/runtime/terminal/terminal_chat_sync.h"
#include "common/runtime/terminal/terminal_debug_diagnostics.h"
#include "common/runtime/terminal/terminal_dimensions.h"
#include "common/runtime/terminal/terminal_idle_classifier.h"
#include "common/runtime/terminal/terminal_identity.h"
#include "common/runtime/terminal/terminal_lifecycle.h"
#include "common/runtime/terminal/terminal_provider_cli.h"
#include "common/runtime/terminal_polling.h"
#include "common/utils/base64.h"
#include "common/utils/io_utils.h"
#include "common/utils/command_line_words.h"
#include "common/utils/env_utils.h"
#include "common/utils/hash_utils.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/parse_utils.h"
#include "common/utils/range_utils.h"
#include "common/utils/sensitive_text.h"
#include "common/utils/shell_escape.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"
#include "computer_use/computer_use_mcp_config.h"
#include "computer_use/computer_use_mcp_server.h"
#include "computer_use/computer_use_platform.h"
#include "cef/uam_bridge_request.h"
#if !defined(UAM_TEST_HARNESS_WITHOUT_CEF)
#include "cef/uam_cef_command_line_config.h"
#include "cef/uam_cef_security.h"
#include "cef/cef_push.h"
#endif
#include "cef/state_serializer.h"
#include "common/companion/protocol.h"
#include "core/chat_import_utils.h"
#include "remote/runner_protocol.h"
#include "remote/runner_proxy.h"
#include "remote/runner_client.h"
#include "remote/runner_bootstrap.h"
#include "remote/runner_state.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <vector>

#if defined(__APPLE__)
#include <cerrno>
#include <csignal>
#endif

namespace fs = std::filesystem;

#if defined(_WIN32)
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#include <tlhelp32.h>
#endif

namespace uam_test
{
	struct TestCase
	{
		std::string name;
		std::function<void()> fn;
	};

	inline std::vector<TestCase>& Registry()
	{
		static std::vector<TestCase> tests;
		return tests;
	}

	struct RegisterTest
	{
		RegisterTest(std::string name, std::function<void()> fn)
		{
			Registry().push_back({std::move(name), std::move(fn)});
		}
	};

	struct TestFailure : std::runtime_error
	{
		using std::runtime_error::runtime_error;
	};

	/// <summary>
	/// Stale cached values cases have provoked on purpose so far; a case adds to it. Every test program verifies the
	/// state caches after every push: the core runner fails a case whose divergences differ from what it added,
	/// and every program exits with a failure if its total differs at exit.
	/// </summary>
	inline std::size_t g_expected_state_cache_divergences = 0;

	struct StateCacheVerificationForEveryTestProgram
	{
		StateCacheVerificationForEveryTestProgram() { uam::SetStateCacheVerificationAfterEveryPushForTests(true); }
		~StateCacheVerificationForEveryTestProgram()
		{
			const std::size_t divergences = uam::StateSerializer::CacheDivergenceCount();
			if (divergences == g_expected_state_cache_divergences) return;
			std::fprintf(stderr, "[FAIL] state pushes reused %zu cached value(s) that no longer matched their source; expected %zu\n", divergences, g_expected_state_cache_divergences);
			std::fflush(stderr);
			std::_Exit(1);
		}
	};
	inline StateCacheVerificationForEveryTestProgram g_state_cache_verification_for_every_test_program;

	/// <summary>Turns the after-every-push cache verification off for cases that count or time a push's own work.</summary>
	struct WithoutStateCacheVerification
	{
		WithoutStateCacheVerification() { uam::SetStateCacheVerificationAfterEveryPushForTests(false); }
		~WithoutStateCacheVerification() { uam::SetStateCacheVerificationAfterEveryPushForTests(true); }
	};

	inline void Fail(const char* expr, const char* file, int line)
	{
		std::ostringstream out;
		out << file << ':' << line << ": assertion failed: " << expr;
		throw TestFailure(out.str());
	}

	template <typename T, typename U> inline void AssertEq(const T& actual, const U& expected, const char* actual_expr, const char* expected_expr, const char* file, int line)
	{
		if (!(actual == expected))
		{
			std::ostringstream out;
			out << file << ':' << line << ": expected " << actual_expr << " == " << expected_expr;
			throw TestFailure(out.str());
		}
	}

	struct TempDir
	{
		fs::path root;

		explicit TempDir(const std::string& prefix)
		{
			root = fs::temp_directory_path() / (prefix + "-" + uam::time::SteadyEpochNanosecondsTokenNow());
			fs::create_directories(root);
		}

		~TempDir()
		{
			// A chat-save worker outlives a revoked save or its AppState and keeps writing here until it finishes (#1213).
			if (!uam::WaitForChatSaveWorkersForTests(std::chrono::seconds(30)))
				std::cerr << "[temp] chat-save workers were still running when " << root.string() << " was removed\n";
			std::error_code ec;
			fs::remove_all(root, ec);
			if (!ec) return;
			std::cerr << "[temp] could not remove " << root.string() << ": " << ec.message() << '\n';
			// Name what is still held, so the owner of the leftover can be found.
			std::error_code walk;
			for (fs::recursive_directory_iterator entry(root, walk), end; !walk && entry != end; entry.increment(walk))
			{
				std::error_code held;
				if (!entry->is_directory(held) && !fs::remove(entry->path(), held) && held)
					std::cerr << "[temp]   held: " << fs::relative(entry->path(), root, held).string() << '\n';
			}
#if defined(_WIN32)
			// A folder held with no file open is usually some child's working directory.
			if (const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0); snapshot != INVALID_HANDLE_VALUE)
			{
				PROCESSENTRY32W process{.dwSize = sizeof(PROCESSENTRY32W)};
				for (BOOL more = Process32FirstW(snapshot, &process); more; more = Process32NextW(snapshot, &process))
					if (process.th32ParentProcessID == GetCurrentProcessId())
						std::wcerr << L"[temp]   child: " << process.szExeFile << L" " << process.th32ProcessID << L'\n';
				CloseHandle(snapshot);
			}
#endif
		}
	};

	/// <summary>Stops a fixture's stdio child and waits until its whole process tree has exited, so nothing still has the
	/// test's temporary folder as its working directory or a file in it open (#1213).</summary>
	inline void StopStdioProcessAndWait(uam::platform::StdioProcessPlatformFields& process)
	{
		PlatformServicesFactory::Instance().process_service.StopStdioProcessTree(process, std::chrono::seconds(10));
	}

	/// <summary>Settles what an AppState still runs in its folders before they are removed (#1213): stops every provider child
	/// it owns (sessions, pending remote stops, queued stops) and waits for each process tree, then waits for its detached
	/// workspace preparations and memory activity refresh. Call it before FastStopAcpSessionsForExit, which closes the
	/// handles it waits on.</summary>
	inline void SettleAppBackgroundWork(uam::AppState& app)
	{
		for (const std::unique_ptr<uam::AcpSessionState>& session : app.acp_sessions)
			if (session != nullptr) StopStdioProcessAndWait(*session);
		// A remote stop awaiting its helper's acknowledgement still owns that process; the app finalizes it at exit.
		for (const std::unique_ptr<uam::PendingAcpRemoteStop>& stop : app.pending_acp_remote_stops)
			if (stop != nullptr) StopStdioProcessAndWait(*stop);
		// A queued stop's worker owns its process until it returns; an observed stop keeps the process after that.
		for (uam::AsyncAcpProcessStopTask& task : app.acp_process_stop_tasks)
		{
			task.worker.reset();
			if (task.owned_process != nullptr) StopStdioProcessAndWait(*task.owned_process);
		}
		// A launch's workspace preparation writes its receipt under the data root on a detached worker.
		for (const auto& [chat_id, task] : app.worktree_launch_preparations)
			if (task != nullptr)
			{
				task->cancellation->request_stop();
				if (task->worker.valid()) task->worker.wait();
			}
		MemoryService::WaitForActivityRefreshForTests(app);
	}

	/// <summary>SettleAppBackgroundWork on scope exit; declare it after the AppState (and its TempDir) so it runs first.</summary>
	struct SettleAppBackgroundWorkOnExit
	{
		uam::AppState& app;
		~SettleAppBackgroundWorkOnExit() { SettleAppBackgroundWork(app); }
	};

	// std::filesystem uses plain Win32 paths; private stores can exceed MAX_PATH under the runner temp root.
	inline fs::path NativePath(const fs::path& path)
	{
		fs::path native;
		std::string error;
		return uam::io::NativeFilePath(path, native, error) ? native : path;
	}

	/// A fixture that answers runner frames over stdio. Windows text mode would turn a 0x0A byte in a frame's binary
	/// length into CR LF, so the client waits for a frame that never parses; the real helper switches to binary too.
	inline void UseBinaryFrameStdio()
	{
#if defined(_WIN32)
		(void)_setmode(_fileno(stdin), _O_BINARY);
		(void)_setmode(_fileno(stdout), _O_BINARY);
#endif
	}

	inline std::string ReadFile(const fs::path& path)
	{
		return uam::io::ReadTextFile(path);
	}

	inline std::size_t CountSubstring(const std::string& text, const std::string& needle)
	{
		if (needle.empty())
		{
			return 0;
		}

		std::size_t count = 0;
		std::size_t pos = 0;
		while ((pos = text.find(needle, pos)) != std::string::npos)
		{
			++count;
			pos += needle.size();
		}
		return count;
	}

	inline bool IsLowerHexString(const std::string& value)
	{
		return std::ranges::all_of(value, [](char ch) { return uam::strings::IsAsciiHexDigit(static_cast<unsigned char>(ch)) && (ch < 'A' || ch > 'F'); });
	}

	inline bool IsAsciiDigitString(const std::string& value)
	{
		return uam::strings::AllAsciiDigits(value);
	}

	inline std::string LastDashSegment(const std::string& value)
	{
		const std::size_t index = value.rfind('-');
		return index == std::string::npos ? "" : value.substr(index + 1);
	}

	inline std::string ShellQuoteForTest(const std::string& value)
	{
		return uam::shell::EscapeArg(value);
	}

	inline bool RunTestCommand(const std::string& command)
	{
		const ProcessExecutionResult result = PlatformServicesFactory::Instance().process_service.ExecuteCommand(command, 120000);
		return result.ok && !result.timed_out && !result.canceled && result.exit_code == 0;
	}

	inline bool GitAvailableForTests()
	{
		return RunTestCommand("git --version");
	}

	inline AppSettings VcsSwitches(const bool git, const bool svn)
	{
		AppSettings settings;
		settings.git_enabled = git;
		settings.svn_enabled = svn;
		return settings;
	}

	/// <summary>Whether a real-svn case can run. Without svn and svnadmin the case is skipped, except under
	/// UAM_REQUIRE_SVN=1 (set in CI, which installs both), where a missing client fails it instead.</summary>
	inline bool RealSvnAvailable()
	{
		if (RunTestCommand("svn --version --quiet") && RunTestCommand("svnadmin --version --quiet")) return true;
		if (uam::env::GetNonEmptyString("UAM_REQUIRE_SVN").value_or("") == "1")
			throw TestFailure("UAM_REQUIRE_SVN=1, but svn or svnadmin is not installed");
		std::fprintf(stderr, "SKIP real-svn case: svn or svnadmin is not installed\n");
		return false;
	}

	/// <summary>The file:// URL svn accepts for a local repository folder, on POSIX and Windows paths alike.</summary>
	inline std::string SvnFileUrlForTest(const fs::path& repository)
	{
		std::string path = uam::paths::Utf8PathString(repository);
		std::ranges::replace(path, '\\', '/');
		return "file://" + std::string(path.starts_with('/') ? "" : "/") + path;
	}

	inline bool RunGitForTest(const fs::path& repo, const std::string& args)
	{
		return RunTestCommand("git -C " + ShellQuoteForTest(uam::paths::Utf8PathString(repo)) + " " + args);
	}

	struct ScopedEnvVar
	{
		std::string name;
		std::string previous;
		bool had_previous = false;

		ScopedEnvVar(std::string key, const std::string& value) : name(std::move(key))
		{
			if (const char* existing = std::getenv(name.c_str()); existing != nullptr)
			{
				had_previous = true;
				previous = existing;
			}

#if defined(_WIN32)
			_putenv_s(name.c_str(), value.c_str());
#else
			setenv(name.c_str(), value.c_str(), 1);
#endif
		}

		~ScopedEnvVar()
		{
#if defined(_WIN32)
			_putenv_s(name.c_str(), had_previous ? previous.c_str() : "");
#else
			if (had_previous)
			{
				setenv(name.c_str(), previous.c_str(), 1);
			}
			else
			{
				unsetenv(name.c_str());
			}
#endif
		}
	};

	struct ScopedNativeHistoryHome
	{
		TempDir directory{"uam-native-history-test-home"};
		ScopedEnvVar home{"HOME", directory.root.string()};
		ScopedEnvVar profile{"USERPROFILE", directory.root.string()};
	};

	/// Fake `.svn` fixtures are not real working copies; SVN snapshots fail closed unless `svn status` succeeds,
	/// so these fixtures get an `svn` that reports a clean checkout with nothing ignored.
	struct ScopedCleanSvnStatus
	{
		TempDir bin{"uam-clean-svn"};
		std::unique_ptr<ScopedEnvVar> path;

		ScopedCleanSvnStatus()
		{
#if defined(_WIN32)
			const fs::path shim = bin.root / "svn.cmd";
			if (!uam::io::WriteTextFile(shim, "@exit /b 0\r\n")) throw std::runtime_error("Could not write the svn test shim.");
			const std::string separator = ";";
#else
			const fs::path shim = bin.root / "svn";
			if (!uam::io::WriteTextFile(shim, "#!/bin/sh\nexit 0\n")) throw std::runtime_error("Could not write the svn test shim.");
			fs::permissions(shim, fs::perms::owner_all);
			const std::string separator = ":";
#endif
			path = std::make_unique<ScopedEnvVar>("PATH", bin.root.string() + separator + uam::env::GetNonEmptyString("PATH").value_or(""));
		}
	};

#if defined(_WIN32)
	struct ScopedWideWindowsEnvVar
	{
		std::wstring name;
		std::wstring previous;
		bool had_previous = false;
		bool applied = false;

		ScopedWideWindowsEnvVar(std::wstring key, const std::wstring& value) : name(std::move(key))
		{
			const DWORD required = GetEnvironmentVariableW(name.c_str(), nullptr, 0);
			if (required > 0)
			{
				previous.resize(static_cast<std::size_t>(required));
				const DWORD written = GetEnvironmentVariableW(name.c_str(), previous.data(), required);
				if (written > 0 && written < required)
				{
					previous.resize(static_cast<std::size_t>(written));
					had_previous = true;
				}
			}
			applied = SetEnvironmentVariableW(name.c_str(), value.c_str()) != FALSE;
		}

		~ScopedWideWindowsEnvVar()
		{
			SetEnvironmentVariableW(name.c_str(), had_previous ? previous.c_str() : nullptr);
		}
	};
#endif

#if !defined(_WIN32)
	struct ScopedDirectoryNoWrite
	{
		fs::path path;

		explicit ScopedDirectoryNoWrite(fs::path target) : path(std::move(target))
		{
			std::error_code ec;
			fs::permissions(path, fs::perms::owner_read | fs::perms::owner_exec, fs::perm_options::replace, ec);
		}

		~ScopedDirectoryNoWrite()
		{
			std::error_code ec;
			fs::permissions(path, fs::perms::owner_all, fs::perm_options::replace, ec);
		}
	};
#endif

	/// <summary>Byte-exact stdin sink, optionally appending to a file. Windows `more` rewrites LF as CRLF and adds a blank line; `set /p` splits lines at 1023 bytes.</summary>
	inline std::vector<std::string> StdioCatArgv(const fs::path& output = {})
	{
#if defined(_WIN32)
		std::vector<std::string> argv{uam::paths::Utf8PathString(PlatformServicesFactory::Instance().process_service.ResolveCurrentExecutablePath()), "--uam-test-stdio-cat"};
		if (!output.empty()) argv.push_back(uam::paths::Utf8PathString(output));
		return argv;
#else
		if (output.empty()) return {"/bin/cat"};
		return {"/bin/sh", "-c", "cat > \"$1\"", "uam-test-stdio-cat", output.string()};
#endif
	}

	/// <summary>
	/// StateSerializer::Serialize with each chat's modelCatalogId expanded back into availableModels and configOptions,
	/// as the frontend store and the phone projection do, for cases that check catalogue content rather than the wire shape.
	/// </summary>
	inline nlohmann::json SerializeStateInline(const uam::AppState& app, bool summary_only = false)
	{
		nlohmann::json state = uam::StateSerializer::Serialize(app, summary_only);
		uam::companion::InlineModelCatalogs(state);
		return state;
	}
} // namespace uam_test

#define UAM_TEST(name)                                                    \
	static void name();                                                   \
	static uam_test::RegisterTest register_##name(#name, name);          \
	static void name()

#define UAM_ASSERT(expr)                                                  \
	do                                                                    \
	{                                                                     \
		if (!(expr))                                                      \
			uam_test::Fail(#expr, __FILE__, __LINE__);                    \
	} while (false)

#define UAM_ASSERT_EQ(actual, expected)                                   \
	do                                                                    \
	{                                                                     \
		uam_test::AssertEq((actual), (expected), #actual, #expected, __FILE__, __LINE__); \
	} while (false)
