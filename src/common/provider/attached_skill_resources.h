#pragma once

#include "common/models/app_models.h"

#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace uam::attached_skills
{
	/// <summary>Identifies captured skill bytes inside the immutable logical prompt.</summary>
	struct Span
	{
		std::size_t offset = 0;
		std::size_t length = 0;
		std::string digest;
		std::string title;
		/// <summary>The block replaced the user's inline skill token, so its wire reference stays in that sentence.</summary>
		bool inline_reference = false;
		bool operator==(const Span&) const = default;
	};

	/// <summary>Second line of a captured block that names the skill's slash command.</summary>
	inline constexpr std::string_view kCommandLinePrefix = "Command: /";
	/// <summary>The captured command (without its slash), or empty for blocks captured before commands were recorded.</summary>
	std::string CommandFromBlock(std::string_view captured_block);
	/// <summary>Byte ranges of each attached skill's first unclaimed inline `/command` token in authored text, in skill order; npos when absent.</summary>
	struct InlineToken
	{
		std::size_t offset = std::string::npos;
		std::size_t length = 0;
	};
	/// <remarks>Authored text ends at the first quoted reference snapshot the composer appended; nothing from there on is searched.</remarks>
	std::vector<InlineToken> FindInlineTokens(std::string_view text, const std::vector<std::string>& commands);
	/// <summary>Stands in for an inline token whose captured block is delivered elsewhere in the same prompt, so no raw `/command` reaches the provider.</summary>
	std::string TokenPointer(std::string_view captured_block, bool given_above);

	Span Capture(std::size_t offset, std::string_view captured_block);
	void Shift(std::vector<Span>& spans, std::size_t amount);
	bool Validate(std::string_view prompt, const std::vector<Span>& spans, std::string& error);
	/// <summary>Publishes captured bytes only, then renders ordinary native file references.</summary>
	bool Prepare(const std::filesystem::path& data_root, const ExecutionHost& host,
	             const std::string& workspace, const std::string& prompt,
	             const std::vector<Span>& spans, std::string& wire_prompt,
	             std::string& error, std::stop_token stop = {});
}
