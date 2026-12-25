#pragma once

#include <string>
#include <string_view>

#include <nlohmann/json_fwd.hpp>

// What a diagnostic line may say about text UAM did not write. The log writer applies Text to every line, so a new
// caller is covered without asking; Outline and FailureLines keep more of what a diagnosis needs.
namespace uam::log_redaction
{
	inline constexpr std::string_view kCredential = "[credential]";

	enum class Payload
	{
		Protocol,
		Error, ///< An error object: its own message fields are the cause, so they stay.
	};

	/// <summary>Describes a protocol payload without its content: "bytes=N", then allowlisted ids, states, codes and
	/// settings by path, and how many entries its lists hold (for example "bytes=5120 model=gpt-5 thread.id=abc thread.turns=12").
	/// Any other field is left out, so a field a provider adds later is not logged by accident.</summary>
	std::string Outline(const nlohmann::json& value, Payload payload = Payload::Protocol);

	/// <summary>The text with every secret typed into UAM scrubbed, every JSON or object dump replaced by its outline or byte
	/// count, and credentials (Authorization values, key, token and password values, URL sign-in and query parts, known key
	/// formats) masked. Applying it again changes nothing.</summary>
	std::string Text(std::string_view text);

	/// <summary>A process's error output reduced to the lines that state a failure, each bounded, plus the number of
	/// lines left out. Tools also print the text they worked on, which stays out of the log.</summary>
	std::string FailureLines(std::string_view output);
}
