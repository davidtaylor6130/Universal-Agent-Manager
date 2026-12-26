#pragma once

#include "common/utils/range_utils.h"
#include "common/utils/string_utils.h"

#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace uam::codex
{
	/// Oldest Codex whose thread start/resume schema verifies UAM Control's per-thread configuration.
	inline constexpr char kUamControlMinimumVersion[] = "0.159.2";

	/// <summary>Only recognized native reviewer values can suppress UAM fallback review.</summary>
	inline std::string NormalizeApprovalsReviewer(std::string_view value)
	{
		const std::string_view trimmed = uam::strings::TrimAsciiView(value);
		if (trimmed == "guardian_subagent") return "auto_review";
		return trimmed == "user" || trimmed == "auto_review" ? std::string(trimmed) : std::string{};
	}

	inline constexpr auto kServiceTiers = std::to_array<std::string_view>({
	    "fast",
	    "flex",
	});

	template <std::size_t N> inline bool IsAllowedOption(std::string_view value, const std::array<std::string_view, N>& allowed_values)
	{
		return uam::ranges::Contains(allowed_values, value);
	}

	template <std::size_t N> inline std::string NormalizeAllowedOption(std::string_view value, const std::array<std::string_view, N>& allowed_values)
	{
		const std::string_view trimmed = uam::strings::TrimAsciiView(value);
		const std::optional<std::string_view> allowed_value = uam::strings::FindEqualIgnoreCase(allowed_values, trimmed);
		return allowed_value ? std::string(*allowed_value) : std::string();
	}

	/// <summary>Any provider's level name in canonical form, or empty when its shape is not safe for command arguments and
	/// a quoted Codex configuration value. Which levels a model offers is the provider's advertised list, not this check.</summary>
	inline std::string NormalizeReasoningEffort(std::string_view value)
	{
		const std::string_view trimmed = uam::strings::TrimAsciiView(value);
		const std::string effort = uam::strings::ToLowerAscii(trimmed);
		return effort.size() > 32 || effort.starts_with('-') || effort.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789._-") != std::string::npos ? std::string{} : effort;
	}

	inline bool IsReasoningEffort(std::string_view value)
	{
		return !value.empty() && NormalizeReasoningEffort(value) == value;
	}

	inline bool IsServiceTier(std::string_view value)
	{
		return IsAllowedOption(value, kServiceTiers);
	}

	inline std::string NormalizeServiceTier(std::string_view value)
	{
		return NormalizeAllowedOption(value, kServiceTiers);
	}
} // namespace uam::codex
