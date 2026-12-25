#include "remote/runner_protocol.h"

#include "common/provider/provider_ids.h"
#include "remote/host_load_protocol.h"
#include "remote/runner_state.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <istream>
#include <ostream>
#include <string>

namespace uam::remote
{
	namespace
	{
		void SetError(std::string* error, std::string message)
		{
			if (error != nullptr) *error = std::move(message);
		}

		bool IsBoundedText(const nlohmann::json& value, std::size_t max_size)
		{
			if (!value.is_string()) return false;
			const std::string& text = value.get_ref<const std::string&>();
			return !text.empty() && text.size() <= max_size &&
			       std::ranges::none_of(text, [](unsigned char character)
			       { return character < 0x20 || character == 0x7f; });
		}

		nlohmann::json RequestId(const nlohmann::json& request)
		{
			if (request.is_object() && request.contains("id") &&
			    IsBoundedText(request["id"], 128))
				return request["id"];
			return nullptr;
		}

		nlohmann::json ErrorResponse(const nlohmann::json& request, std::string code,
		                             std::string message)
		{
			return {{"id", RequestId(request)}, {"type", "error"}, {"ok", false},
			        {"error", {{"code", std::move(code)}, {"message", std::move(message)}}}};
		}

		std::string PlatformName()
		{
#if defined(_WIN32)
			return "windows";
#elif defined(__APPLE__)
			return "macos";
#elif defined(__linux__)
			return "linux";
#else
			return "unknown";
#endif
		}

		std::string ArchitectureName()
		{
#if defined(_M_ARM64) || defined(__aarch64__) || defined(__arm64__)
			return "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
			return "x86_64";
#else
			return "unknown";
#endif
		}
	}

	FrameReadResult ReadFrame(std::istream& input, nlohmann::json& message, std::string* error)
	{
		message = nullptr;
		std::array<unsigned char, 4> header{};
		input.read(reinterpret_cast<char*>(header.data()),
		           static_cast<std::streamsize>(header.size()));
		if (input.gcount() == 0 && input.eof()) return FrameReadResult::EndOfStream;
		if (input.gcount() != static_cast<std::streamsize>(header.size()))
		{
			SetError(error, "Runner frame header is truncated.");
			return FrameReadResult::Error;
		}

		const std::uint32_t size = (static_cast<std::uint32_t>(header[0]) << 24U) |
		                           (static_cast<std::uint32_t>(header[1]) << 16U) |
		                           (static_cast<std::uint32_t>(header[2]) << 8U) |
		                           static_cast<std::uint32_t>(header[3]);
		if (size == 0 || size > kMaxRunnerFrameBytes)
		{
			SetError(error, "Runner frame size is invalid.");
			return FrameReadResult::Error;
		}

		std::string body(size, '\0');
		input.read(body.data(), static_cast<std::streamsize>(body.size()));
		if (input.gcount() != static_cast<std::streamsize>(body.size()))
		{
			SetError(error, "Runner frame body is truncated.");
			return FrameReadResult::Error;
		}

		message = nlohmann::json::parse(body, nullptr, false);
		if (message.is_discarded() || !message.is_object())
		{
			message = nullptr;
			SetError(error, "Runner frame must contain one JSON object.");
			return FrameReadResult::Error;
		}
		return FrameReadResult::Ok;
	}

	std::string EncodeFrameBody(const nlohmann::json& message, std::string* error)
	{
		try
		{
			std::string body = message.dump();
			if (body.size() <= kMaxRunnerFrameBytes) return body;
			SetError(error, "Runner response exceeds the frame limit.");
		}
		catch (const nlohmann::json::exception&)
		{
			SetError(error, "Runner response contains text that is not valid UTF-8.");
		}
		return {};
	}

	nlohmann::json WithValidUtf8(const nlohmann::json& value)
	{
		return nlohmann::json::parse(value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
	}

	std::string RunnerRequestType(const nlohmann::json& request)
	{
		const auto type = request.find("type");
		return type != request.end() && type->is_string() ? type->get<std::string>() : std::string{};
	}

	nlohmann::json AnswerRunnerRequest(const nlohmann::json& request, const std::function<nlohmann::json()>& handle,
	                                   std::string& body)
	{
		nlohmann::json response;
		std::string error;
		try
		{
			response = handle();
			// An error is only shown, so its code and reason survive a file name or system message with bad bytes.
			if (!response.value("ok", false)) response = WithValidUtf8(response);
			body = EncodeFrameBody(response, &error);
			if (!body.empty()) return response;
			response = ErrorResponse(request, "unsendable_response", error);
		}
		catch (...)
		{
			// Fixed text: the exception's own can hold the same unsendable bytes.
			response = ErrorResponse(request, "request_failed", "The SSH helper could not complete this request.");
		}
		body = EncodeFrameBody(response);
		return response;
	}

	bool WriteFrame(std::ostream& output, const nlohmann::json& message, std::string* error)
	{
		const std::string body = EncodeFrameBody(message, error);
		if (body.empty()) return false;
		const std::uint32_t size = static_cast<std::uint32_t>(body.size());
		const std::array<unsigned char, 4> header = {
		    static_cast<unsigned char>((size >> 24U) & 0xffU),
		    static_cast<unsigned char>((size >> 16U) & 0xffU),
		    static_cast<unsigned char>((size >> 8U) & 0xffU),
		    static_cast<unsigned char>(size & 0xffU),
		};
		output.write(reinterpret_cast<const char*>(header.data()),
		             static_cast<std::streamsize>(header.size()));
		output.write(body.data(), static_cast<std::streamsize>(body.size()));
		output.flush();
		if (!output)
		{
			SetError(error, "Runner response could not be written.");
			return false;
		}
		return true;
	}

	/// The providers whose root sessions `provider.history.sessions` lists in this build.
	static nlohmann::json HistorySessionProviders()
	{
		nlohmann::json providers = nlohmann::json::array();
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		providers.push_back(provider_ids::kClaudeCli);
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		providers.push_back(provider_ids::kGeminiCli);
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
		providers.push_back(provider_ids::kCopilotCli);
#endif
		return providers;
	}

	nlohmann::json HandleRunnerRequest(const nlohmann::json& request,
	                                   std::string_view runner_version,
	                                   RunnerState* state)
	{
		if (!request.is_object() || !request.contains("id") ||
		    !IsBoundedText(request.value("id", nlohmann::json{}), 128))
			return ErrorResponse(request, "invalid_request", "A bounded string id is required.");
		if (!request.contains("type") || !IsBoundedText(request["type"], 64))
			return ErrorResponse(request, "invalid_request", "A bounded request type is required.");

		const std::string type = request["type"].get<std::string>();
		if ((type == "startup.configure" || type == "startup.observe") && state != nullptr) return state->HandleStartupRequest(request, runner_version);
		if (type == "host.load")
		{
			// Without process state the helper cannot count its processes, so it does not offer the request at all.
			if (state == nullptr) return ErrorResponse(request, "unsupported_request", "Host load is unavailable in this context.");
			uam::platform::HostLoad load = uam::platform::ReadCurrentHostLoad();
			load.runner_processes = state->LiveProcessCount();
			return {{"id", request["id"]}, {"type", "host.load"}, {"ok", true}, {"result", HostLoadToJson(load)}};
		}
		if (type != "hello")
			return state != nullptr
			    ? state->HandleProcessRequest(request)
			    : ErrorResponse(request, "unsupported_request",
			                    "Remote process execution is unavailable in this context.");
		if (!request.contains("protocolVersion") || !request["protocolVersion"].is_number_integer() ||
		    request["protocolVersion"].get<int>() != kRunnerProtocolVersion)
			return ErrorResponse(request, "protocol_mismatch", "Runner protocol version " +
			                     std::to_string(kRunnerProtocolVersion) + " is required.");
		if (!request.contains("nonce") || !IsBoundedText(request["nonce"], 128))
			return ErrorResponse(request, "invalid_request", "A bounded nonce is required.");

		return {{"id", request["id"]}, {"type", "hello"}, {"ok", true},
		        {"protocolVersion", kRunnerProtocolVersion}, {"nonce", request["nonce"]},
		        {"runnerVersion", runner_version}, {"platform", PlatformName()},
		        {"architecture", ArchitectureName()},
		        {"capabilities", {{"computerUse", false},
			                          {"directoryBrowsing", state != nullptr},
			                          {"safePathInspection", state != nullptr},
			                          {"contextRead", state != nullptr},
			                          {"providerHistoryRead", state != nullptr},
			                          {"providerHistorySessions", state != nullptr ? HistorySessionProviders() : nlohmann::json::array()},
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
			                          {"providerHistoryChildren", state != nullptr},
#endif
			                          {"workspaceFileRead", state != nullptr},
			                          {"workspaceAttachmentRead", state != nullptr},
#if UAM_ENABLE_RUNTIME_OPENCODE_CLI
			                          {"openCodeNativeControl", state != nullptr},
			                          {"openCodeTerminalObservation", state != nullptr},
#endif
			                          {"usageAccounting", state != nullptr},
			                          {"usageAccountingStream", state != nullptr},
			                          {"hostLoad", state != nullptr ? kHostLoadVersion : 0},
		                          {"projectMemory", state != nullptr},
		                          {"isolatedTextWorkers", state != nullptr},
		                          {"secretDrop", state != nullptr},
			                          {"runnerStartup", state != nullptr && (PlatformName() == "linux" || PlatformName() == "windows")},
			                          {"runnerStartupObservation", state != nullptr && (PlatformName() == "linux" || PlatformName() == "windows")},
			                          {"fileCopy", state != nullptr},
			                          {"maxUploadBytes", state != nullptr ? kMaxUploadBytes : std::uintmax_t{0}},
			                          {"processInputAcknowledgement", state != nullptr},
			                          {"processOutputAcknowledgement", state != nullptr},
			                          {"channelOutputAcknowledgement", state != nullptr},
		                          {"leasedChannelTake", state != nullptr},
		                          {"heldToolNotice", state != nullptr},
		                          {"providerNativeContext", state != nullptr},
		                          {"centralProviderConfiguration", state != nullptr},
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		                          {"geminiThinkingConfiguration", state != nullptr},
#endif
		                          {"hostInstructionsOnlyConfiguration", state != nullptr},
		                          {"providerConfigurationLocation", state != nullptr},
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		                          {"claudeTerminalFastConfiguration", state != nullptr},
#endif
		                          {"processExecution", state != nullptr}}}};
	}
}
