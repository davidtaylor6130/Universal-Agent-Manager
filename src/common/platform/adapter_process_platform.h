#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

/// What starting and stopping an external adapter process needs from the operating system.
namespace uam::platform
{
	struct StdioProcessPlatformFields;

	/// <summary>A process number and when that process started, so a number reused by a new process is told apart.</summary>
	struct ProcessIdentity
	{
		int pid = 0;
		std::uint64_t start = 0;
	};
	/// <summary>Empty when the process is gone, and always on Windows, where the adapter's Job Object holds its whole tree.</summary>
	std::optional<ProcessIdentity> ReadProcessIdentity(int pid);
	/// <summary>Descendants of `root` that left its process group (with setsid), which the platform's group stop misses. None on Windows.</summary>
	std::vector<ProcessIdentity> EscapedDescendants(int root);
	/// <summary>The same for a started process; none when it is not running.</summary>
	std::vector<ProcessIdentity> EscapedDescendants(const StdioProcessPlatformFields& process);
	/// <summary>Kills each process that still has the same start time; returns how many it killed.</summary>
	std::size_t KillUnchangedProcesses(const std::vector<ProcessIdentity>& processes);

	/// <summary>The minimal environment the adapter protocol allows, taken from this process.</summary>
	std::vector<std::pair<std::string, std::string>> MinimalEnvironment();
	/// <summary>True where `/usr/bin/env -i` can start a program with only the environment it is given.</summary>
#if defined(_WIN32)
	inline constexpr bool kStartsThroughEnvCommand = false;
#else
	inline constexpr bool kStartsThroughEnvCommand = true;
#endif
} // namespace uam::platform
