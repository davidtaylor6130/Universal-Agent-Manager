#include "common/runtime/acp/acp_session_internal.h"

#include "common/provider/provider_ids.h"
#include "common/provider/provider_profile_constants.h"
#include "common/provider/runtime/provider_build_config.h"
#include "common/utils/log_redaction.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"
#include "common/utils/diagnostic_log.h"

#include <algorithm>
#include <sstream>
#include <string>
#include <string_view>

namespace uam::acp_detail
{

const char* RuntimeDisplayName(const AcpSessionState& session)
{
	return ProviderRuntimeRegistry::ResolveById(session.provider_id).GetAcpDisplayName();
}

std::string MessageProviderId(const AcpSessionState& session)
{
	return uam::strings::NonEmptyOrFallback(session.provider_id, provider_build_config::FirstEnabledProviderId());
}

std::string AcpTimestampNow()
{
	return uam::time::IsoUtcTimestampNow();
}

std::string ProviderStructuredProtocolOrDefault(const ProviderProfile& provider)
{
	if (uam::provider_ids::IsCliProviderAliasOf(provider.id, uam::provider_ids::kCopilotCli) &&
	    uam::strings::TrimAsciiView(provider.structured_protocol) == uam::provider_profile_constants::kProtocolCopilotAcp)
		return uam::provider_profile_constants::kProtocolCopilotSdk;
	return uam::provider_profile_constants::StructuredProtocolOrGemini(provider.structured_protocol);
}

std::string CapDiagnosticString(const std::string& value, std::size_t max_bytes)
{
	if (value.size() <= max_bytes)
	{
		return value;
	}

	std::size_t prefix_bytes = max_bytes;
	// Preserve complete code points so clipped provider text remains valid bridge JSON.
	while (prefix_bytes > 0 && (static_cast<unsigned char>(value[prefix_bytes]) & 0xC0) == 0x80) --prefix_bytes;
	std::ostringstream out;
	out << value.substr(0, prefix_bytes) << "... [truncated " << (value.size() - prefix_bytes) << " bytes]";
	return out.str();
}

std::string SanitizeLogField(const std::string& value)
{
	std::string sanitized = CapDiagnosticString(value, kMaxAcpLogFieldBytes);
	for (char& ch : sanitized)
	{
		if (ch == '\n' || ch == '\r' || ch == '\t')
		{
			ch = ' ';
		}
	}
	return sanitized;
}

std::string QuoteLogField(const std::string& value)
{
	std::string quoted;
	quoted.reserve(value.size() + 2);
	quoted.push_back('"');
	for (const char ch : SanitizeLogField(value))
	{
		if (ch == '"' || ch == '\\')
		{
			quoted.push_back('\\');
		}
		quoted.push_back(ch);
	}
	quoted.push_back('"');
	return quoted;
}

std::string AcpProcessHandleLabel(const AcpSessionState& session)
{
#if defined(_WIN32)
	if (session.process_info.dwProcessId != 0)
	{
		return std::to_string(static_cast<unsigned long long>(session.process_info.dwProcessId));
	}
#elif defined(__APPLE__)
	if (session.child_pid > 0)
	{
		return std::to_string(static_cast<long long>(session.child_pid));
	}
#endif
	return uam::strings::NonEmptyOrFallback(session.last_process_id, "0");
}

void AppendAcpLogField(std::ostringstream& out, const char* name, const std::string& value)
{
	if (!value.empty())
	{
		out << ' ' << name << '=' << value;
	}
}

void AppendQuotedAcpLogField(std::ostringstream& out, const char* name, const std::string& value)
{
	if (!value.empty())
	{
		out << ' ' << name << '=' << QuoteLogField(value);
	}
}

std::string JsonRpcIdToDiagnosticString(const nlohmann::json& id)
{
	if (id.is_null())
	{
		return "";
	}
	if (id.is_string())
	{
		return id.get<std::string>();
	}
	return id.dump();
}

nlohmann::json JsonRpcIdOrNull(const nlohmann::json& message)
{
	return uam::nlohmann_json::ValueOrNull(uam::nlohmann_json::FindField(message, "id"));
}

namespace
{
	// An entry's text as the log file keeps it; the entry itself stays complete in memory for the chat's own error details.
	std::string AcpDiagnosticLogText(std::string_view text)
	{
		constexpr std::string_view output_label = "stderr_tail=";
		std::size_t output = text.find(output_label);
		if (output == std::string_view::npos) return uam::log_redaction::Text(text);
		output += output_label.size();
		const std::size_t end = std::min(text.find("\npending_requests=", output), text.size());
		return uam::log_redaction::Text(text.substr(0, output)) + uam::log_redaction::FailureLines(text.substr(output, end - output)) +
		       uam::log_redaction::Text(text.substr(end));
	}
}

std::string FormatAcpDiagnosticLogLine(const AcpSessionState& session, const AcpDiagnosticEntryState& entry)
{
	std::ostringstream out;
	out << "[acp-diag]";
	AppendAcpLogField(out, "event", entry.event);
	AppendAcpLogField(out, "reason", entry.reason);
	AppendAcpLogField(out, "chat_id", session.chat_id);
	AppendAcpLogField(out, "session_id", session.session_id);
	AppendAcpLogField(out, "process_id", AcpProcessHandleLabel(session));
	AppendAcpLogField(out, "lifecycle_state", entry.lifecycle_state);
	AppendAcpLogField(out, "method", entry.method);
	AppendAcpLogField(out, "request_id", entry.request_id);
	if (entry.has_code)
	{
		out << " code=" << entry.code;
	}
	// Redacted before each field is quoted and cut to its limit, which would split a payload the log writer looks for.
	// A permission reviewer writes its reason about the request itself, so only its size is kept.
	AppendQuotedAcpLogField(out, "message", entry.event == "permission_review" && !entry.message.empty() ? std::to_string(entry.message.size()) + " bytes" : AcpDiagnosticLogText(entry.message));
	// A line that is not a protocol object, or a bare JSON string, is text with nothing in it to identify.
	const bool plain_text = entry.reason == "invalid_json" || entry.detail.starts_with('"');
	AppendQuotedAcpLogField(out, "detail", plain_text && !entry.detail.empty() ? std::to_string(entry.detail.size()) + " bytes" : AcpDiagnosticLogText(entry.detail));
	AppendAcpLogField(out, "t", entry.time);
	return out.str();
}

bool ShouldWriteAcpDiagnosticLogLine(const AcpSessionState& session, const AcpDiagnosticEntryState& entry)
{
	if (!session.model_discovery_only && !session.ephemeral_model_discovery) return true;
	// Model discovery starts a provider only to list models, many times a day. Its routine protocol traffic
	// stays in the session's in-memory diagnostics; the file log keeps only what can explain a failure.
	const bool routine = (entry.event == "write" && entry.reason == "sent") ||
	    (entry.event == "response" && entry.reason == "jsonrpc_result") ||
	    (entry.event == "process_launch" && (entry.reason == "starting" || entry.reason == "started")) ||
	    (entry.event == "process_exit" && entry.reason == "idle" && (!entry.has_code || entry.code == 0)) ||
	    (entry.event == "session" && entry.reason == "idle_shutdown");
	return !routine;
}

void AppendAcpDiagnostic(
    AcpSessionState& session,
    const std::string& event,
    const std::string& reason,
    const std::string& method,
    const std::string& request_id,
    bool has_code,
    int code,
    const std::string& message,
    const std::string& detail)
{
	AcpDiagnosticEntryState entry;
	entry.time = AcpTimestampNow();
	entry.event = CapDiagnosticString(event, kMaxAcpDiagnosticFieldBytes);
	entry.reason = CapDiagnosticString(reason, kMaxAcpDiagnosticFieldBytes);
	entry.method = CapDiagnosticString(method, kMaxAcpDiagnosticFieldBytes);
	entry.request_id = CapDiagnosticString(request_id, kMaxAcpDiagnosticFieldBytes);
	entry.has_code = has_code;
	entry.code = code;
	entry.message = CapDiagnosticString(message, kMaxAcpDiagnosticFieldBytes);
	entry.detail = CapDiagnosticString(detail, kMaxAcpDiagnosticDetailBytes);
	entry.lifecycle_state = session.lifecycle_state;

	if (ShouldWriteAcpDiagnosticLogLine(session, entry)) uam::diagnostics::Write(FormatAcpDiagnosticLogLine(session, entry));

	session.diagnostics.push_back(std::move(entry));
	if (session.diagnostics.size() > kMaxAcpDiagnosticEntries)
	{
		session.diagnostics.erase(session.diagnostics.begin(), session.diagnostics.begin() + static_cast<std::ptrdiff_t>(session.diagnostics.size() - kMaxAcpDiagnosticEntries));
	}
}

const char* InvalidResumeProviderLabel(const AcpSessionState& session)
{
	return ProviderRuntimeRegistry::ResolveById(session.provider_id).GetAcpDisplayName();
}

std::string InvalidResumeDiagnosticReason(const AcpSessionState& session)
{
	return std::string(ProviderRuntimeRegistry::ResolveById(session.provider_id).RuntimeId()) + "_invalid_resume_id_ignored";
}

void AppendInvalidResumeDiagnostic(AcpSessionState& session, const std::string& raw_resume_id)
{
	const std::string message = "Ignoring invalid " + std::string(InvalidResumeProviderLabel(session)) + " session id and starting a new session.";
	AppendAcpDiagnostic(session, "session_setup", InvalidResumeDiagnosticReason(session), "", "", false, 0, message, "nativeSessionId=" + raw_resume_id);
}

bool MarkAcpRuntimeActivity(AcpSessionState& session, double now_seconds)
{
	session.last_runtime_activity_time_s = now_seconds;
	if (session.wait_is_stale)
	{
		session.wait_is_stale = false;
		session.wait_stale_reason.clear();
		return true;
	}
	return false;
}

} // namespace uam::acp_detail
