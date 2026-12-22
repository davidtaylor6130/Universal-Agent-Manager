#pragma once

#include "common/config/mcp_server_config.h"
#include "common/provider/provider_ids.h"
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
#include "common/provider/gemini_options.h"
#endif
#include "common/provider/provider_native_context.h"
#include "common/paths/path_utils.h"
#include "common/platform/native_user_home.h"
#include "common/utils/hash_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/shell_escape.h"
#include <algorithm>
#include <array>
#include <fstream>
#include <cctype>
#include <cerrno>
#include <map>
#include <optional>
#include <set>
#include <system_error>

namespace uam::provider_setup
{
	/// <summary>Opens a custom agent's instructions in CLI View, and marks the Codex developer_instructions value setup may fold.</summary>
	inline constexpr std::string_view kAgentInstructionsIntro = "Follow these instructions from the UAM agent selected for this chat.";

	/// <summary>Inserts launch options before a bare "--" that extra flags may carry, so prompt text cannot swallow them.</summary>
	inline void InsertLaunchOptions(std::vector<std::string>& argv, const std::vector<std::string>& options)
	{
		const auto positional = std::find(argv.begin() + static_cast<std::ptrdiff_t>(std::min<std::size_t>(1, argv.size())), argv.end(), "--");
		argv.insert(positional, options.begin(), options.end());
	}
	inline constexpr std::size_t kMaxFiles = 4096;
	inline constexpr std::size_t kMaxFileBytes = 2 * 1024 * 1024;
	inline constexpr std::size_t kMaxBundleBytes = 32 * 1024 * 1024;
	using Environment = std::vector<std::pair<std::string, std::string>>;

	inline bool SafeRelativePath(const std::string& name)
	{
		if (name.empty() || name.size() > 1024 || name.find_first_of("\\:\0", 0, 3) != std::string::npos) return false;
		const std::filesystem::path path = uam::paths::PathFromUtf8(name);
		if (path.is_absolute()) return false;
		for (const std::filesystem::path& part : path)
			if (part == "." || part == ".." || part.empty()) return false;
		return name != "owner.json";
	}

	/// <summary>Whether one path component is a symbolic link or reparse point; error says why it could not be inspected.</summary>
	inline bool LinkedComponent(const std::filesystem::path& current, std::error_code& error)
	{
		error.clear();
		const std::filesystem::file_status status = std::filesystem::symlink_status(current, error);
		// One lstat per component; Windows also refuses junctions and other reparse points.
#if defined(_WIN32)
		const DWORD attributes = GetFileAttributesW(current.c_str());
		const bool reparse_point = attributes != INVALID_FILE_ATTRIBUTES && (attributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
		const bool reparse_point = false;
#endif
		if (!std::filesystem::is_symlink(status) && !reparse_point) return false;
#if defined(__APPLE__)
		// macOS exposes these system directories through fixed root aliases.
		if ((current == "/var" || current == "/tmp" || current == "/etc") && std::filesystem::read_symlink(current, error) == std::filesystem::path("private") / current.filename()) return false;
#endif
		return true;
	}

	/// <summary>Refuse one existing path component that is a symbolic link or reparse point, or that cannot be inspected.</summary>
	inline bool UnlinkedComponent(const std::filesystem::path& current)
	{
		std::error_code error;
		return !LinkedComponent(current, error) && (!error || error == std::errc::no_such_file_or_directory);
	}

	/// <summary>Check every existing path component before reading or writing managed resources.</summary>
	inline bool NoSymlinks(const std::filesystem::path& path)
	{
		// Begin with the complete root so drive-relative and incomplete UNC names are never probed.
		std::filesystem::path current = path.root_path();
		for (const std::filesystem::path& part : path.relative_path())
		{
			current /= part;
			if (!UnlinkedComponent(current)) return false;
		}
		return true;
	}

	/// <summary>What a setup file is, in the user's words, and what they can do when UAM cannot use it.</summary>
	struct ResourceUse
	{
		std::string_view name;
		std::string_view remedy;
	};
	inline constexpr ResourceUse kInstalledSetupFile{"UAM's installed setup file", "Try again. If this repeats, delete the folder that holds it and UAM creates it again."};
	inline constexpr ResourceUse kSharedInstructionFile{"Shared instruction file", "Restore it, or change the path in Settings > Central setup."};
	inline constexpr ResourceUse kSharedSkillFolder{"Shared skill folder", "Restore it, or choose another folder in Settings > Central setup."};
	inline constexpr ResourceUse kSharedSkillFile{"Shared skill file", "Restore it, or choose another skill folder in Settings > Central setup."};
	inline constexpr ResourceUse kLibrarySkillFile{"Skill file", "Restore it, or import the skill again in Settings > Skills."};
	inline constexpr ResourceUse kLibrarySkillFolder{"Skill folder", "Restore it, or import the skill again in Settings > Skills."};
	inline constexpr ResourceUse kHostInstructionFile{"Host instruction file", "Restore it on that host, or change it in Settings > Remote hosts."};
	inline constexpr ResourceUse kWorkspaceInstructions{"Workspace AGENTS.md", "Correct the file or remove it from the workspace."};
	inline constexpr ResourceUse kClaudePromptFile{"Claude --append-system-prompt-file file", "Restore it, or change the path in the Claude command."};
	inline constexpr ResourceUse kClaudeMcpFile{"Claude --mcp-config file", "Restore it, or change the path in the Claude command."};
	inline constexpr ResourceUse kClaudeSettingsFile{"Claude --settings file", "Restore it, or change the path in the Claude command."};
	inline constexpr ResourceUse kGeminiSettingsFile{"Gemini settings file", "Correct the file, then try again."};
	inline constexpr ResourceUse kMemoryFolder{"Memory folder", "Correct the folder, then try again."};
	inline constexpr ResourceUse kMemoryFile{"Memory file", "Correct the file or remove it."};

	/// <summary>System text that is safe to send. Localised Windows text can use another code page, which would stop the whole message.</summary>
	inline std::string ValidText(const std::string& text)
	{
		return nlohmann::json::parse(nlohmann::json(text).dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)).get<std::string>();
	}

	/// <summary>The system's reason in brackets.</summary>
	inline std::string SystemReason(const std::error_code& error)
	{
		return error ? " (" + ValidText(error.message()) + ")" : std::string{};
	}

	/// <summary>Says why a refused file or folder cannot be used: one cause, the path the user knows and what to do.
	/// It only explains a refusal; NoSymlinks, ReadFile and their callers decide what is allowed.</summary>
	/// <param name="shown">The configured path, when path is its resolved form.</param>
	/// <param name="read_error">The system's reason when opening or reading the file failed.</param>
	inline std::string PathProblem(const std::filesystem::path& path, const ResourceUse& use, const std::filesystem::path& shown = {},
	    bool folder = false, const std::error_code& read_error = {})
	{
		const std::string name(use.name);
		const std::string where = ": " + uam::paths::Utf8PathString(shown.empty() ? path : shown) + ". ";
		const std::string remedy(use.remedy);
		const auto denied = [&](const std::filesystem::path& at)
		{
			return name + " cannot be opened because this account has no permission to read " +
			    (at == path ? std::string("it") : uam::paths::Utf8PathString(at)) + where + "Allow read access, then try again.";
		};
		const auto no_folder = [&](const std::filesystem::path& at)
		{
			return name + " was not found because the folder " + uam::paths::Utf8PathString(at) + " does not exist or is not connected" + where +
			    "If it is on a network share or another drive, connect it and try again. " + remedy;
		};
		const auto is_denied = [](const std::error_code& error)
		{
#if defined(_WIN32)
			// Windows also reports a file another program has locked as permission_denied.
			if (error.category() == std::system_category()) return error.value() == ERROR_ACCESS_DENIED;
#endif
			return error == std::errc::permission_denied || error == std::errc::operation_not_permitted;
		};
		std::error_code error;
		std::filesystem::path current = path.root_path();
		// A disconnected drive has no root; a share's root is its first folder, which the loop reaches.
		if (path.root_name().native().size() == 2 && !std::filesystem::exists(current, error)) return no_folder(current);
		for (const std::filesystem::path& part : path.relative_path())
		{
			const std::filesystem::path parent = current;
			current /= part;
			if (LinkedComponent(current, error))
#if defined(_WIN32)
				return name + " cannot be used because " + uam::paths::Utf8PathString(current) + " is a symbolic link or junction" + where + "Use the real path instead.";
#else
				return name + " cannot be used because " + uam::paths::Utf8PathString(current) + " is a symbolic link" + where + "Use the real path instead.";
#endif
			if (is_denied(error)) return denied(parent);
			// Windows reports a path below a file as not found.
			std::error_code parent_error;
			if (error == std::errc::not_a_directory || ((!error || error == std::errc::no_such_file_or_directory) && std::filesystem::is_regular_file(parent, parent_error)))
				return name + " was not found because " + uam::paths::Utf8PathString(parent) + " is a file, not a folder" + where + remedy;
			if (error && error != std::errc::no_such_file_or_directory)
				return name + " could not be reached" + SystemReason(error) + where + "Check that its network share or drive is connected, then try again.";
			if (error || !std::filesystem::exists(std::filesystem::symlink_status(current, error)))
				return current == path ? name + " is missing" + where + remedy : no_folder(current);
		}
		const std::filesystem::file_status status = std::filesystem::status(path, error);
		if (!error && std::filesystem::is_directory(status) != folder)
			return name + (folder ? " is a file, not a folder" : " is a folder, not a file") + where + remedy;
		if (!error && !folder && !std::filesystem::is_regular_file(status)) return name + " is not an ordinary file" + where + remedy;
		if (!error && !folder && std::filesystem::file_size(path, error) > kMaxFileBytes && !error)
			return name + " is larger than 2 MiB" + where + "Shorten it, then try again.";
		if (read_error) error = read_error;
		if (is_denied(error)) return denied(path);
		return name + " could not be read" + SystemReason(error) + where +
		    "Check that nothing else is using it and that its network share or drive is connected, then try again.";
	}

	/// <summary>Says why UAM could not write its own setup files or create their folder.</summary>
	inline std::string SetupWriteProblem(const std::filesystem::path& path, const std::error_code& reason = {})
	{
		return "UAM could not write its setup files" + SystemReason(reason) + ": " + uam::paths::Utf8PathString(path) +
		    ". Check that the drive has space and that this account can write there, then try again.";
	}

	/// <summary>PathProblem for a file whose parent folders may be links.</summary>
	inline std::string PathProblemBehindLinkedParent(const std::filesystem::path& file, const ResourceUse& use)
	{
		std::error_code error;
		const std::filesystem::path parent = std::filesystem::weakly_canonical(file.parent_path(), error);
		return PathProblem(error ? file : parent / file.filename(), use, file);
	}

	/// <summary>Check only the components of path below verified_root, which the caller already proved unlinked.</summary>
	/// <remarks>Invariant: verified_root must have passed a full NoSymlinks check after it existed, earlier in the same
	/// install operation (Prepare does this through owner.json). Every component below it is still checked on each use, so a
	/// bundle file or subdirectory replaced by a link is refused exactly as before. Anything that is not a plain lexical
	/// descendant (empty root, other prefix, empty/"."/".." parts) falls back to the full ancestor walk.
	/// ponytail: an ancestor of the root swapped by a same-user process after Prepare is no longer caught per file; the
	/// lstat-then-open checks were never atomic. Upgrade path: open the root once (O_DIRECTORY|O_NOFOLLOW) and use *at() calls.</remarks>
	inline bool NoSymlinks(const std::filesystem::path& path, const std::filesystem::path& verified_root)
	{
		if (verified_root.empty() || !verified_root.is_absolute()) return NoSymlinks(path);
		const auto [root_part, below] = std::mismatch(verified_root.begin(), verified_root.end(), path.begin(), path.end());
		if (root_part != verified_root.end() || below == path.end()) return NoSymlinks(path);
		for (std::filesystem::path::iterator part = below; part != path.end(); ++part)
			if (part->empty() || *part == "." || *part == "..") return NoSymlinks(path);
		std::filesystem::path current = verified_root;
		for (std::filesystem::path::iterator part = below; part != path.end(); ++part)
		{
			current /= *part;
			if (!UnlinkedComponent(current)) return false;
		}
		return true;
	}

#if !defined(_WIN32)
	/// <summary>Publish without replacement: fails with EEXIST when target exists, including as a dangling link.</summary>
	inline int PublishExclusive(const std::filesystem::path& source, const std::filesystem::path& target)
	{
#if defined(__APPLE__)
		if (::renamex_np(source.c_str(), target.c_str(), RENAME_EXCL) == 0) return 0;
		if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP && errno != EOPNOTSUPP) return errno;
#elif defined(__linux__)
		// Raw syscall: older glibc lacks the renameat2 wrapper. ENOTSUP equals EOPNOTSUPP on Linux.
		if (::syscall(SYS_renameat2, AT_FDCWD, source.c_str(), AT_FDCWD, target.c_str(), RENAME_NOREPLACE) == 0) return 0;
		if (errno != EINVAL && errno != ENOSYS && errno != ENOTSUP) return errno;
#endif
		// Filesystems without exclusive rename keep hard-link publication; the caller removes the staged name.
		return ::link(source.c_str(), target.c_str()) == 0 ? 0 : errno;
	}
#endif

	/// <summary>Reads one bounded, unlinked setup file. use and shown word the refusal; see PathProblem.</summary>
	inline bool ReadFile(const std::filesystem::path& path, std::string& bytes, std::string& error, const std::filesystem::path& verified_root = {},
	    const ResourceUse& use = kInstalledSetupFile, const std::filesystem::path& shown = {})
	{
		std::error_code ec;
		if (!NoSymlinks(path, verified_root) || !std::filesystem::is_regular_file(path, ec) || ec || std::filesystem::file_size(path, ec) > kMaxFileBytes || ec)
		{ error = PathProblem(path, use, shown); return false; }
		// Bound the read itself as well as the initial stat, including files growing during launch.
		bytes.clear();
		std::array<char, 16384> chunk;
#if defined(_WIN32)
		// A concurrent publisher's MoveFileExW keeps DELETE access on the just-published name until it closes its handle;
		// std::ifstream does not share delete, so it fails with ERROR_SHARING_VIOLATION in that window.
		std::filesystem::path native;
		const HANDLE input = uam::io::NativeFilePath(path, native, error)
		    ? CreateFileW(native.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
		          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr)
		    : INVALID_HANDLE_VALUE;
		bool read = input != INVALID_HANDLE_VALUE;
		DWORD count = 0;
		while (read && bytes.size() <= kMaxFileBytes &&
		    (read = ::ReadFile(input, chunk.data(), static_cast<DWORD>(std::min(chunk.size(), kMaxFileBytes + 1 - bytes.size())), &count, nullptr) != FALSE) && count > 0)
			bytes.append(chunk.data(), count);
		if (!read) ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
		if (input != INVALID_HANDLE_VALUE) CloseHandle(input);
		if (!read || bytes.size() > kMaxFileBytes) { error = PathProblem(path, use, shown, false, ec); return false; }
#else
		errno = 0;
		std::ifstream input(path, std::ios::binary);
		if (!input && errno != 0) ec = std::error_code(errno, std::generic_category());
		while (input && bytes.size() <= kMaxFileBytes)
		{
			input.read(chunk.data(), static_cast<std::streamsize>(std::min(chunk.size(), kMaxFileBytes + 1 - bytes.size())));
			bytes.append(chunk.data(), static_cast<std::size_t>(input.gcount()));
		}
		if (input.bad() || !input.eof() || bytes.size() > kMaxFileBytes) { error = PathProblem(path, use, shown, false, ec); return false; }
#endif
		return true;
	}

	/// <summary>Publish complete files atomically; immutable bundle files accept only an identical existing value.</summary>
	inline bool WriteRuntimeFile(const std::filesystem::path& target, std::string_view bytes, std::string& error, bool replace_existing = true,
	    const std::filesystem::path& verified_root = {})
	{
		if (!NoSymlinks(target, verified_root)) { error = PathProblem(target, kInstalledSetupFile); return false; }
		std::filesystem::path temporary;
		if (!uam::provider_native_context::WritePrivateSettings(target.parent_path(), bytes, temporary))
		{ error = SetupWriteProblem(target); return false; }
		std::error_code ec;
#if defined(_WIN32)
		// Immutable digest-addressed resources match POSIX exclusive publication: Prepare re-verifies them, and a
		// per-file write-through flush made thousand-file skill bundles take seconds to install.
		if (!MoveFileExW(temporary.c_str(), target.c_str(), replace_existing ? MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH : 0))
			ec = std::error_code(static_cast<int>(GetLastError()), std::system_category());
#else
		if (replace_existing) std::filesystem::rename(temporary, target, ec);
		else if (const int publication = PublishExclusive(temporary, target); publication != 0) ec = std::error_code(publication, std::generic_category());
#endif
		if (ec)
		{
			// Windows may deny replacement while a concurrent reader holds the identical published file.
			std::string published;
			std::string read_error;
			const bool already_published = ReadFile(target, published, read_error, verified_root) && published == bytes;
			error = already_published ? std::string{} : SetupWriteProblem(target, ec);
			std::filesystem::remove(temporary, ec);
			if (already_published) return true;
			return false;
		}
		// Only the hard-link fallback leaves the staged name behind.
		if (!replace_existing) std::filesystem::remove(temporary, ec);
		return true;
	}

	inline std::string Digest(std::string_view bytes) { return uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(bytes)); }

	/// <summary>A TOML basic string for a Codex -c value; JSON escapes are valid TOML except a raw DEL, which TOML requires escaped.</summary>
	inline std::string TomlString(const std::string& text)
	{
		std::string quoted = nlohmann::json(text).dump();
		for (std::size_t at = quoted.find('\x7f'); at != std::string::npos; at = quoted.find('\x7f', at + 6)) quoted.replace(at, 1, "\\u007F");
		return quoted;
	}

#if UAM_ENABLE_RUNTIME_CODEX_CLI
	/// <summary>Codex splits a -c key path on every dot and keeps quote marks, so only a bare TOML key survives intact.</summary>
	inline bool IsCodexBareKey(std::string_view name)
	{
		return !name.empty() && std::ranges::all_of(name, [](unsigned char c) { return (c < 0x80 && std::isalnum(c) != 0) || c == '-' || c == '_'; });
	}

	/// <summary>The Codex key for a server: its name when bare, otherwise a safe slug plus a digest of the full name.</summary>
	inline std::string CodexServerKey(std::string_view name)
	{
		if (IsCodexBareKey(name)) return std::string(name);
		std::string slug;
		for (const unsigned char c : name.substr(0, 40)) slug.push_back((c < 0x80 && std::isalnum(c) != 0) || c == '-' ? static_cast<char>(c) : '_');
		return slug + "-" + Digest(name).substr(0, 8);
	}

	/// <summary>The identity of an environment variable name: Windows names ignore case.</summary>
	inline std::string CodexVariableKey(std::string_view variable)
	{
#if defined(_WIN32)
		std::string key(variable);
		std::ranges::transform(key, key.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
		return key;
#else
		return std::string(variable);
#endif
	}

	/// <summary>Names a user's MCP server may not place in Codex's environment, even when Codex lacks them: they would
	/// redirect or inject code into Codex (its Node launcher, loaders, shells and command lookup) and every shell command
	/// it runs, change its home or settings, or impersonate UAM's own launch variables.</summary>
	inline bool IsReservedCodexVariable(std::string_view variable)
	{
		std::string upper(variable);
		std::ranges::transform(upper, upper.begin(), [](unsigned char c) { return static_cast<char>(std::toupper(c)); });
		for (const std::string_view name : {"PATH", "PATHEXT", "HOME", "USERPROFILE", "SHELL", "COMSPEC", "ENV", "BASH_ENV", "NODE_OPTIONS", "NODE_PATH"})
			if (upper == name) return true;
		for (const std::string_view prefix : {"CODEX_", "UAM_", "LD_", "DYLD_"})
			if (upper.starts_with(prefix)) return true;
		return false;
	}

	/// <summary>A TOML value for a Codex -c override; tables are inline, so quoted keys keep any name intact, unlike a dotted -c path.</summary>
	inline std::string TomlValue(const nlohmann::json& value)
	{
		if (value.is_string()) return TomlString(value.get<std::string>());
		if (!value.is_structured()) return value.dump();
		std::string text = value.is_object() ? "{" : "[";
		bool first = true;
		for (const auto& [key, entry] : value.items())
		{
			text += (first ? "" : ", ") + (value.is_object() ? TomlString(key) + " = " : std::string{}) + TomlValue(entry);
			first = false;
		}
		return text + (value.is_object() ? "}" : "]");
	}

	/// <summary>Whether a Codex launch fits the OS limit: Windows CreateProcess takes 32,767 characters for the whole
	/// escaped command line (the platform launcher also refuses a .cmd shim over cmd.exe's 8,191); Linux limits each
	/// argument to 128 KiB, and other POSIX systems use the same conservative per-argument rule.</summary>
	inline bool WithinCodexLaunchLimit(const std::vector<std::string>& argv)
	{
#if defined(_WIN32)
		std::size_t command_line = 0;
		for (const std::string& argument : argv) command_line += uam::shell::EscapedArgSize(argument) + 1;
		return command_line < 32767;
#else
		return std::ranges::all_of(argv, [](const std::string& argument) { return argument.size() < 128 * 1024; });
#endif
	}
#endif

	/// OpenCode's built-in provider request timeout; UAM never configures a value at or below it.
	inline constexpr std::int64_t kOpenCodeDefaultRequestTimeoutMilliseconds = 300000;

	/// The provider part of an OpenCode "provider/model" ID, when it is a plain configuration key.
	inline std::string OpenCodeModelProviderId(std::string_view model_id)
	{
		const std::string_view id = model_id.substr(0, model_id.find('/'));
		const bool valid = id.size() < model_id.size() && !id.empty() && id.size() <= 128 &&
		    std::ranges::all_of(id, [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_' || c == '.'; });
		return valid ? std::string(id) : std::string{};
	}

#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
	/// Seconds of the OpenCode request timeout a launch actually configured: the manifest value when Apply wrote it
	/// into this environment (or, for a remote host whose environment is built there, the manifest value), else 0.
	inline int AppliedOpenCodeRequestTimeoutSeconds(const nlohmann::json& manifest, const std::vector<std::pair<std::string, std::string>>* local_environment)
	{
		if (!manifest.is_object() || !manifest.contains("openCodeRequestTimeout")) return 0;
		const auto& timeout = manifest["openCodeRequestTimeout"];
		const int seconds = static_cast<int>(timeout["milliseconds"].get<std::int64_t>() / 1000);
		if (!local_environment) return seconds;
		std::string inline_config;
		for (const auto& [name, value] : *local_environment) if (name == "OPENCODE_CONFIG_CONTENT") inline_config = value;
		const nlohmann::json config = nlohmann::json::parse(inline_config, nullptr, false);
		const std::string id = timeout["provider"].get<std::string>();
		const bool written = config.is_object() && config.contains("provider") && config["provider"].is_object() && config["provider"].contains(id) &&
		    config["provider"][id].is_object() && config["provider"][id].contains("options") && config["provider"][id]["options"].is_object() &&
		    config["provider"][id]["options"].value("timeout", nlohmann::json()) == timeout["milliseconds"];
		return written ? seconds : 0;
	}
#else
	inline int AppliedOpenCodeRequestTimeoutSeconds(const nlohmann::json&, const std::vector<std::pair<std::string, std::string>>*) { return 0; }
#endif

	inline bool ValidateManifest(const nlohmann::json& manifest, std::string& error)
	{
		if (!manifest.is_object() || !manifest.contains("format") || !manifest["format"].is_number_integer() || manifest["format"] != 1 || !manifest.contains("files") || !manifest["files"].is_object() || manifest["files"].size() > kMaxFiles)
		{ error = "Central resource manifest is invalid."; return false; }
		if (manifest.contains("mcpOnly") && !manifest["mcpOnly"].is_boolean()) { error = "MCP-only metadata must be boolean."; return false; }
		if (manifest.contains("hostInstructionsOnly") && !manifest["hostInstructionsOnly"].is_boolean()) { error = "Host instruction metadata must be boolean."; return false; }
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		if (manifest.contains("openCodeCodeMode") && !manifest["openCodeCodeMode"].is_boolean()) { error = "OpenCode discovery metadata must be boolean."; return false; }
		if (manifest.contains("openCodeUamControlDeadline") && !manifest["openCodeUamControlDeadline"].is_boolean()) { error = "OpenCode UAM control deadline metadata must be boolean."; return false; }
		if (manifest.contains("openCodeRequestTimeout"))
		{
			const auto& timeout = manifest["openCodeRequestTimeout"];
			const auto valid_id = [](const nlohmann::json& id)
			{ return id.is_string() && !id.get_ref<const std::string&>().empty() && OpenCodeModelProviderId(id.get_ref<const std::string&>() + "/") == id.get_ref<const std::string&>(); };
			if (!timeout.is_object() || timeout.size() != 2 || !timeout.contains("provider") || !valid_id(timeout["provider"]) ||
			    !timeout.contains("milliseconds") || !timeout["milliseconds"].is_number_integer() || timeout["milliseconds"] < 60000 || timeout["milliseconds"] > 86400000)
			{ error = "OpenCode request timeout metadata requires a provider ID and 1 minute to 24 hours."; return false; }
		}
#endif
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		if (manifest.contains("claudeTerminalFastMode") && !manifest["claudeTerminalFastMode"].is_boolean()) { error = "Claude terminal fast-mode metadata must be boolean."; return false; }
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		if (manifest.contains("geminiThinking"))
		{
			const auto& thinking = manifest["geminiThinking"];
			if (!thinking.is_object() || thinking.size() != 3 || !thinking.contains("model") || !thinking["model"].is_string() ||
			    !thinking.contains("effort") || !thinking["effort"].is_string() || !thinking.contains("cliVersion") || !thinking["cliVersion"].is_string() ||
			    !uam::gemini::SupportsReasoningEffort(thinking["model"].get<std::string>(), thinking["effort"].get<std::string>(), thinking["cliVersion"].get<std::string>()))
			{ error = "Gemini thinking metadata requires a verified concrete model, CLI version and supported named level."; return false; }
		}
#endif
		if (manifest.dump().size() > 512 * 1024) { error = "Central resource manifest exceeds 512 KiB."; return false; }
		std::size_t total = 0;
		for (const auto& [name, entry] : manifest["files"].items())
		{
			if (!SafeRelativePath(name) || !entry.is_object() || !entry.contains("size") || !entry["size"].is_number_unsigned() || !entry.contains("digest") || !entry["digest"].is_string())
			{ error = "Central resource manifest contains an invalid file."; return false; }
			const std::uint64_t size = entry["size"].get<std::uint64_t>();
			const std::string digest = entry["digest"].get<std::string>();
			if (entry.contains("executable") && !entry["executable"].is_boolean()) { error = "Central executable metadata is invalid."; return false; }
			if (size > kMaxFileBytes || digest.size() != 16 || digest.find_first_not_of("0123456789abcdef") != std::string::npos)
			{ error = "Central resource file is too large or has an invalid checksum."; return false; }
			total += size;
		}
		if ((manifest.contains("hostInstructionFile") && !manifest["hostInstructionFile"].is_string()) || (manifest.contains("mcpServers") && !manifest["mcpServers"].is_array()))
		{ error = "Central host instructions or MCP configuration are invalid."; return false; }
		if (total > kMaxBundleBytes) { error = "Central resources exceed 32 MiB."; return false; }
		return true;
	}

	/// <summary>Immutable owned directories allow interrupted SSH uploads to resume without overwriting user files.</summary>
	inline bool Prepare(const std::filesystem::path& directory, const nlohmann::json& manifest, std::vector<std::string>& missing, std::string& error)
	{
		if (!ValidateManifest(manifest, error)) return false;
		if (directory.is_absolute() && !NoSymlinks(directory))
		{ error = PathProblem(directory, kInstalledSetupFile, {}, true); return false; }
		if (!directory.is_absolute() || directory.filename() != Digest(manifest.dump()))
		{ error = "Central resource directory does not match its manifest."; return false; }
		std::error_code ec;
		std::filesystem::create_directories(directory, ec);
		if (ec) { error = SetupWriteProblem(directory, ec); return false; }
		const std::filesystem::path owner_path = directory / "owner.json";
		const std::string serialized = manifest.dump();
		if (!std::filesystem::exists(owner_path, ec))
		{
			// A stopped initializer may leave an empty directory or private staging files.
			bool unowned_entries = false;
			for (const std::filesystem::directory_entry& entry : std::filesystem::directory_iterator(directory, ec))
			{
				const std::string name = uam::paths::Utf8PathString(entry.path().filename());
				if (name != "owner.json" && !(name.starts_with("context-settings-") && name.ends_with(".json"))) unowned_entries = true;
			}
			if (ec) { error = "Could not inspect central resource ownership."; return false; }
			// Another process may have published ownership and resources during inspection.
			if (!std::filesystem::exists(owner_path, ec))
			{
				if (ec || unowned_entries) { error = "Central resource directory belongs to different data."; return false; }
				std::filesystem::permissions(directory, std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
				if (ec) { error = "Could not secure central resource directory: " + ec.message(); return false; }
				if (!WriteRuntimeFile(owner_path, serialized, error, false)) return false;
			}
		}
		std::string owner;
		if (!ReadFile(owner_path, owner, error)) return false;
		if (owner != serialized)
		{ error = "Central resource directory belongs to different data."; return false; }

		missing.clear();
		for (const auto& [name, entry] : manifest["files"].items())
		{
			// owner.json's full ReadFile above verified directory after creation; each file checks only its own components.
			const std::filesystem::path path = directory / uam::paths::PathFromUtf8(name);
			if (!NoSymlinks(path, directory)) { error = PathProblem(path, kInstalledSetupFile); return false; }
			if (!std::filesystem::exists(path, ec)) { missing.push_back(name); continue; }
			std::string bytes;
			if (!ReadFile(path, bytes, error, directory)) return false;
			if (bytes.size() != entry["size"].get<std::size_t>() || Digest(bytes) != entry["digest"].get<std::string>())
			{ error = "Installed central resource differs from its manifest: " + name; return false; }
		}
		return true;
	}

	inline std::string EnvironmentValue(const Environment& environment, const std::string& name)
	{
		for (Environment::const_reverse_iterator entry = environment.rbegin(); entry != environment.rend(); ++entry)
			if (entry->first == name) return entry->second;
		return uam::env::GetNonEmptyString(name.c_str()).value_or("");
	}

	inline void SetEnvironment(Environment& environment, const std::string& name, const std::string& value)
	{
		std::erase_if(environment, [&](const std::pair<std::string, std::string>& entry) { return entry.first == name; });
		environment.emplace_back(name, value);
	}

	/// The UAM tool server's per-session signing key, as its MCP server entry carries it.
	inline constexpr const char* kUamControlRequestKeyEnvironment = "UAM_CONTROL_REQUEST_KEY";
	/// Provider-process variable that a generated configuration file references instead of holding the key.
	inline constexpr const char* kUamControlLaunchKeyEnvironment = "UAM_CONTROL_LAUNCH_KEY";

	/// The servers without the signing key, for a configuration copy no provider reads.
	inline nlohmann::json WithoutUamControlKeys(nlohmann::json native_servers)
	{
		for (auto& [name, server] : native_servers.items())
			if (server.contains("env") && server["env"].is_object()) server["env"].erase(kUamControlRequestKeyEnvironment);
		return native_servers;
	}

	/// Moves the signing key out of servers written to a configuration file and into the provider's own environment.
	/// The file keeps a ${kUamControlLaunchKeyEnvironment} reference, which the provider expands when it starts the
	/// server; a provider that passes its environment through instead is covered by the tool server reading that
	/// variable when the reference reaches it unexpanded.
	inline bool MoveUamControlKeysToEnvironment(nlohmann::json& native_servers, Environment& environment, std::string& error)
	{
		std::optional<std::string> moved;
		for (auto& [name, server] : native_servers.items())
		{
			if (!server.contains("env") || !server["env"].is_object() || !server["env"].contains(kUamControlRequestKeyEnvironment)) continue;
			const nlohmann::json& key = server["env"][kUamControlRequestKeyEnvironment];
			if (!key.is_string() || (moved.has_value() && *moved != key.get<std::string>()))
			{ error = "UAM tool connection settings are invalid."; return false; }
			moved = key.get<std::string>();
			server["env"][kUamControlRequestKeyEnvironment] = std::string("${") + kUamControlLaunchKeyEnvironment + "}";
		}
		if (moved.has_value()) SetEnvironment(environment, kUamControlLaunchKeyEnvironment, *moved);
		return true;
	}

	inline std::string ReplaceRoot(std::string text, const std::string& root)
	{
		std::size_t position = 0;
		while ((position = text.find("__UAM_RESOURCE_ROOT__", position)) != std::string::npos)
		{
			text.replace(position, std::string_view("__UAM_RESOURCE_ROOT__").size(), root);
			position += root.size();
		}
		return text;
	}

	/// <summary>Resolve native-owned configuration paths, bounding bytes while permitting ordinary dotfile/mount links.</summary>
	inline bool ReadNativeSettingsFile(const std::filesystem::path& path, std::string& bytes, std::string& error, const ResourceUse& use, bool workspace_file = false)
	{
		std::error_code ec;
		if (workspace_file && (std::filesystem::is_symlink(std::filesystem::symlink_status(path, ec)) || uam::paths::IsLinkOrReparsePointNoThrow(path)))
		{ error = PathProblemBehindLinkedParent(path, use); return false; }
		ec.clear();
		const auto resolved = std::filesystem::canonical(path, ec);
		if (ec)
		{
			const bool link = uam::paths::IsLinkOrReparsePointNoThrow(path);
			error = link ? std::string(use.name) + " is a link to a file that is missing or cannot be opened: " + uam::paths::Utf8PathString(path) + ". " + std::string(use.remedy)
			             : PathProblemBehindLinkedParent(path, use);
			return false;
		}
		return ReadFile(resolved, bytes, error, {}, use, path);
	}

#if UAM_ENABLE_RUNTIME_GEMINI_CLI
	inline bool ReadOptionalGeminiSettings(const std::filesystem::path& path, nlohmann::json& settings, std::string& error, bool workspace_file = false)
	{
		const ResourceUse& use = kGeminiSettingsFile;
		settings = nlohmann::json::object();
		std::error_code ec;
		if (workspace_file && !path.empty() && (std::filesystem::is_symlink(std::filesystem::symlink_status(path, ec)) || uam::paths::IsLinkOrReparsePointNoThrow(path)))
		{ error = PathProblemBehindLinkedParent(path, use); return false; }
		ec.clear();
		if (path.empty() || !std::filesystem::exists(path, ec))
		{
			if (ec) { error = PathProblemBehindLinkedParent(path, use); return false; }
			return true;
		}
		std::string bytes;
		if (!ReadNativeSettingsFile(path, bytes, error, use, workspace_file)) return false;
		settings = nlohmann::json::parse(bytes, nullptr, false, true);
		if (!settings.is_object()) { error = "Existing Gemini settings must contain a JSON object."; return false; }
		return true;
	}

	inline bool SameNativeDirectory(const std::filesystem::path& first, const std::filesystem::path& second)
	{
		if (first.empty() || second.empty()) return false;
		std::error_code ec;
		return first == second || std::filesystem::equivalent(first, second, ec);
	}

	/// <summary>Preserve native customOverrides array precedence without promoting untrusted workspace settings.</summary>
	inline bool ApplyGeminiThinking(nlohmann::json& system, const nlohmann::json& thinking,
	    const std::filesystem::path& system_path, const std::filesystem::path& workspace, Environment& environment, std::string& error)
	{
		std::string defaults_path = EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_DEFAULTS_PATH");
		if (defaults_path.empty()) defaults_path = uam::paths::Utf8PathString(system_path.parent_path() / "system-defaults.json");
		if (uam::paths::PathFromUtf8(defaults_path).is_relative()) defaults_path = uam::paths::Utf8PathString(workspace / uam::paths::PathFromUtf8(defaults_path));
		const std::string custom_home = EnvironmentValue(environment, "GEMINI_CLI_HOME");
		auto home = custom_home.empty()
		    ? uam::platform::ResolveNativeUserHomePath(EnvironmentValue(environment, "HOME"), EnvironmentValue(environment, "USERPROFILE")).value_or(std::filesystem::path{})
		    : uam::paths::PathFromUtf8(custom_home);
		if (!home.empty() && home.is_relative()) home = workspace / home;
		nlohmann::json defaults, user, project;
		if (!ReadOptionalGeminiSettings(uam::paths::PathFromUtf8(defaults_path), defaults, error) ||
		    !ReadOptionalGeminiSettings(home.empty() ? std::filesystem::path{} : home / ".gemini/settings.json", user, error) ||
		    !ReadOptionalGeminiSettings(SameNativeDirectory(workspace, home) ? std::filesystem::path{} : workspace / ".gemini/settings.json", project, error, true)) return false;
		bool trust_enabled = true;
		for (const auto* source : {&defaults, &user, &system})
		{
			if (source->contains("security") && (*source)["security"].is_object() && (*source)["security"].contains("folderTrust") &&
			    (*source)["security"]["folderTrust"].is_object() && (*source)["security"]["folderTrust"].contains("enabled"))
			{
				const auto& enabled = (*source)["security"]["folderTrust"]["enabled"];
				if (!enabled.is_boolean()) { error = "Gemini folder trust configuration is invalid."; return false; }
				trust_enabled = enabled.get<bool>();
			}
		}
		const bool forced_untrusted = thinking.value("cliVersion", "") == "0.64.0" &&
		    (EnvironmentValue(environment, "GEMINI_RESTRICTED_MODE") == "true" || EnvironmentValue(environment, "GEMINI_CLI_TRUST_WORKSPACE") == "false");
		bool trusted = !forced_untrusted && (!trust_enabled || EnvironmentValue(environment, "GEMINI_CLI_TRUST_WORKSPACE") == "true");
		bool trust_known = trusted || forced_untrusted;
		const bool project_overrides = project.contains("modelConfigs") && project["modelConfigs"].is_object() && project["modelConfigs"].contains("customOverrides");
		const bool system_overrides = system.contains("modelConfigs") && system["modelConfigs"].is_object() && system["modelConfigs"].contains("customOverrides");
		if (!trust_known && !EnvironmentValue(environment, "GEMINI_CLI_IDE_WORKSPACE_PATH").empty() &&
		    project.contains("modelConfigs") && project["modelConfigs"].is_object() && project["modelConfigs"].contains("customOverrides") &&
		    !(system.contains("modelConfigs") && system["modelConfigs"].is_object() && system["modelConfigs"].contains("customOverrides")))
		{ error = "Gemini IDE-owned workspace trust is unavailable for a thinking snapshot; use Default or native host settings."; return false; }
		if (!trust_known)
		{
			nlohmann::json folders;
			std::filesystem::path trust_path = uam::paths::PathFromUtf8(EnvironmentValue(environment, "GEMINI_CLI_TRUSTED_FOLDERS_PATH"));
			if (trust_path.empty())
			{
				if (home.empty()) { error = "The executing host's native home is unavailable for Gemini trust."; return false; }
				trust_path = thinking.value("cliVersion", "") == "0.64.0" && EnvironmentValue(environment, "SANDBOX") == "sandbox-exec"
				    ? home / ".cache/.gemini/trustedFolders.json" : home / ".gemini/trustedFolders.json";
			}
			if (trust_path.is_relative()) trust_path = workspace / trust_path;
			if (!ReadOptionalGeminiSettings(trust_path, folders, error)) return false;
			std::size_t longest = 0;
			std::map<std::string, std::string> normalized_rules;
			std::error_code ec;
			auto location = std::filesystem::weakly_canonical(workspace, ec);
			if (ec) { error = "Could not resolve Gemini workspace trust."; return false; }
			for (const auto& [name, level] : folders.items())
			{
				if (!level.is_string() || (level != "TRUST_FOLDER" && level != "TRUST_PARENT" && level != "DO_NOT_TRUST"))
				{ error = "Gemini trusted-folder configuration contains an invalid trust level."; return false; }
				auto rule = uam::paths::PathFromUtf8(name);
				if (rule.is_relative()) rule = workspace / rule;
				rule = rule.lexically_normal();
				if (rule.filename().empty() && rule.has_relative_path()) rule = rule.parent_path();
				std::string rule_key = uam::paths::Utf8PathString(rule);
#if defined(_WIN32) || defined(__APPLE__)
				// Node folds Unicode too. Do not guess case-dependent trust when that cannot be reproduced.
				const auto non_ascii = [](const std::string& value) { return std::any_of(value.begin(), value.end(), [](unsigned char ch) { return ch >= 128; }); };
				if ((non_ascii(rule_key) || non_ascii(uam::paths::Utf8PathString(location))) && project_overrides && !system_overrides)
				{ error = "Gemini workspace override trust needs explicit native trust when Unicode path case cannot be verified."; return false; }
				rule_key = uam::strings::ToLowerAscii(rule_key);
				rule = uam::paths::PathFromUtf8(rule_key);
#endif
				const std::string trust_level = level.get<std::string>();
				if (const auto prior = normalized_rules.find(rule_key); prior != normalized_rules.end() && prior->second != trust_level)
				{ error = "Gemini trusted-folder aliases have conflicting rules; resolve them before snapshotting workspace overrides."; return false; }
				normalized_rules[rule_key] = trust_level;
				auto effective = std::filesystem::weakly_canonical(level == "TRUST_PARENT" ? rule.parent_path() : rule, ec);
				if (ec) { error = "Could not resolve Gemini trusted-folder path."; return false; }
#if defined(_WIN32) || defined(__APPLE__)
				location = uam::paths::PathFromUtf8(uam::strings::ToLowerAscii(uam::paths::Utf8PathString(location)));
				effective = uam::paths::PathFromUtf8(uam::strings::ToLowerAscii(uam::paths::Utf8PathString(effective)));
#endif
				const std::string relative = uam::paths::Utf8PathString(location.lexically_relative(effective));
				if (relative.empty() || relative == ".." || relative.starts_with("../") || relative.starts_with("..\\") || (trust_known && rule_key.size() <= longest)) continue;
				longest = rule_key.size();
				trust_known = true;
				trusted = level == "TRUST_FOLDER" || level == "TRUST_PARENT";
			}
		}
		if (!trust_known && project_overrides && !system_overrides)
		{ error = "Gemini workspace trust is undecided; choose native trust before selecting a thinking level, or select Default."; return false; }

		nlohmann::json overrides = nlohmann::json::array();
		for (const auto* source : {&defaults, &user, trusted ? &project : nullptr, &system})
		{
			if (source == nullptr) continue;
			if (!source->contains("modelConfigs")) continue;
			const auto& models = (*source)["modelConfigs"];
			if (!models.is_object()) { error = "Gemini modelConfigs must be an object."; return false; }
			if (models.contains("modelIdResolutions") && !models["modelIdResolutions"].is_object())
			{ error = "Gemini modelIdResolutions must be an object."; return false; }
			if (!models.contains("customOverrides")) continue;
			if (!models["customOverrides"].is_array()) { error = "Gemini custom model overrides must be an array."; return false; }
			overrides = models["customOverrides"];
		}
		// Only the selected concrete chat model is affected; helper models and fallback routes retain native settings.
		std::string level = thinking["effort"].get<std::string>();
		std::transform(level.begin(), level.end(), level.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
		overrides.push_back({{"match", {{"model", thinking["model"]}, {"isChatModel", true}, {"overrideScope", "core"}}},
		    {"modelConfig", {{"model", thinking["model"]}, {"generateContentConfig", {{"thinkingConfig", {{"thinkingLevel", level}}}}}}}});
		// Conditional retry overrides cannot silently restore an expert-file thinking level.
		for (const bool retry : {false, true})
		{
			auto conditional = overrides.back();
			conditional["match"]["isRetry"] = retry;
			overrides.push_back(std::move(conditional));
		}
		system["modelConfigs"]["customOverrides"] = std::move(overrides);
		// Concrete choices retain their identity instead of native preview/GA alias substitution.
		system["modelConfigs"]["modelIdResolutions"][thinking["model"].get<std::string>()] = {{"default", thinking["model"]}, {"contexts", nlohmann::json::array()}};
		return true;
	}

	/// <summary>Gemini derives system defaults from the system-settings folder, so replacing that path must not move them.</summary>
	inline void PreserveGeminiSystemDefaults(const std::filesystem::path& system_path, const std::filesystem::path& workspace, Environment& environment)
	{
		std::string defaults_path = EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_DEFAULTS_PATH");
		if (defaults_path.empty()) defaults_path = uam::paths::Utf8PathString(system_path.parent_path() / "system-defaults.json");
		if (uam::paths::PathFromUtf8(defaults_path).is_relative()) defaults_path = uam::paths::Utf8PathString(workspace / uam::paths::PathFromUtf8(defaults_path));
		SetEnvironment(environment, "GEMINI_CLI_SYSTEM_DEFAULTS_PATH", defaults_path);
	}
#endif

#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
	/// <summary>Resolve expert settings only on the executing host and preserve every key except the explicit speed override.</summary>
	inline bool ApplyClaudeTerminalFastMode(const std::filesystem::path& runtime, const std::filesystem::path& workspace,
	    std::vector<std::string>& argv, bool fast, std::string& error)
	{
		std::optional<std::size_t> last;
		std::size_t count = 0;
		for (std::size_t index = 1; index < argv.size() && argv[index] != "--"; ++index)
		{
			// Structured Chat applies its negotiated, acknowledged native setting instead.
			if (argv[index] == "--input-format" || argv[index].starts_with("--input-format=")) return true;
			if (argv[index] == "--settings")
			{
				if (index + 1 == argv.size() || argv[index + 1] == "--" || argv[index + 1].starts_with("--"))
				{ error = "Claude --settings requires a JSON object or an executing-host filepath."; return false; }
				last = index; count = 2; ++index;
			}
			else if (argv[index].starts_with("--settings=")) { last = index; count = 1; }
		}
		nlohmann::json settings = nlohmann::json::object();
		if (last)
		{
			const std::string source = count == 2 ? argv[*last + 1] : argv[*last].substr(std::string_view("--settings=").size());
			if (source.empty()) { error = "Claude --settings cannot be empty."; return false; }
			std::string bytes = source;
			const std::size_t first = source.find_first_not_of(" \t\r\n");
			if (first == std::string::npos || source[first] != '{')
			{
				std::filesystem::path path = uam::paths::PathFromUtf8(source);
				if (path.is_relative()) path = workspace / path;
				if (!ReadNativeSettingsFile(path, bytes, error, kClaudeSettingsFile)) return false;
			}
			if (bytes.size() > kMaxFileBytes) { error = "Claude --settings exceeds 2 MiB."; return false; }
			settings = nlohmann::json::parse(bytes, nullptr, false);
			if (!settings.is_object()) { error = "Claude --settings must contain a valid JSON object."; return false; }
		}
		settings["fastMode"] = fast;
		const std::string snapshot = settings.dump();
		if (snapshot.size() > kMaxFileBytes) { error = "Merged Claude --settings exceeds 2 MiB."; return false; }
		const std::filesystem::path target = runtime / ("claude-settings-" + Digest(snapshot) + ".json");
		if (!WriteRuntimeFile(target, snapshot, error, false)) return false;
		const std::string path = uam::paths::Utf8PathString(target);
		if (last)
		{
			if (count == 2) argv[*last + 1] = path;
			else argv[*last] = "--settings=" + path;
		}
		else
		{
			const auto positional = std::find(argv.begin() + std::min(std::size_t{1}, argv.size()), argv.end(), "--");
			argv.insert(positional, {"--settings", path});
		}
		return true;
	}
#endif

	/// <summary>A final separator adds an empty path component without changing the workspace.</summary>
	inline std::filesystem::path NormalizedWorkspaceRoot(const std::filesystem::path& workspace)
	{
		std::filesystem::path normalized = workspace.lexically_normal();
		if (normalized.filename().empty() && normalized.has_relative_path()) normalized = normalized.parent_path();
		return normalized;
	}

	/// <summary>Reads a file whose parent folders may be links; only the file itself must not be one.</summary>
	inline bool ReadFileBehindLinkedParent(const std::filesystem::path& file, std::string& bytes, std::string& error, const ResourceUse& use)
	{
		std::error_code ec;
		const std::filesystem::path parent = std::filesystem::canonical(file.parent_path(), ec);
		if (!ec) return ReadFile(parent / file.filename(), bytes, error, {}, use, file);
		if (ReadFile(file, bytes, error, {}, use)) return true;
		error = PathProblemBehindLinkedParent(file, use);
		return false;
	}

	/// <summary>Reads a file through the real workspace path: a link above the workspace is the user's own path, while a link inside it stays refused.</summary>
	inline bool ReadWorkspaceFile(const std::filesystem::path& file, const std::filesystem::path& workspace, std::string& bytes, std::string& error, const ResourceUse& use)
	{
		std::error_code ec;
		const std::filesystem::path resolved = std::filesystem::canonical(workspace, ec);
		// A provider resolves a relative flag against its working directory, which is the workspace.
		const std::filesystem::path absolute = file.is_absolute() ? file : workspace / file;
		const std::filesystem::path relative = absolute.lexically_normal().lexically_relative(NormalizedWorkspaceRoot(workspace));
		const bool inside = !ec && !relative.empty() && *relative.begin() != "..";
		if (inside) return ReadFile(resolved / relative, bytes, error, {}, use, absolute);
		return ReadFileBehindLinkedParent(absolute, bytes, error, use);
	}

	/// <summary>Launch resources must sit directly in the named folder of this workspace's managed .UAM directory.</summary>
	inline bool IsManagedWorkspaceResource(const std::filesystem::path& directory, std::string_view folder, const std::filesystem::path& workspace)
	{
		const std::filesystem::path managed = directory.parent_path();
		return managed.filename() == folder && managed.parent_path().filename() == ".UAM" &&
		    managed.parent_path().parent_path().lexically_normal() == NormalizedWorkspaceRoot(workspace);
	}

	/// <summary>Apply session-only settings on the executing host; secrets never travel from controller to SSH.</summary>
	inline bool Apply(const std::string& provider, const std::filesystem::path& directory,
	                  const std::filesystem::path& workspace, std::vector<std::string>& argv,
	                  Environment& environment, std::string& error, const nlohmann::json& session_servers = nlohmann::json::array(),
	                  std::string* protocol_instructions = nullptr)
	{
		if (protocol_instructions) protocol_instructions->clear();
		if (argv.empty() || (provider != uam::provider_ids::kCodexCli && provider != uam::provider_ids::kClaudeCli && provider != uam::provider_ids::kGeminiCli && provider != uam::provider_ids::kOpenCodeCli && provider != uam::provider_ids::kCopilotCli && provider != uam::provider_ids::kAntigravityCli))
		{ error = "Central configuration does not support this provider."; return false; }
		if (!session_servers.is_array()) { error = "Session MCP configuration is invalid."; return false; }
		// UAM's own tool server enforces every ceiling and the user's permission rules itself (UamControlService), so
		// when UAM attaches it the provider runs its tools without a native prompt that a Plan or read-only ceiling
		// would refuse. Only the server UAM attached: a repository's own server by that name gets no such approval.
		const bool uam_control_attached = std::ranges::any_of(session_servers, [](const nlohmann::json& server)
		{ return server.is_object() && server.contains("name") && server["name"] == "uam-control"; });
		std::string owner;
		if (!ReadFile(directory / "owner.json", owner, error)) return false;
		const nlohmann::json manifest = nlohmann::json::parse(owner, nullptr, false);
		std::vector<std::string> missing;
		if (!Prepare(directory, manifest, missing, error) || !missing.empty())
		{ if (error.empty()) error = "Central resource installation is incomplete."; return false; }
		for (const auto& [name, entry] : manifest["files"].items())
		{
			std::error_code permissions_error;
			std::filesystem::perms permissions = std::filesystem::perms::owner_read | std::filesystem::perms::owner_write;
			if (entry.value("executable", false)) permissions |= std::filesystem::perms::owner_exec;
			std::filesystem::permissions(directory / uam::paths::PathFromUtf8(name), permissions, std::filesystem::perm_options::replace, permissions_error);
			if (permissions_error) { error = "Could not set central resource permissions."; return false; }
		}
		const bool mcp_only = manifest.value("mcpOnly", false);
		const bool host_instructions_only = manifest.value("hostInstructionsOnly", false);
		std::string instructions;
		if (!mcp_only && !ReadFile(directory / "AGENTS.md", instructions, error)) return false;
		const std::string root = uam::paths::Utf8PathString(directory);
		instructions = ReplaceRoot(instructions, root);
		std::error_code workspace_error;
		// Codex, OpenCode and Copilot load workspace AGENTS.md natively; a second copy only repeats context on every
		// request (and can exceed Windows argv limits for Codex's -c).
		const bool loads_agents_natively = provider == uam::provider_ids::kCodexCli || provider == uam::provider_ids::kOpenCodeCli || provider == uam::provider_ids::kCopilotCli;
		if (!mcp_only && !host_instructions_only && !loads_agents_natively && std::filesystem::exists(workspace / "AGENTS.md", workspace_error))
		{
			std::string workspace_instructions;
			if (!ReadWorkspaceFile(workspace / "AGENTS.md", workspace, workspace_instructions, error, kWorkspaceInstructions)) return false;
			instructions += "\n\nWorkspace AGENTS.md:\n" + workspace_instructions;
		}
		else if (workspace_error) { error = PathProblemBehindLinkedParent(workspace / "AGENTS.md", kWorkspaceInstructions); return false; }
		if (manifest.contains("hostInstructionFile") && !manifest["hostInstructionFile"].is_string()) { error = "Host instruction path is invalid."; return false; }
		const std::string host_file = manifest.value("hostInstructionFile", std::string{});
		if (!host_file.empty())
		{
			std::string host_instructions;
			if (!ReadFileBehindLinkedParent(uam::paths::PathFromUtf8(host_file), host_instructions, error, kHostInstructionFile)) return false;
			instructions += "\n\n" + host_instructions;
		}
		// Generated files remain private and are never written to the workspace or provider home.
		const std::filesystem::path runtime = directory / "runtime" / provider / Digest(uam::paths::Utf8PathString(workspace) + session_servers.dump() + nlohmann::json(argv).dump() + nlohmann::json(environment).dump());
		if (!NoSymlinks(runtime)) { error = PathProblem(runtime, kInstalledSetupFile, {}, true); return false; }
		std::error_code ec;
		std::filesystem::create_directories(runtime, ec);
		const std::filesystem::path instruction_path = runtime / "AGENTS.md";
		const std::filesystem::path mcp_path = runtime / "mcp.json";
		for (const std::filesystem::path& path : {instruction_path, mcp_path, runtime / "settings.json"})
			if (!NoSymlinks(path)) { error = PathProblem(path, kInstalledSetupFile); return false; }
		if (ec) { error = SetupWriteProblem(runtime, ec); return false; }
		if (!WriteRuntimeFile(instruction_path, instructions, error)) return false;
		std::vector<McpServerConfiguration> configured = uam::mcp_server_config::Parse(manifest.value("mcpServers", nlohmann::json::array()));
		// The manifest holds only this computer's servers, with host ids cleared: check paths by its native rule.
		if (!uam::mcp_server_config::NormalizeAndValidate(configured, &error, nullptr, uam::execution_hosts::kLocalHostId)) return false;
		nlohmann::json servers = uam::mcp_server_config::ResolveForWorkspace(configured, uam::paths::Utf8PathString(workspace), true, true, &error);
		if (!servers.is_array()) return false;
		for (const nlohmann::json& server : session_servers) servers.push_back(server);
		nlohmann::json native_servers = nlohmann::json::object();
		for (const nlohmann::json& server : servers)
		{
			nlohmann::json native = server;
			const std::string name = native["name"].get<std::string>();
			native.erase("name");
			for (const char* field : {"env", "headers"})
			{
				if (!native.contains(field)) continue;
				nlohmann::json entries = nlohmann::json::object();
				for (const nlohmann::json& entry : native[field]) entries[entry["name"].get<std::string>()] = entry["value"];
				native[field] = std::move(entries);
			}
			native_servers[name] = std::move(native);
		}
		// Only Copilot reads this file as written (Claude rewrites it below); the others get it without the signing key.
		// Gemini and Antigravity write their own files from native_servers with the key: no verified route lets them
		// take it from their environment (Gemini's settings expansion and its environment filtering are unverified).
		if (!WriteRuntimeFile(mcp_path, nlohmann::json{{"mcpServers", provider == uam::provider_ids::kCopilotCli ? native_servers : WithoutUamControlKeys(native_servers)}}.dump(), error)) return false;
		const std::string instruction_file = uam::paths::Utf8PathString(instruction_path);
#if UAM_ENABLE_RUNTIME_ANTIGRAVITY_CLI
		if (provider == uam::provider_ids::kAntigravityCli)
		{
			// Native --add-dir discovers this private directory without changing cwd or user configuration.
			for (nlohmann::json& server : native_servers)
			{
				if (server.contains("url"))
				{
					server["serverUrl"] = server["url"];
					server.erase("url");
				}
				server.erase("type");
			}
			const std::filesystem::path isolated_config = runtime / ".agents" / "mcp_config.json";
			if (!NoSymlinks(isolated_config)) { error = PathProblem(isolated_config, kInstalledSetupFile); return false; }
			std::filesystem::create_directories(isolated_config.parent_path(), ec);
			if (ec) { error = "Could not create private Antigravity configuration directory."; return false; }
			std::filesystem::permissions(isolated_config.parent_path(), std::filesystem::perms::owner_all, std::filesystem::perm_options::replace, ec);
			if (ec) { error = "Could not secure private Antigravity configuration directory."; return false; }
			if (!WriteRuntimeFile(isolated_config, nlohmann::json{{"mcpServers", native_servers}}.dump(), error)) return false;
			InsertLaunchOptions(argv, {"--add-dir", uam::paths::Utf8PathString(runtime)});
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		if (provider == uam::provider_ids::kClaudeCli)
		{
			if (manifest.contains("claudeTerminalFastMode") &&
			    !ApplyClaudeTerminalFastMode(runtime, workspace, argv, manifest["claudeTerminalFastMode"].get<bool>(), error)) return false;
			for (std::size_t index = 1; index + 1 < argv.size();)
			{
				if (mcp_only || (argv[index] != "--append-system-prompt-file" && argv[index] != "--append-system-prompt")) { ++index; continue; }
				std::string previous = argv[index + 1];
				if (argv[index] == "--append-system-prompt-file" && !ReadWorkspaceFile(uam::paths::PathFromUtf8(previous), workspace, previous, error, kClaudePromptFile)) return false;
				instructions += "\n\n" + previous;
				argv.erase(argv.begin() + index, argv.begin() + index + 2);
			}
			if (!WriteRuntimeFile(instruction_path, instructions, error)) return false;
			if (!mcp_only) InsertLaunchOptions(argv, {"--append-system-prompt-file", instruction_file});
			for (std::size_t index = 1; index + 1 < argv.size();)
			{
				if (argv[index] != "--mcp-config") { ++index; continue; }
				const std::string source = argv[index + 1];
				std::string content = source;
				if (!source.starts_with("{"))
					if (!ReadWorkspaceFile(uam::paths::PathFromUtf8(source), workspace, content, error, kClaudeMcpFile)) return false;
				const nlohmann::json previous = nlohmann::json::parse(content, nullptr, false);
				if (!previous.is_object() || !previous.contains("mcpServers") || !previous["mcpServers"].is_object())
				{ error = "Existing Claude MCP configuration is invalid."; return false; }
				for (const auto& [name, server] : previous["mcpServers"].items())
					if (!native_servers.contains(name)) native_servers[name] = server;
				argv.erase(argv.begin() + index, argv.begin() + index + 2);
			}
			// Claude expands ${VAR} in --mcp-config and passes its environment to stdio servers.
			if (!MoveUamControlKeysToEnvironment(native_servers, environment, error)) return false;
			if (!native_servers.empty())
			{
				if (!WriteRuntimeFile(mcp_path, nlohmann::json{{"mcpServers", native_servers}}.dump(), error)) return false;
				InsertLaunchOptions(argv, {"--mcp-config", uam::paths::Utf8PathString(mcp_path)});
			}
			// A server name alone allows all of its tools; the = form cannot take a following value into the list.
			if (uam_control_attached) InsertLaunchOptions(argv, {"--allowedTools=mcp__uam-control"});
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_CODEX_CLI
		if (provider == uam::provider_ids::kCodexCli)
		{
			#if defined(_WIN32)
			constexpr std::size_t max_instruction_bytes = 12 * 1024;
#else
			constexpr std::size_t max_instruction_bytes = 64 * 1024;
#endif
			const bool structured_setup = protocol_instructions != nullptr && std::ranges::find(argv, "app-server") != argv.end();
			if (!mcp_only && structured_setup) *protocol_instructions = instructions;
			else if (!mcp_only)
			{
				// CLI View may already carry a custom agent's developer instructions; a second value would replace
				// one of them, so fold UAM's marked value in after the central or host text. A user's own value is left as it is.
				constexpr std::string_view developer_instructions = "developer_instructions=";
				bool folded_agent = false;
				bool user_value = false;
				for (std::size_t index = 1; index + 1 < argv.size() && argv[index] != "--";)
				{
					if (argv[index] != "-c" || !argv[index + 1].starts_with(developer_instructions)) { ++index; continue; }
					const nlohmann::json previous = nlohmann::json::parse(argv[index + 1].substr(developer_instructions.size()), nullptr, false);
					if (!previous.is_string() || !previous.get_ref<const std::string&>().starts_with(kAgentInstructionsIntro)) { user_value = true; index += 2; continue; }
					instructions += "\n\n" + previous.get<std::string>();
					folded_agent = true;
					argv.erase(argv.begin() + static_cast<std::ptrdiff_t>(index), argv.begin() + static_cast<std::ptrdiff_t>(index) + 2);
				}
				// A later user value would replace the combined text, silently dropping the agent's role with it.
				if (folded_agent && user_value) { error = "A developer_instructions flag in provider settings would replace the selected agent's instructions; remove it or use Chat."; return false; }
				if (instructions.size() > max_instruction_bytes)
				{
					error = folded_agent ? "Codex instructions, including the selected agent's, are too long to launch; shorten the agent or use Chat."
					    : host_instructions_only ? "Host instructions are too long for this provider to launch; shorten them." : "Codex central instructions are too long to launch; move reference material into skills.";
					return false;
				}
				argv.insert(argv.begin() + 1, {"-c", "developer_instructions=" + TomlString(instructions)});
			}
			// Codex key -> configured name, so two names that share a key are refused instead of merged.
			std::map<std::string, std::string> codex_keys;
			std::string largest_server;
			std::size_t largest_bytes = 0;
			// Variable -> (server, value) across all servers, and UAM's own session servers, which may use UAM_ names.
			std::map<std::string, std::pair<std::string, std::string>> codex_variables;
			std::set<std::string> uam_owned_servers;
			for (const nlohmann::json& server : session_servers)
				if (server.is_object() && server.contains("name") && server["name"].is_string()) uam_owned_servers.insert(server["name"].get<std::string>());
			for (const auto& [name, server] : native_servers.items())
			{
				const std::string codex_key = CodexServerKey(name);
				if (const auto [existing, inserted] = codex_keys.emplace(codex_key, name); !inserted)
				{ error = "Codex cannot tell MCP servers '" + existing->second + "' and '" + name + "' apart. Rename one using letters, digits, '-' or '_'."; return false; }
				const std::string prefix = "mcp_servers." + codex_key + ".";
				const std::size_t arguments_before = argv.size();
				for (const auto& [key, value] : server.items())
				{
					if (key == "type")
					{
						if (value == "sse") { error = "Codex does not support SSE MCP servers; use HTTP or stdio."; return false; }
						continue;
					}
					if (key == "env")
					{
						// Codex reads each value by name from its own environment (env_vars), so no value appears on its
						// command line, which other processes can list. env_vars cannot rename a variable, so a name two
						// servers set differently, or one that would change Codex's own environment, is refused.
						std::vector<std::string> names;
						for (const auto& [variable, text] : value.items())
						{
							const std::string text_value = text.get<std::string>();
							const bool user_server = !uam_owned_servers.contains(name);
							if (user_server && IsReservedCodexVariable(variable))
							{ error = "MCP server '" + name + "' cannot set " + variable + " for Codex: Codex passes MCP variables through its own environment, so this would change Codex and its shell commands."; return false; }
							const auto [owner, first] = codex_variables.emplace(CodexVariableKey(variable), std::pair<std::string, std::string>{name, text_value});
							if (!first && owner->second.second != text_value)
							{ error = "MCP servers '" + owner->second.first + "' and '" + name + "' set " + variable + " to different values. Codex passes MCP variables by name, so they must match for Codex."; return false; }
							const std::string current = EnvironmentValue(environment, variable);
							if (user_server && first && !current.empty() && current != text_value)
							{ error = "MCP server '" + name + "' sets " + variable + ", which UAM's environment already has with another value. Codex passes MCP variables through its own environment, so use the same value, start UAM without " + variable + ", or have the server's command set it."; return false; }
							SetEnvironment(environment, variable, text_value);
							names.push_back(variable);
						}
						if (!names.empty()) argv.insert(argv.begin() + 1, {"-c", prefix + "env_vars=" + TomlValue(names)});
						continue;
					}
					if (key == "headers")
					{
						nlohmann::json variables = nlohmann::json::object();
						for (const auto& [header, text] : value.items())
						{
							const std::string variable = "UAM_CENTRAL_MCP_HEADER_" + Digest(name + header);
							SetEnvironment(environment, variable, text.get<std::string>());
							variables[header] = variable;
						}
						// One inline table: a dotted header key would keep its quote marks in the header name.
						if (!variables.empty()) argv.insert(argv.begin() + 1, {"-c", prefix + "env_http_headers=" + TomlValue(variables)});
						continue;
					}
					argv.insert(argv.begin() + 1, {"-c", prefix + key + "=" + TomlValue(value)});
				}
				std::size_t bytes = 0;
				for (std::size_t index = 1; index <= argv.size() - arguments_before; ++index) bytes += argv[index].size();
				if (bytes > largest_bytes) { largest_bytes = bytes; largest_server = name; }
			}
			if (uam_control_attached)
				argv.insert(argv.begin() + 1, {"-c", "mcp_servers." + CodexServerKey("uam-control") + ".default_tools_approval_mode=" + TomlValue("approve")});
			// Env values that used to sit in the environment block now count against the command line; refuse clearly
			// instead of an opaque launch failure, naming only the server that adds the most (never its values).
			if (!WithinCodexLaunchLimit(argv))
			{
				error = "The Codex launch command is too long for this computer" + (largest_server.empty() ? std::string(".") : "; MCP server '" + largest_server + "' adds the most.") +
				        " Shorten MCP arguments, remove servers, or shorten instructions.";
				return false;
			}
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
		if (provider == uam::provider_ids::kCopilotCli)
		{
			const std::string existing = EnvironmentValue(environment, "COPILOT_CUSTOM_INSTRUCTIONS_DIRS");
			if (!mcp_only) SetEnvironment(environment, "COPILOT_CUSTOM_INSTRUCTIONS_DIRS", uam::paths::Utf8PathString(runtime) + (existing.empty() ? "" : "," + existing));
			if (!servers.empty()) InsertLaunchOptions(argv, {"--additional-mcp-config", "@" + uam::paths::Utf8PathString(mcp_path)});
			// A server name alone allows all of its tools.
			if (uam_control_attached) InsertLaunchOptions(argv, {"--allow-tool=uam-control"});
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
		if (provider == uam::provider_ids::kOpenCodeCli)
		{
			// Resolve defaults on the executing host, preserving even an explicitly empty override.
			constexpr const char* code_mode = "OPENCODE_EXPERIMENTAL_CODE_MODE";
			if (manifest.value("openCodeCodeMode", false) && std::getenv(code_mode) == nullptr &&
			    std::ranges::none_of(environment, [code_mode](const std::pair<std::string, std::string>& entry)
			    {
#if defined(_WIN32)
				return uam::strings::EqualsIgnoreCase(entry.first, code_mode);
#else
				return entry.first == code_mode;
#endif
			    }))
				SetEnvironment(environment, code_mode, "true");
			const std::string existing = EnvironmentValue(environment, "OPENCODE_CONFIG_CONTENT");
			nlohmann::json config = existing.empty() ? nlohmann::json::object() : nlohmann::json::parse(existing, nullptr, false, true);
			if (!config.is_object()) { error = "Existing OpenCode inline configuration is invalid."; return false; }
			if (!config.contains("instructions")) config["instructions"] = nlohmann::json::array();
			if (!config["instructions"].is_array()) { error = "OpenCode instructions must be a list."; return false; }
			if (!mcp_only) config["instructions"].push_back(instruction_file);
			if (config.contains("mcp") && !config["mcp"].is_object()) { error = "OpenCode MCP settings must be an object."; return false; }
			const bool uam_control_deadline = manifest.value("openCodeUamControlDeadline", false);
			const bool inline_uam_control = config.contains("mcp") && config["mcp"].contains("uam-control");
			if (uam_control_deadline && inline_uam_control && native_servers.contains("uam-control"))
			{ error = "Existing OpenCode inline UAM control settings conflict with this launch's owned server."; return false; }
			for (const auto& [name, server] : native_servers.items())
			{
				nlohmann::json native;
				if (server.contains("command"))
				{
					std::vector<std::string> command{server["command"].get<std::string>()};
					const std::vector<std::string> args = server["args"].get<std::vector<std::string>>();
					command.insert(command.end(), args.begin(), args.end());
					native = {{"type", "local"}, {"command", command}, {"environment", server["env"]}, {"enabled", true}};
				}
				else native = {{"type", "remote"}, {"url", server["url"]}, {"headers", server["headers"]}, {"enabled", true}};
				config["mcp"][name] = std::move(native);
			}
			if (uam_control_deadline && !inline_uam_control)
			{
				// ACP supplies its real server later. Checked OpenCode 1.19.3 skips disabled static
				// entries, then uses their per-server timeout for the dynamically registered server.
				if (!native_servers.contains("uam-control"))
					config["mcp"]["uam-control"] = {{"type", "local"}, {"command", nlohmann::json::array()}, {"enabled", false}};
				// A question or approval card waits for the user: see kUamControlToolDeadlineSeconds in runner_proxy.h.
				config["mcp"]["uam-control"]["timeout"] = 7200000;
			}
			if (manifest.contains("openCodeRequestTimeout"))
			{
				const std::string id = manifest["openCodeRequestTimeout"]["provider"].get<std::string>();
				if ((config.contains("provider") && !config["provider"].is_object()) || (config.contains("provider") && config["provider"].contains(id) &&
				    (!config["provider"][id].is_object() || (config["provider"][id].contains("options") && !config["provider"][id]["options"].is_object()))))
				{ error = "OpenCode provider settings must be objects."; return false; }
				// OpenCode's option bounds a whole provider request; UAM's limit bounds inactivity. Only ever raise it:
				// a value at or below OpenCode's 5-minute default, a larger inline value or an inline `false` is kept.
				const std::int64_t requested = manifest["openCodeRequestTimeout"]["milliseconds"].get<std::int64_t>();
				const nlohmann::json* inline_timeout = config.contains("provider") && config["provider"].contains(id) && config["provider"][id].contains("options") &&
				    config["provider"][id]["options"].contains("timeout") ? &config["provider"][id]["options"]["timeout"] : nullptr;
				const bool keep_inline = inline_timeout && (*inline_timeout == false || (inline_timeout->is_number() && inline_timeout->get<double>() >= static_cast<double>(requested)));
				if (requested > kOpenCodeDefaultRequestTimeoutMilliseconds && !keep_inline)
					config["provider"][id]["options"]["timeout"] = requested;
			}
			SetEnvironment(environment, "OPENCODE_CONFIG_CONTENT", config.dump());
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		if (provider == uam::provider_ids::kGeminiCli)
		{
			nlohmann::json config = nlohmann::json::object();
			std::string existing = EnvironmentValue(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH");
			if (existing.empty())
			{
#if defined(_WIN32)
				existing = "C:\\ProgramData\\gemini-cli\\settings.json";
#elif defined(__APPLE__)
				existing = "/Library/Application Support/GeminiCli/settings.json";
#else
				existing = "/etc/gemini-cli/settings.json";
#endif
			}
			if (uam::paths::PathFromUtf8(existing).is_relative()) existing = uam::paths::Utf8PathString(workspace / uam::paths::PathFromUtf8(existing));
			if (!ReadOptionalGeminiSettings(uam::paths::PathFromUtf8(existing), config, error)) return false;
			if (manifest.contains("geminiThinking"))
			{
				const std::string executable = uam::strings::ToLowerAscii(uam::paths::Utf8PathString(uam::paths::PathFromUtf8(argv.front()).filename()));
				if (executable != "gemini" && executable != "gemini.cmd" && executable != "gemini.exe" && executable != "gemini.ps1")
				{ error = "Gemini thinking requires the direct native Gemini CLI command; a shell or custom wrapper can change host trust after snapshot preparation."; return false; }
				if (!ApplyGeminiThinking(config, manifest["geminiThinking"], uam::paths::PathFromUtf8(existing), workspace, environment, error)) return false;
			}
			if ((config.contains("context") && !config["context"].is_object()) || (config.contains("mcpServers") && !config["mcpServers"].is_object()))
			{ error = "Gemini context and MCP settings must be objects."; return false; }
			if (!mcp_only)
			{
				config["context"]["loadMemoryFromIncludeDirectories"] = true;
				// Gemini walks up from an include directory to its git root, which would also load the bundle's own AGENTS.md.
				const std::filesystem::path memory_boundary = runtime / ".git";
				if (!NoSymlinks(memory_boundary)) { error = PathProblem(memory_boundary, kInstalledSetupFile, {}, true); return false; }
				std::filesystem::create_directories(memory_boundary, ec);
				if (ec) { error = "Could not create the private memory boundary."; return false; }
			}
			if (!mcp_only)
			{
				// Add AGENTS.md without replacing the user's configured memory filenames.
				nlohmann::json names = config.value("context", nlohmann::json::object()).value("fileName", nlohmann::json("GEMINI.md"));
				std::vector<std::filesystem::path> memory_sources;
				const std::string custom_home = EnvironmentValue(environment, "GEMINI_CLI_HOME");
				auto home = custom_home.empty()
				    ? uam::platform::ResolveNativeUserHomePath(EnvironmentValue(environment, "HOME"), EnvironmentValue(environment, "USERPROFILE")).value_or(std::filesystem::path{})
				    : uam::paths::PathFromUtf8(custom_home);
				if (!home.empty() && home.is_relative()) home = workspace / home;
				if (!home.empty()) memory_sources.push_back(home / ".gemini/settings.json");
				if (!SameNativeDirectory(workspace, home)) memory_sources.push_back(workspace / ".gemini/settings.json");
				for (const std::filesystem::path& source : memory_sources)
				{
					std::error_code source_error;
					if (!std::filesystem::exists(source, source_error)) continue;
					std::string bytes;
					if (!ReadNativeSettingsFile(source, bytes, error, kGeminiSettingsFile, source == workspace / ".gemini/settings.json")) return false;
					const nlohmann::json source_settings = nlohmann::json::parse(bytes, nullptr, false, true);
					if (!source_settings.is_object()) { error = "Existing Gemini memory settings are invalid."; return false; }
					if (source_settings.contains("context") && source_settings["context"].is_object() && source_settings["context"].contains("fileName")) names = source_settings["context"]["fileName"];
				}
				if (config.contains("context") && config["context"].is_object() && config["context"].contains("fileName")) names = config["context"]["fileName"];
				if (names.is_string()) names = nlohmann::json::array({names});
				if (!names.is_array()) { error = "Gemini context filenames are invalid."; return false; }
				if (host_instructions_only)
				{
					// Listing AGENTS.md would also load the workspace's files, so use a name Gemini already reads.
					if (names.empty()) names.push_back("GEMINI.md");
					const std::string context_name = names.front().is_string() ? names.front().get<std::string>() : std::string{};
					if (!SafeRelativePath(context_name) || context_name.find_first_of("/\\") != std::string::npos) { error = "Gemini context filenames are invalid."; return false; }
					// The runtime AGENTS.md is already loaded when that name is listed; a second copy would repeat the text.
					if (std::find(names.begin(), names.end(), nlohmann::json("AGENTS.md")) == names.end())
					{
						const std::filesystem::path context_path = runtime / uam::paths::PathFromUtf8(context_name);
						if (!NoSymlinks(context_path)) { error = PathProblem(context_path, kInstalledSetupFile); return false; }
						if (!WriteRuntimeFile(context_path, instructions, error)) return false;
					}
				}
				else if (std::find(names.begin(), names.end(), nlohmann::json("AGENTS.md")) == names.end()) names.push_back("AGENTS.md");
				config["context"]["fileName"] = names;
			}
			for (const auto& [name, server] : native_servers.items())
			{
				nlohmann::json native = server;
				if (native.contains("type")) { native.erase("type"); if (server["type"] == "http") { native["httpUrl"] = native["url"]; native.erase("url"); } }
				if (uam_control_attached && name == "uam-control") native["trust"] = true;
				config["mcpServers"][name] = std::move(native);
			}
			const std::string snapshot = config.dump();
			if (snapshot.size() > kMaxFileBytes) { error = "Merged Gemini settings exceed 2 MiB."; return false; }
			const std::filesystem::path settings = runtime / ("gemini-settings-" + Digest(snapshot) + ".json");
			if (!WriteRuntimeFile(settings, snapshot, error, false)) { error = "Could not install immutable Gemini configuration. " + error; return false; }
			PreserveGeminiSystemDefaults(uam::paths::PathFromUtf8(existing), workspace, environment);
			SetEnvironment(environment, "GEMINI_CLI_SYSTEM_SETTINGS_PATH", uam::paths::Utf8PathString(settings));
			if (!mcp_only) InsertLaunchOptions(argv, {"--include-directories", uam::paths::Utf8PathString(runtime)});
		}
		else
#endif
		{ error = "Central configuration does not support this provider."; return false; }
		return true;
	}
}
