#pragma once

#include "common/security/command_rules.h"
#include "common/security/read_only_command.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <array>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

namespace uam::command_safety
{

enum class Tier
{
	Off,
	AcceptEdits,
	AiReview,
	Yolo
};

enum class RiskLevel
{
	Allowed,
	Warn,
	WarnHigh
};

inline Tier ParseTier(std::string_view value)
{
	const std::string normalized = uam::strings::ToLowerAscii(uam::strings::Trim(value));
	if (normalized == "off") return Tier::Off;
	if (normalized == "acceptedits") return Tier::AcceptEdits;
	if (normalized == "aireview" || normalized == "low" || normalized == "medium" || normalized == "high") return Tier::AiReview;
	if (normalized == "yolo") return Tier::Yolo;
	return Tier::Off;
}

inline std::string TierName(Tier tier)
{
	if (tier == Tier::Off) return "off";
	if (tier == Tier::AcceptEdits) return "acceptEdits";
	if (tier == Tier::AiReview) return "aiReview";
	if (tier == Tier::Yolo) return "yolo";
	return "off";
}

inline std::string NormalizeTier(std::string_view value)
{
	return TierName(ParseTier(value));
}

/// <summary>The permission level name the composer shows for a tier.</summary>
inline std::string TierDisplayName(std::string_view value)
{
	const Tier tier = ParseTier(value);
	if (tier == Tier::AcceptEdits) return "Accept Edits";
	if (tier == Tier::AiReview) return "AI Review";
	if (tier == Tier::Yolo) return "YOLO";
	return "Default";
}

inline std::string RiskLevelName(RiskLevel risk)
{
	if (risk == RiskLevel::Allowed) return "allowed";
	if (risk == RiskLevel::WarnHigh) return "warn_high";
	return "warn";
}

inline bool ContainsAny(std::string_view value, const auto& needles)
{
	for (std::string_view needle : needles)
	{
		if (value.find(needle) != std::string_view::npos) return true;
	}
	return false;
}

/// <summary>Shell startup files: writing one runs code in every later shell, so no automatic path may approve it.</summary>
inline constexpr auto kShellStartupFiles = std::to_array<std::string_view>({
	".bashrc", ".bash_profile", ".bash_login", ".bash_logout", ".profile", ".zshrc", ".zshenv", ".zprofile", ".zlogin", ".zlogout",
	".cshrc", ".tcshrc", ".kshrc", ".mkshrc", "config.fish", "microsoft.powershell_profile.ps1", "profile.ps1",
});

inline bool IsShellStartupFile(const std::filesystem::path& path)
{
	const std::string name = uam::strings::ToLowerAscii(read_only_detail::Utf8Text(path.filename()));
	return std::ranges::find(kShellStartupFiles, name) != kShellStartupFiles.end();
}

/// <summary>Whether a package manager call starting at words[start] installs, updates or publishes packages, which downloads
/// and runs third-party code. The verb can follow options (`npm --prefix app install`) and a group (`uv pip install`).</summary>
inline bool InstallsPackages(const std::vector<command_rules::detail::Word>& words, std::size_t start)
{
	namespace parser = command_rules::detail;
	// npm accepts the short and misspelled forms of its own verbs too.
	constexpr auto installs = std::to_array<std::string_view>({"install", "i", "add", "ci", "update", "upgrade", "get", "publish", "exec", "dlx", "x", "up", "in", "ins", "inst", "insta", "instal",
		"isnt", "isnta", "isntal", "isntall", "ic", "clean-install", "install-clean", "isntall-clean", "it", "install-test", "cit", "install-ci-test", "udpate"});
	if (words.size() == start + 1) return parser::OneOf(parser::ProgramName(words[start].text), {"yarn", "bundle"}); // Both install when nothing else is named.
	std::size_t own = 0;
	for (std::size_t next = start + 1; next < words.size();)
	{
		const std::vector<parser::CommandWord> verbs = parser::CommandWords(words, next, own);
		next = words.size();
		for (const parser::CommandWord& verb : verbs)
		{
			const std::string text = parser::LowerText(words[verb.at].text);
			if (std::ranges::find(installs, text) != installs.end()) return true;
			if (!verb.certain || (!text.starts_with('+') && !parser::OneOf(text, {"pip", "tool", "self", "global", "workspace"}))) continue; // cargo +nightly install
			next = verb.at + 1;
			own = text == "workspace" ? 1 : 0; // yarn workspace <name> add
		}
	}
	return false;
}

/// <summary>Admitted literal reads are Allowed. Chaining, redirection, network, deletion, shells, interpreters,
/// unadmitted VCS commands, paths outside the workspace and programs only known at run time are WarnHigh and always go to
/// the user; other commands are Warn and may go to the AI reviewer. Programs are found by the reading the permission rules
/// use (command_rules.h), so both see the same quoted, wrapped and nested programs.</summary>
inline RiskLevel ClassifyCommand(std::string_view command, const ReadScope& scope)
{
	namespace parser = command_rules::detail;
	if (IsReadOnlyCommand(command, scope)) return RiskLevel::Allowed;
	const std::string normalized = uam::strings::ToLowerAscii(uam::strings::Trim(command));
	if (normalized.empty()) return RiskLevel::WarnHigh;

	constexpr auto high_risk = std::to_array<std::string_view>({
		"&&", "||", ";", "|", "&", "\n", "\r", "$(", "`", ">", "<", "://",
	});
	if (ContainsAny(normalized, high_risk) || ContainsAny(normalized, kShellStartupFiles)) return RiskLevel::WarnHigh;

	const parser::Lexed lexed = parser::Lex(command);
	for (const std::vector<parser::Word>& segment : lexed.segments)
	{
		for (const parser::Word& word : segment)
		{
			const std::string text = parser::LowerText(word.text);
			if (text.find("://") != std::string::npos || ContainsAny(text, kShellStartupFiles)) return RiskLevel::WarnHigh;
			// Home, absolute, parent and drive paths leave the workspace, also inside a quoted word.
			for (std::size_t begin = text.find_first_not_of(" \t\"'"); begin != std::string::npos; begin = text.find_first_not_of(" \t\"'", begin))
			{
				const std::size_t end = std::min(text.find_first_of(" \t", begin), text.size());
				const std::string_view part = std::string_view(text).substr(begin, end - begin);
				if (part.starts_with('/') || part.starts_with('~') || part.find("..") != std::string_view::npos ||
				    part.find("=~") != std::string_view::npos || (part.size() > 1 && part[1] == ':')) return RiskLevel::WarnHigh;
				begin = end;
			}
		}
	}

	parser::CommandView view;
	parser::Collect(command, view, 0);
	if (view.unresolved || view.invocations.empty()) return RiskLevel::WarnHigh;
	constexpr auto high_risk_executables = std::to_array<std::string_view>({
		// Shells, interpreters and indirection.
		"bash", "sh", "zsh", "dash", "ksh", "csh", "tcsh", "fish", "nu", "cmd", "powershell", "pwsh", "wsl",
		"python", "python2", "python3", "py", "node", "nodejs", "deno", "bun", "bunx", "npx", "uvx", "pipx", "perl", "ruby", "php", "lua", "tclsh", "rscript",
		"osascript", "awk", "gawk", "sed", "env", "xargs", "eval", "exec", "source", "find", "nohup", "open", "start", "start-process",
		"invoke-expression", "iex", "invoke-command", "sudo", "su", "doas", "runas",
		// Network.
		"curl", "wget", "ssh", "scp", "sftp", "rsync", "nc", "ncat", "netcat", "telnet", "ftp", "gh",
		"invoke-webrequest", "iwr", "invoke-restmethod", "irm",
		// Deletion and ownership.
		"rm", "rmdir", "rd", "del", "erase", "remove-item", "ri", "shred", "unlink", "diskpart", "format", "mkfs", "dd", "chmod", "chown",
		// Unadmitted version-control commands can push, rewrite history or run repository hooks.
		"git", "svn",
	});
	// A reader the filter knows but did not admit failed its scope or option check (a link out of the workspace, say).
	constexpr auto readers = std::to_array<std::string_view>({"cat", "ls", "grep", "head", "tail", "wc", "stat", "file", "which", "where", "type", "get-content", "gc"});
	constexpr auto package_managers = std::to_array<std::string_view>({
		"npm", "pnpm", "yarn", "pip", "pip3", "uv", "poetry", "gem", "bundle", "cargo", "go", "brew", "apt", "apt-get", "dnf", "yum", "choco", "winget", "composer",
	});
	for (const parser::Invocation& invocation : view.invocations)
	{
		if (invocation.position == parser::Position::Possible) continue;
		const std::vector<parser::Word>& words = view.segments[invocation.segment];
		const std::string name = parser::ProgramName(words[invocation.start].text);
		// python3.12, perl5.36, node22: versioned interpreters match their base name.
		const std::string_view base_name = std::string_view(name).substr(0, name.find_last_not_of("0123456789.") + 1);
		const auto listed = [&](const auto& names) { return std::ranges::find(names, name) != names.end() || std::ranges::find(names, base_name) != names.end(); };
		if (listed(high_risk_executables) || listed(readers) || parser::ReadVcsCommand(words, invocation.start).program != parser::VcsProgram::None) return RiskLevel::WarnHigh;
		if (listed(package_managers) && InstallsPackages(words, invocation.start)) return RiskLevel::WarnHigh;
	}
	return RiskLevel::Warn;
}

inline bool WorkspaceIsVersionControlled(const std::filesystem::path& workspace)
{
	if (workspace.empty()) return false;
	std::error_code ec;
	return std::filesystem::exists(workspace / ".git", ec) || std::filesystem::exists(workspace / ".svn", ec);
}

/// <summary>AI Review always needs a decision from the reviewer or the user.</summary>
inline bool RequiresApproval(Tier tier)
{
	return tier == Tier::AiReview;
}

/// <summary>High-risk requests skip the AI reviewer: only the user may approve them.</summary>
inline bool RequiresUserDecision(Tier tier, RiskLevel risk)
{
	return tier == Tier::AiReview && risk == RiskLevel::WarnHigh;
}

} // namespace uam::command_safety
