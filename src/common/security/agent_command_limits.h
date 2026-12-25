#pragma once

// Per-command limits from a custom agent file (allowCommands / denyCommands). They are a ceiling: every permission
// level, YOLO included, checks them before user rules, AI review or automatic approval, and no answer can approve
// a command outside them. They reuse the user command-rule pattern syntax and matcher (command_rules.h).
//
// Kept free of JSON, provider and platform types so it can be tested in isolation.

#include "common/security/command_rules.h"

#include <string>
#include <string_view>
#include <vector>

namespace uam::agent_command_limits
{

inline constexpr std::size_t kMaxPatterns = 32;
/// Caller layers a delegated run can carry (its callers' own limits and theirs); bounded so ledgers stay small.
inline constexpr std::size_t kMaxLayers = 8;

/// <summary>One agent's limits. Empty lists mean "no limit" for that side. A pattern can be a ready-made group (@git-read).</summary>
struct Limits
{
	std::vector<std::string> allow;
	std::vector<std::string> deny;
	bool Empty() const { return allow.empty() && deny.empty(); }
	bool operator==(const Limits&) const = default;
};

/// <summary>Why a pattern cannot be stored, or empty. Same rules as a user command rule with that action.</summary>
inline std::string PatternError(std::string_view pattern, bool allow)
{
	command_rules::Rule rule;
	rule.id = "agent";
	rule.action = allow ? command_rules::Action::Allow : command_rules::Action::Deny;
	rule.tool = command_rules::Tool::Command;
	rule.pattern = std::string(pattern);
	return command_rules::ValidationError(rule);
}

/// <summary>Why a list cannot be stored, or empty: 1-32 distinct valid patterns.</summary>
inline std::string ListError(const std::vector<std::string>& patterns, bool allow)
{
	const std::string_view field = allow ? "allowCommands" : "denyCommands";
	if (patterns.empty()) return std::string(field) + ": list at least one pattern (use denyCommands: [\"**\"] to refuse every command).";
	if (patterns.size() > kMaxPatterns) return std::string(field) + ": at most 32 patterns.";
	for (std::size_t index = 0; index < patterns.size(); ++index)
	{
		if (const std::string error = PatternError(patterns[index], allow); !error.empty()) return std::string(field) + ": " + patterns[index] + ": " + error;
		for (std::size_t other = 0; other < index; ++other)
			if (patterns[other] == patterns[index]) return std::string(field) + ": " + patterns[index] + " is listed twice.";
	}
	return {};
}

/// <summary>Whether the layer refuses every command (a bare `**` deny pattern).</summary>
inline bool DeniesEveryCommand(const Limits& limits)
{
	for (const std::string& pattern : limits.deny)
	{
		const std::vector<command_rules::detail::Word> words = command_rules::detail::PatternWords(pattern);
		if (words.size() == 1 && command_rules::detail::IsSpan(words.front())) return true;
	}
	return false;
}

struct Verdict
{
	bool allowed = true;
	std::string reason;
};

/// <summary>Checks one typed native command against every layer (the agent's own limits and those it inherited from
/// its callers). A deny pattern that matches, or might match once the shell expands the command, refuses; with an allow
/// list, only a command that one allow pattern definitely matches (a plain single command, as for allow rules) passes;
/// a command UAM cannot see or cannot resolve is refused whenever any limit exists.</summary>
inline Verdict Check(const std::vector<Limits>& layers, std::string_view command)
{
	bool limited = false;
	for (const Limits& layer : layers) limited = limited || !layer.Empty();
	if (!limited) return {};
	const auto refuse = [](std::string reason) { return Verdict{false, std::move(reason)}; };
	if (command.find_first_not_of(" \t\r\n") == std::string_view::npos || command.size() > command_rules::kMaxCommandBytes)
		return refuse("This agent's command limits refuse a command UAM cannot read.");
	command_rules::detail::CommandView view;
	command_rules::detail::Collect(command, view, 0);
	for (const Limits& layer : layers)
	{
		if (layer.Empty()) continue;
		if (DeniesEveryCommand(layer)) return refuse("This agent's command limits refuse every command.");
		if (view.unresolved) return refuse("UAM cannot tell exactly what this command runs, so this agent's command limits refuse it.");
		for (const std::string& pattern : layer.deny)
		{
			const std::vector<command_rules::detail::Word> words = command_rules::detail::PatternWords(pattern);
			if (command_rules::detail::DenyPatternMatches(words, view) == command_rules::detail::kNoMatch) continue;
			const command_rules::detail::CommandGroupName* group = command_rules::detail::PatternGroup(words);
			return refuse("This agent's command limits deny " + (group != nullptr ? std::string(group->label) : "`" + pattern + "` commands") + ".");
		}
		if (!layer.allow.empty() && std::none_of(layer.allow.begin(), layer.allow.end(), [&](const std::string& pattern)
		    { return command_rules::detail::AllowPatternMatches(command_rules::detail::PatternWords(pattern), command); }))
			return refuse("This agent's command limits allow only the commands its file lists, one plain command at a time.");
	}
	return {};
}

} // namespace uam::agent_command_limits
