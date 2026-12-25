#include "common/utils/log_redaction.h"

#include "common/secrets/secret_redactor.h"
#include "common/utils/range_utils.h"
#include "common/utils/string_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <utility>
#include <vector>

namespace uam::log_redaction
{
	namespace
	{
		constexpr std::size_t kMaxIdentifierBytes = 200;
		constexpr std::size_t kMaxErrorTextBytes = 240;
		constexpr std::size_t kMaxFailureLineBytes = 200;
		constexpr std::size_t kMaxDumpDepth = 64; ///< Parsing and printing recurse, so a deeper dump is only measured.

		// Values UAM or a provider's protocol chose. A string prints only while it looks like an identifier.
		constexpr auto kValueFields = std::to_array<std::string_view>({
		    "action", "approvalPolicy", "approvalsReviewer", "behavior", "currentModeId", "currentModelId", "decision", "effort", "event",
		    "event_id", "httpStatusCode", "id", "isRetryable", "is_error", "itemId", "jsonrpc", "kind", "loadSession", "messageID", "messageId", "method",
		    "modeId", "model", "modelId", "modelProvider", "modelReviewCompleted", "networkAccess", "optionId", "outcome", "parentID", "parent_tool_use_id",
		    "protocolVersion", "providerID", "reasoningEffort", "requestId", "requestedModelId", "request_id", "reviewerProviderId", "ruleId", "sandbox",
		    "serviceTier", "sessionID", "sessionId", "sessionUpdate", "session_id", "source", "status", "statusCode", "stopReason", "stop_reason", "subtype",
		    "syscall", "threadId", "tool_use_id", "toolCallId", "turnId", "type", "uuid", "version", "willRetry",
		});
		constexpr auto kObjectFields = std::to_array<std::string_view>({
		    "agentCapabilities", "agentInfo", "collaborationMode", "data", "error", "httpConnectionFailed", "item", "message", "models", "modes",
		    "nativeError", "outcome", "params", "request", "response", "responseStreamConnectionFailed", "responseStreamDisconnected",
		    "responseTooManyFailedAttempts", "result", "sandbox", "serverInfo", "settings", "thread", "toolCall", "turn", "update",
		});
		// Conversation content: a list or map prints how many entries it holds, a string its size.
		constexpr auto kCountedFields = std::to_array<std::string_view>({
		    "answer", "answers", "authMethods", "availableModels", "availableModes", "configOptions", "content", "input", "items", "messages", "options", "prompt",
		    "questions", "tools", "turns",
		});
		// Only an error object's own fields: elsewhere "code" can be a sign-in code and "message" a reply.
		constexpr auto kErrorTextFields = std::to_array<std::string_view>({"cause", "code", "detail", "details", "error", "message", "name", "reason"});

		bool IsIdentifier(std::string_view value)
		{
			return !value.empty() && value.size() <= kMaxIdentifierBytes && std::ranges::all_of(value, [](char c)
			{
				return uam::strings::IsAsciiAlnum(static_cast<unsigned char>(c)) || uam::strings::Contains("-_.:/@+", c);
			});
		}

		std::string Bytes(std::size_t count, std::string_view what = {})
		{
			return "[" + std::to_string(count) + " bytes" + std::string(what) + "]";
		}

		void AppendField(std::string& out, const std::string& path, std::string_view value)
		{
			out.append(" ").append(path).append("=").append(value);
		}

		void AppendFields(std::string& out, const std::string& prefix, const nlohmann::json& object, Payload payload, int depth)
		{
			for (const auto& [key, value] : object.items())
			{
				const std::string path = prefix + key;
				if (value.is_string())
				{
					const std::string& text = value.get_ref<const std::string&>();
					if (uam::ranges::Contains(kValueFields, key)) AppendField(out, path, IsIdentifier(text) ? text : Bytes(text.size()));
					else if (uam::ranges::Contains(kCountedFields, key)) AppendField(out, path, Bytes(text.size()));
					else if (key == "error" || (payload == Payload::Error && uam::ranges::Contains(kErrorTextFields, key)))
						AppendField(out, path, "\"" + Text(uam::strings::TrimAndElide(text, kMaxErrorTextBytes)) + "\"");
				}
				else if (value.is_primitive())
				{
					if (!value.is_null() && (uam::ranges::Contains(kValueFields, key) || (payload == Payload::Error && key == "code"))) AppendField(out, path, value.dump());
				}
				else if (value.is_object() && depth > 0 && uam::ranges::Contains(kObjectFields, key))
					AppendFields(out, path + ".", value, key == "error" ? Payload::Error : payload, depth - 1);
				else if (uam::ranges::Contains(kCountedFields, key)) AppendField(out, path, std::to_string(value.size()));
			}
		}

		std::size_t SkipSpace(std::string_view text, std::size_t at)
		{
			while (at < text.size() && uam::strings::IsAsciiSpace(static_cast<unsigned char>(text[at]))) ++at;
			return at;
		}

		bool IsNameChar(char c)
		{
			return uam::strings::IsAsciiAlnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '.';
		}

		enum class Dump
		{
			None,
			Json,
			Escaped, ///< JSON quoted inside another string.
			Debug, ///< A language's own object notation, such as { name: 'value' }.
		};

		// How the object or list opening at `at` is written; an ordinary bracketed tag is not one.
		Dump DumpAt(std::string_view text, std::size_t at)
		{
			std::size_t next = at;
			while (next < text.size() && text[next] == '[') next = SkipSpace(text, next + 1);
			if (next >= text.size()) return Dump::None;
			if (next > at && text[next] == '"') return Dump::Json;
			if (text[next] != '{') return Dump::None;
			next = SkipSpace(text, next + 1);
			if (next >= text.size()) return Dump::None;
			if (text[next] == '"') return Dump::Json;
			if (text[next] == '\\') return Dump::Escaped;
			if (text[next] == '\'') return Dump::Debug;
			const std::size_t name = next;
			while (next < text.size() && IsNameChar(text[next])) ++next;
			next = next > name ? SkipSpace(text, next) : text.size();
			return next < text.size() && text[next] == ':' ? Dump::Debug : Dump::None;
		}

		struct DumpSpan
		{
			std::size_t end = 0; ///< One past the closing bracket; the end of the text when a cut dump never closes.
			std::size_t depth = 0;
		};

		DumpSpan MeasureDump(std::string_view text, std::size_t at, Dump dump)
		{
			if (dump == Dump::Escaped) return {text.size(), 0};
			std::size_t depth = 0;
			std::size_t deepest = 0;
			char quote = '\0';
			for (std::size_t index = at; index < text.size(); ++index)
			{
				const char c = text[index];
				if (c == '\\') ++index;
				else if (quote != '\0')
				{
					if (c == quote) quote = '\0';
				}
				else if (c == '"' || (dump == Dump::Debug && (c == '\'' || c == '`'))) quote = c;
				else if (c == '{' || c == '[') deepest = std::max(deepest, ++depth);
				else if ((c == '}' || c == ']') && --depth == 0) return {index + 1, deepest};
			}
			return {text.size(), deepest};
		}

		// A launch line's list of variable names, spaced so it does not read as a cut message; empty when it holds anything else.
		std::string VariableNames(const nlohmann::json& value)
		{
			if (!value.is_array()) return {};
			std::vector<std::string> names;
			for (const nlohmann::json& name : value)
			{
				if (!name.is_string() || !IsIdentifier(name.get_ref<const std::string&>())) return {};
				names.push_back(name.dump());
			}
			return "[" + uam::strings::Join(names, ", ") + "]";
		}

		std::string WithoutDumps(std::string_view text)
		{
			// nlohmann's parse errors quote everything read so far, which can be a whole message.
			constexpr std::string_view last_read = "last read: '";
			std::string out;
			out.reserve(text.size());
			for (std::size_t at = 0; at < text.size();)
			{
				if (text[at] == 'l' && text.substr(at).starts_with(last_read))
				{
					out.append(last_read.substr(0, last_read.size() - 1)).append(Bytes(text.size() - at - last_read.size()));
					break;
				}
				const Dump dump = text[at] == '{' || text[at] == '[' ? DumpAt(text, at) : Dump::None;
				if (dump == Dump::None)
				{
					out.push_back(text[at++]);
					continue;
				}
				const auto [end, depth] = MeasureDump(text, at, dump);
				const std::string_view source = text.substr(at, end - at);
				const nlohmann::json value = dump == Dump::Json && depth <= kMaxDumpDepth ? nlohmann::json::parse(source, nullptr, false) : nlohmann::json(nlohmann::json::value_t::discarded);
				const bool error = out.ends_with("error=") || out.ends_with("error.data=") || out.ends_with("codexErrorInfo=");
				if (value.is_discarded()) out.append(Bytes(source.size(), " of data"));
				else if (const std::string names = out.ends_with(".env_vars=") ? VariableNames(value) : std::string{}; !names.empty()) out.append(names);
				else out.append("(").append(Outline(value, error ? Payload::Error : Payload::Protocol)).append(")");
				at = end;
			}
			return out;
		}

		// A message cut at its start has no opening bracket left, only the punctuation between its fields.
		bool HasDumpPunctuation(std::string_view line)
		{
			constexpr auto marks = std::to_array<std::string_view>({"\"}", "\",\""});
			if (uam::strings::ContainsAny(line, marks)) return true;
			// A quoted field name, a colon and the start of its value, however they are spaced.
			for (std::size_t colon = line.find(':'); colon != std::string_view::npos; colon = line.find(':', colon + 1))
			{
				std::size_t name_end = colon;
				while (name_end > 0 && line[name_end - 1] == ' ') --name_end;
				const std::size_t value = SkipSpace(line, colon + 1);
				if (name_end > 0 && (line[name_end - 1] == '"' || line[name_end - 1] == '\'') && value < line.size() && uam::strings::Contains("\"'{[\\", line[value])) return true;
			}
			return false;
		}

		// How much of a line with a cut message is still the caller's own: its [tag], name=identifier fields and a last name=.
		std::size_t CallerPrefix(std::string_view line)
		{
			std::size_t kept = 0;
			if (line.starts_with('['))
			{
				std::size_t end = 1;
				while (end < line.size() && (IsNameChar(line[end]) || line[end] == ' ')) ++end;
				if (end < line.size() && line[end] == ']') kept = SkipSpace(line, end + 1);
			}
			while (true)
			{
				std::size_t value = kept;
				while (value < line.size() && IsNameChar(line[value])) ++value;
				if (value == kept || value >= line.size() || line[value] != '=') return kept;
				kept = ++value;
				const std::size_t end = std::min(line.find_first_of(" ,", value), line.size());
				if (end == line.size() || !IsIdentifier(line.substr(value, end - value))) return kept;
				kept = SkipSpace(line, line[end] == ',' ? end + 1 : end);
			}
		}

		std::string WithoutDumpRemainders(const std::string& text)
		{
			if (!HasDumpPunctuation(text)) return text;
			std::string out;
			for (std::size_t begin = 0; begin < text.size();)
			{
				const std::size_t newline = std::min(text.find('\n', begin), text.size());
				const std::string_view line = std::string_view(text).substr(begin, newline - begin);
				if (HasDumpPunctuation(line))
				{
					const std::size_t kept = CallerPrefix(line);
					out.append(line.substr(0, kept)).append(Bytes(line.size() - kept, " of data"));
				}
				else out.append(line);
				if (newline < text.size()) out.push_back('\n');
				begin = newline + 1;
			}
			return out;
		}

		// Whether a setting, header, flag or variable of this name holds a credential.
		bool IsCredentialName(std::string_view name)
		{
			std::string key;
			for (const char c : name)
				if (c != '-' && c != '_' && c != '.') key.push_back(uam::strings::ToLowerAsciiChar(static_cast<unsigned char>(c)));
			constexpr auto endings = std::to_array<std::string_view>({"accesskey", "apikey", "authorization", "cookie", "credential", "credentials", "passphrase",
			    "passwd", "password", "privatekey", "secret", "secretkey", "token"});
			return std::ranges::any_of(endings, [&key](std::string_view ending) { return key.ends_with(ending); });
		}

		bool IsKnownKeyFormat(std::string_view word)
		{
			constexpr auto prefixes = std::to_array<std::string_view>({"sk-", "sk_", "pk_", "rk_", "ghp_", "gho_", "ghu_", "ghs_", "ghr_", "github_pat_", "glpat-",
			    "npm_", "xoxa-", "xoxb-", "xoxp-", "xapp-", "AIza", "AKIA", "eyJ"});
			return word.size() >= 16 && std::ranges::any_of(prefixes, [word](std::string_view prefix) { return word.starts_with(prefix); });
		}

		// One past the value that starts at `at`: its closing quote when quoted, otherwise the end of the word.
		std::size_t ValueEnd(std::string_view text, std::size_t at, char quote, bool whole_line)
		{
			for (std::size_t index = at; index < text.size(); ++index)
			{
				const char c = text[index];
				if (quote != '\0' ? c == quote : c == '"' || c == '\n' || c == '\r' || (!whole_line && (uam::strings::IsAsciiSpace(static_cast<unsigned char>(c)) || uam::strings::Contains("&,;'`)]}", c)))) return index;
			}
			return text.size();
		}

		// The value of the credential named just before `at`, as {begin, end}, or nothing when no value follows.
		std::optional<std::pair<std::size_t, std::size_t>> CredentialValue(std::string_view text, std::size_t at, bool flag, bool header)
		{
			std::size_t begin = at;
			while (begin < text.size() && (text[begin] == '"' || text[begin] == '\'' || text[begin] == '\\')) ++begin;
			begin = SkipSpace(text, begin);
			if (begin < text.size() && (text[begin] == '=' || text[begin] == ':')) begin = SkipSpace(text, begin + 1);
			else if (!flag || begin == at || begin >= text.size() || text[begin] == '-') return std::nullopt;
			while (begin < text.size() && text[begin] == '\\') ++begin;
			char quote = '\0';
			if (begin < text.size() && (text[begin] == '"' || text[begin] == '\'')) quote = text[begin++];
			const std::size_t end = ValueEnd(text, begin, quote, header);
			// An already masked value stays as it is, so the reader can still tell which rule applied.
			if (end == begin || text.substr(begin).starts_with(kCredential) || text.substr(begin).starts_with(uam::secrets::kRedaction)) return std::nullopt;
			return std::pair{begin, end};
		}

		// A URL's sign-in part and its query and fragment, any of which can carry a key.
		std::string UrlWithoutPrivateParts(std::string_view url)
		{
			const std::size_t authority = url.find("://") + 3;
			const std::size_t path = std::min(url.find_first_of("/?#", authority), url.size());
			const std::size_t at = url.substr(0, path).rfind('@');
			const std::size_t host = at == std::string_view::npos || at < authority ? authority : at + 1;
			const std::size_t query = std::min(url.find_first_of("?#", authority), url.size());
			std::string out(url.substr(0, authority));
			if (host > authority) out.append(kCredential).append("@");
			out.append(url.substr(host, query - host));
			if (query < url.size()) out.append(url.substr(query, 1)).append("...");
			return out;
		}

		std::string WithoutCredentials(std::string_view text)
		{
			// Each is followed by a space and the value itself.
			constexpr auto schemes = std::to_array<std::string_view>({"bearer", "basic", "UAM_REMOTE_STOP_OUTCOME", "UAM_REMOTE_STARTUP_FAILURE"});
			std::string out;
			out.reserve(text.size());
			for (std::size_t at = 0; at < text.size();)
			{
				if (!IsNameChar(text[at]))
				{
					out.push_back(text[at++]);
					continue;
				}
				std::size_t end = at;
				while (end < text.size() && IsNameChar(text[end])) ++end;
				const std::string_view word = text.substr(at, end - at);
				if (text.substr(end).starts_with("://"))
				{
					const std::size_t url_end = std::min(text.find_first_of(" \t\r\n\"'`<>\\)]}", end), text.size());
					out.append(UrlWithoutPrivateParts(text.substr(at, url_end - at)));
					at = url_end;
					continue;
				}
				if (IsKnownKeyFormat(word))
				{
					out.append(kCredential);
					at = end;
					continue;
				}
				out.append(word);
				at = end;
				if (uam::strings::ContainsEqualIgnoreCase(schemes, word) && end < text.size() && text[end] == ' ')
				{
					const std::size_t value_end = ValueEnd(text, end + 1, '\0', false);
					const std::string_view value = text.substr(end + 1, value_end - end - 1);
					// "Basic authentication" is ordinary text; an encoded value is longer than a word or not all lower case.
					if (value.size() >= 8 && !std::ranges::all_of(value, [](char c) { return c >= 'a' && c <= 'z'; }) && !text.substr(end + 1).starts_with(kCredential))
					{
						out.append(" ").append(kCredential);
						at = value_end;
					}
				}
				else if (IsCredentialName(word))
				{
					const std::string lower = uam::strings::ToLowerAscii(word);
					const bool header = lower.ends_with("authorization") || lower.ends_with("cookie");
					if (const auto value = CredentialValue(text, end, word.starts_with('-'), header))
					{
						out.append(text.substr(end, value->first - end)).append(kCredential);
						at = value->second;
					}
				}
			}
			return out;
		}
	}

	std::string Outline(const nlohmann::json& value, Payload payload)
	{
		std::string out = "bytes=" + std::to_string(value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace).size());
		if (value.is_object()) AppendFields(out, {}, value, payload, 4);
		else if (value.is_array()) AppendField(out, "entries", std::to_string(value.size()));
		return out;
	}

	std::string Text(std::string_view text)
	{
		// Typed secrets first: every later step, and any later cut, could split or alter a registered value.
		std::string scrubbed;
		if (uam::secrets::Active()) text = scrubbed = uam::secrets::Scrub(text);
		return WithoutCredentials(WithoutDumpRemainders(WithoutDumps(text)));
	}

	std::string FailureLines(std::string_view output)
	{
		constexpr auto failures = std::to_array<std::string_view>({"error", "fail", "fatal", "panic", "exception", "abort", "cannot", "can't", "could not", "couldn't",
		    "unable", "denied", "refused", "rejected", "unauthorized", "forbidden", "unavailable", "unsupported", "unknown", "invalid", "missing", "no such",
		    "not found", "not running", "not exist", "not installed", "not supported", "not available", "not connected", "not start", "timed out", "timeout",
		    "disconnect", "closed", "killed", "exited", "warn", "uam_"});
		const std::string text = Text(output);
		std::vector<std::string> kept;
		std::size_t omitted = 0;
		for (std::size_t begin = 0; begin < text.size();)
		{
			const std::size_t newline = std::min(text.find('\n', begin), text.size());
			const std::string_view line = uam::strings::TrimAsciiView(std::string_view(text).substr(begin, newline - begin));
			begin = newline + 1;
			if (line.empty()) continue;
			if (line.starts_with("at ") || uam::strings::ContainsAnyCaseInsensitive(line, failures)) kept.push_back(uam::strings::TrimAndElide(line, kMaxFailureLineBytes));
			else ++omitted;
		}
		if (omitted > 0) kept.push_back("[" + std::to_string(omitted) + " other lines]");
		return uam::strings::Join(kept, "\n");
	}
}
