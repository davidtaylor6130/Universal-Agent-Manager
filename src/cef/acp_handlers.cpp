#include "app/pr_watch_service.h"
#include "app/timer_service.h"
#include "app/agent_run_scheduler.h"
#include "app/git_worktree_service.h"
#include "cef/uam_query_handler.h"
#include "cef/uam_query_handler_async.h"
#include "cef/uam_query_handler_internal.h"

#include "cef/cef_push.h"
#include "cef/dropped_attachment_paths.h"
#include "cef/state_serializer.h"
#include "common/chat/attachment_payload.h"
#include "common/chat/chat_repository.h"
#include "common/chat/staged_attachment_discard.h"
#include "common/chat/message_attachment_json.h"
#include "common/config/execution_host_config.h"
#include "common/config/provider_availability.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/platform/platform_services.h"
#include "common/platform/platform_state_fields.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_profile.h"
#include "common/provider/provider_runtime.h"
#include "common/runtime/acp/acp_permissions.h"
#include "common/runtime/acp/acp_session_runtime.h"
#include "app/uam_control_service.h"
#include "app/managed_subagent_control_service.h"
#include "app/chat_domain_service.h"
#include "common/utils/diagnostic_log.h"
#include "app/attachment_preview_service.h"
#include "common/provider/structured_attachments.h"
#include "common/utils/base64.h"
#include "common/utils/io_utils.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"
#include "remote/runner_client.h"

#include <nlohmann/json.hpp>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

// ---------------------------------------------------------------------------
// ACP handlers (prompt, attachments, permissions, user input, clipboard)
// ---------------------------------------------------------------------------

using namespace uam::query_handler_internal;

namespace
{
	namespace attachment_fields = uam::message_attachment_json;
	namespace attachment_frontend_fields = uam::message_attachment_json::frontend;

	constexpr std::size_t kMaxClipboardTextBytes = 1024 * 1024;

#if defined(_WIN32)
	std::wstring WideFromUtf8(const std::string& value)
	{
		if (value.empty())
		{
			return std::wstring();
		}
		const int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), nullptr, 0);
		if (wide_len <= 0)
		{
			return std::wstring();
		}
		std::wstring wide(static_cast<std::size_t>(wide_len), L'\0');
		if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), static_cast<int>(value.size()), wide.data(), wide_len) <= 0)
		{
			return std::wstring();
		}
		return wide;
	}
#endif

	bool WriteNativeClipboardText(const std::string& text, std::string* error_out)
	{
#if defined(__APPLE__)
		auto& process_service = PlatformServicesFactory::Instance().process_service;
		uam::platform::StdioProcessPlatformFields process;
		// Started from Finder or the Dock, UAM has no locale, and pbcopy then does not read its input as UTF-8.
		if (!process_service.StartStdioProcessWithInput(process, {}, {"/usr/bin/pbcopy"}, text, error_out, {{"LC_ALL", "en_US.UTF-8"}}))
		{
			return false;
		}

		const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
		int exit_code = -1;
		while (!process_service.PollStdioProcessExited(process, &exit_code))
		{
			if (std::chrono::steady_clock::now() >= deadline)
			{
				process_service.TerminateStdioProcess(process, true);
				process_service.CloseStdioProcessHandles(process);
				if (error_out != nullptr) *error_out = "pbcopy timed out.";
				return false;
			}
			std::this_thread::sleep_for(std::chrono::milliseconds(10));
		}
		process_service.CloseStdioProcessHandles(process);
		if (exit_code == 0) return true;
		if (error_out != nullptr) *error_out = "pbcopy exited with status " + std::to_string(exit_code) + ".";
		return false;
#elif defined(_WIN32)
		const std::wstring wide = WideFromUtf8(text);
		if (wide.empty() && !text.empty())
		{
			if (error_out != nullptr)
			{
				*error_out = "Clipboard text is not valid UTF-8.";
			}
			return false;
		}
		if (!OpenClipboard(nullptr))
		{
			if (error_out != nullptr)
			{
				*error_out = "Failed to open the Windows clipboard.";
			}
			return false;
		}

		if (!EmptyClipboard())
		{
			CloseClipboard();
			if (error_out != nullptr)
			{
				*error_out = "Failed to clear the Windows clipboard.";
			}
			return false;
		}

		const SIZE_T bytes = (wide.size() + 1) * sizeof(wchar_t);
		HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, bytes);
		if (memory == nullptr)
		{
			CloseClipboard();
			if (error_out != nullptr)
			{
				*error_out = "Failed to allocate Windows clipboard memory.";
			}
			return false;
		}

		void* locked = GlobalLock(memory);
		if (locked == nullptr)
		{
			GlobalFree(memory);
			CloseClipboard();
			if (error_out != nullptr)
			{
				*error_out = "Failed to lock Windows clipboard memory.";
			}
			return false;
		}
		std::memcpy(locked, wide.c_str(), bytes);
		GlobalUnlock(memory);

		if (SetClipboardData(CF_UNICODETEXT, memory) == nullptr)
		{
			GlobalFree(memory);
			CloseClipboard();
			if (error_out != nullptr)
			{
				*error_out = "Failed to set Windows clipboard text.";
			}
			return false;
		}
		CloseClipboard();
		return true;
#else
		if (error_out != nullptr)
		{
			*error_out = "Native clipboard writes are not implemented for this platform.";
		}
		return false;
#endif
	}

	std::string SafeAttachmentName(std::string value, const std::string& fallback)
	{
		std::string out;
		out.reserve(value.size());
		for (const unsigned char ch : value)
		{
			if (uam::strings::IsAsciiAlnum(ch) || ch == '.' || ch == '-' || ch == '_')
			{
				out.push_back(static_cast<char>(ch));
			}
			else if (ch == ' ')
			{
				out.push_back('-');
			}
		}
		if (out.empty() || out == "." || out == "..")
		{
			out = fallback;
		}
		return out.substr(0, 120);
	}

	std::string AttachmentId()
	{
		return "att-" + uam::time::SystemEpochMicrosecondsTokenNow();
	}

	std::string PathForPrompt(const std::filesystem::path& workspace_root, const std::filesystem::path& path)
	{
		const std::filesystem::path final_path = uam::paths::AbsolutePathNoThrow(path);
		if (const std::optional<std::filesystem::path> relative = uam::paths::RelativePathIfInsideRoot(workspace_root, final_path))
		{
			return uam::paths::PortablePathString(*relative);
		}
		return uam::paths::PortablePathString(final_path);
	}

	nlohmann::json AttachmentToJson(const MessageAttachment& attachment)
	{
		return {
		    {std::string(attachment_fields::kIdField), attachment.id},
		    {std::string(attachment_fields::kNameField), attachment.name},
		    {std::string(attachment_fields::kKindField), attachment.kind},
		    {std::string(attachment_frontend_fields::kMimeTypeField), attachment.mime_type},
		    {std::string(attachment_fields::kPathField), attachment.path},
		    {std::string(attachment_frontend_fields::kSizeBytesField), attachment.size_bytes},
		    {std::string(attachment_fields::kCopiedField), attachment.copied},
		    {std::string(attachment_fields::kPreviewKeyField), attachment.preview_key},
		    {std::string(attachment_fields::kPreviewOriginField), attachment.preview_origin_path},
		};
	}

	std::string NormalizeStagedAttachmentKind(std::string_view requested_kind)
	{
		requested_kind = uam::strings::TrimAsciiView(requested_kind);
		if (requested_kind == attachment_frontend_fields::kDirectoryKind)
		{
			return std::string(attachment_frontend_fields::kDirectoryKind);
		}
		if (requested_kind == attachment_frontend_fields::kImageKind)
		{
			return std::string(attachment_frontend_fields::kImageKind);
		}

		return std::string(attachment_frontend_fields::kFileKind);
	}

	std::vector<MessageAttachment> ParseStagedAttachments(const nlohmann::json& payload)
	{
		std::vector<MessageAttachment> attachments;
		const nlohmann::json* attachment_items = uam::nlohmann_json::FindArrayField(payload, attachment_frontend_fields::kAttachmentsField);
		if (attachment_items == nullptr)
		{
			return attachments;
		}
		for (const nlohmann::json& item : *attachment_items)
		{
			if (!item.is_object())
			{
				continue;
			}
			MessageAttachment attachment;
			attachment.id = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kIdField});
			attachment.name = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kNameField});
			attachment.kind = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kKindField, attachment_frontend_fields::kMimeTypeField});
			attachment.mime_type = uam::nlohmann_json::TrimmedStringValue(item, {attachment_frontend_fields::kMimeTypeInputField, attachment_frontend_fields::kMimeTypeField});
			if (attachment.kind == attachment.mime_type || uam::strings::Contains(attachment.kind, '/'))
			{
				attachment.kind = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kKindField});
			}
			attachment.path = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kPathField});
			attachment.size_bytes = item.value(std::string(attachment_frontend_fields::kSizeBytesField), static_cast<std::uintmax_t>(0));
			attachment.copied = item.value(std::string(attachment_fields::kCopiedField), false);
			attachment.preview_key = item.value(std::string(attachment_fields::kPreviewKeyField), "");
			if (!uam::attachment_preview::IsKey(attachment.preview_key)) attachment.preview_key.clear();
			attachment.preview_origin_path = item.value(std::string(attachment_fields::kPreviewOriginField), "");
			if (attachment.id.empty())
			{
				attachment.id = AttachmentId();
			}
			if (attachment.name.empty())
			{
				attachment.name = uam::paths::Utf8PathString(uam::paths::PathFromUtf8(attachment.path).filename());
			}
			if (attachment.kind.empty())
			{
				attachment.kind = "file";
			}
			attachments.push_back(std::move(attachment));
		}
		return attachments;
	}

	bool StagedAttachmentSourcesSupported(const nlohmann::json& payload, std::string& error)
	{
		const auto items = payload.find(std::string(attachment_frontend_fields::kAttachmentsField));
		if (items == payload.end())
			return true;
		const auto reject = [&error]()
		{
			error = "Recorded or invalid attachments cannot be sent as files; remove them and attach the files again.";
			return false;
		};
		if (!items->is_array())
			return reject();
		for (const auto& item : *items)
		{
			if (!item.is_object())
				return reject();
			if (const auto source = item.find(std::string(attachment_fields::kSourceField)); source != item.end() && (!source->is_string() || source->get_ref<const std::string&>() != "legacy_path"))
				return reject();
			// Do not erase recorded provenance and reinterpret its path as authored
			// file input. Saved native records need a separately admitted delivery route.
			for (const auto field : {attachment_fields::kSourceUriField, attachment_fields::kOriginHostField, attachment_fields::kNativePartKeyField, attachment_fields::kNativeToolCallIdField, attachment_fields::kNativeSourceField, attachment_fields::kNativeAssetKeyField, attachment_fields::kContentDigestField})
				if (const auto value = item.find(std::string(field)); value != item.end() && (!value->is_string() || !value->get_ref<const std::string&>().empty()))
					return reject();
			const std::string path = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kPathField});
			if (path.empty() || path.find('\0') != std::string::npos)
			{
				error = "An attached resource has an invalid path; remove it and attach it again.";
				return false;
			}
		}
		return true;
	}

	/// Reports (attachment id, copied bytes, total bytes) for a file copied from disk in chunks.
	using AttachmentProgress = std::function<void(const std::string&, std::uintmax_t, std::uintmax_t)>;

	struct RemoteAttachmentResult
	{
		bool ok = false;
		int status = 500;
		std::string error;
		nlohmann::json attachments = nlohmann::json::array();
	};

	RemoteAttachmentResult StageRemoteAttachments(const nlohmann::json& items,
	                                              const ExecutionHost& host,
	                                              const std::string& chat_id,
	                                              const std::string& workspace_root,
	                                              const std::filesystem::path& data_root,
	                                              const AttachmentProgress& progress)
	{
		RemoteAttachmentResult result;
		if (!uam::execution_hosts::IsPortableId(chat_id))
		{
			result.status = 400;
			result.error = "Remote attachments require a portable chat id.";
			return result;
		}
		uam::remote::RunnerClient client(
		    PlatformServicesFactory::Instance().process_service,
		    host);
		std::vector<std::filesystem::path> committed;
		std::size_t index = 0;
		for (const nlohmann::json& item : items)
		{
			if (!item.is_object()) continue;
			const std::string requested_kind = uam::nlohmann_json::TrimmedStringValue(
			    item, {attachment_fields::kKindField});
			const std::string attachment_kind = NormalizeStagedAttachmentKind(requested_kind);
			if (attachment_kind == attachment_frontend_fields::kDirectoryKind)
			{
				const std::string path = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kPathField});
				if (!uam::execution_hosts::IsAbsoluteRemotePath(host.platform, path))
				{ result.status = 400; result.error = "Choose an absolute directory on this SSH host."; break; }
				uam::remote::DirectoryListing listing;
				if (!client.ListDirectories(uam::paths::PathFromUtf8(path), listing, &result.error)) { result.status = 500; break; }
				if (!uam::execution_hosts::RemoteDirectoryMatchesRequest(host.platform, path, listing.directory))
				{ result.status = 502; result.error = "The SSH host returned a different directory for this attachment."; break; }
				MessageAttachment attachment;
				attachment.id = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kIdField});
				if (attachment.id.empty()) attachment.id = AttachmentId();
				attachment.name = SafeAttachmentName(uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kNameField}), "directory");
				attachment.kind = attachment_kind;
				attachment.path = listing.directory;
				attachment.copied = false;
				result.attachments.push_back(AttachmentToJson(attachment));
				++index;
				continue;
			}
			const std::string source_path_text = uam::nlohmann_json::TrimmedStringValue(
			    item, {attachment_fields::kPathField});
			MessageAttachment attachment;
			attachment.id = uam::nlohmann_json::TrimmedStringValue(
			    item, {attachment_fields::kIdField});
			if (attachment.id.empty()) attachment.id = AttachmentId();
			// A file over the in-memory limit is streamed from disk; everything else is loaded and checked whole.
			std::string bytes;
			std::filesystem::path streamed_source;
			std::uintmax_t streamed_size = 0;
			const bool streamed = uam::attachment_payload::IsStreamedSource(item, source_path_text, streamed_source, streamed_size, result.status, result.error);
			if (streamed && !result.error.empty()) break;
			if (!streamed && !uam::attachment_payload::Load(item, source_path_text, bytes, result.status, result.error)) break;

			const std::string fallback_name = source_path_text.empty()
			    ? "attachment"
			    : uam::paths::Utf8PathString(
			          uam::paths::PathFromUtf8(source_path_text).filename());
			attachment.name = SafeAttachmentName(
			    uam::strings::TrimOrFallback(uam::nlohmann_json::StringViewOrEmpty(
			        item, attachment_fields::kNameField), fallback_name), "attachment");
			attachment.kind = attachment_kind;
			attachment.mime_type = uam::nlohmann_json::TrimmedStringValue(
			    item, {attachment_frontend_fields::kMimeTypeInputField});
			const std::string relative = ".UAM/attachments/" + chat_id + "/" +
			    uam::time::SystemEpochMicrosecondsTokenNow() + "-" +
			    std::to_string(index) + "-" + attachment.name;
			const std::filesystem::path target = uam::paths::PathFromUtf8(
			    uam::execution_hosts::JoinRemotePath(host.platform, workspace_root, relative));
			std::string error;
			const std::string upload_id = "attachment-" + std::to_string(index) + "-" + uam::time::SystemEpochMicrosecondsTokenNow();
			const std::uintmax_t attachment_size = streamed ? streamed_size : bytes.size();
			// Removing the chip cancels the copy between chunks; the helper then drops its partial file.
			std::stop_source cancel;
			const bool uploaded = streamed
			    ? client.UploadFileFromPath(upload_id, target, streamed_source,
			          [&progress, &attachment, &cancel](const std::uintmax_t sent, const std::uintmax_t total)
			          {
				          if (uam::attachment_payload::ExchangeCanceled(attachment.id, false)) cancel.request_stop();
				          if (progress) progress(attachment.id, sent, total);
			          }, &error, cancel.get_token())
			    : client.UploadFile(upload_id, target, bytes, &error);
			if (uploaded && uam::attachment_payload::ExchangeCanceled(attachment.id, false))
			{
				(void)client.RemoveFile("canceled-" + std::to_string(index), target);
				result.status = 409;
				result.error = "The attachment copy was canceled.";
				break;
			}
			if (!uploaded)
			{
				// Helper error text can carry host paths; the log keeps the size and outcome only.
				uam::diagnostics::Write("[stageChatAttachments] Remote attachment upload failed: bytes=" + std::to_string(attachment_size) + " streamed=" + (streamed ? "1" : "0") + " detail=" + (error.empty() ? "none" : "helper_error"));
				result.status = 500;
				result.error = error.empty() ? "Remote attachment upload failed." : error;
				break;
			}
			committed.push_back(target);
			attachment.path = relative;
			if (host.platform == "windows" || host.platform == "Windows")
				std::ranges::replace(attachment.path, '/', '\\');
			attachment.size_bytes = attachment_size;
			attachment.copied = true;
			uam::staged_attachment_discard::ExchangeUnsent(attachment.path, uam::staged_attachment_discard::Unsent::Stage);
			// A streamed file is never held in memory, so it gets no stored preview.
			if (!streamed) attachment.preview_key = uam::attachment_preview::Store(data_root, bytes);
			result.attachments.push_back(AttachmentToJson(attachment));
			++index;
		}
		if (!result.error.empty())
		{
			// RemoveFile reconnects after a dropped connection. A host it cannot reach again keeps the rest for the
			// chat's delete sweep (each was staged above) rather than waiting out a reconnect per file.
			for (std::size_t cleanup = 0; cleanup < committed.size(); ++cleanup)
			{
				if (client.RemoveFile("cleanup-" + std::to_string(cleanup), committed[cleanup]) || client.IsConnected()) continue;
				uam::diagnostics::Write("[stageChatAttachments] Remote attachment cleanup stopped: host unreachable, copies_left=" + std::to_string(committed.size() - cleanup));
				break;
			}
			return result;
		}
		result.ok = true;
		return result;
	}
} // namespace

void UamQueryHandler::HandleCompactAcpSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	// Typed `/compact <instructions>` arrives here too; a non-string value is refused rather than dropped.
	const auto instructions = payload.find("instructions");
	if (instructions != payload.end() && !instructions->is_string() && !instructions->is_null())
	{
		cb->Failure(400, "Compaction instructions must be text.");
		return;
	}
	std::string error;
	bool instructions_used = false;
	if (!uam::CompactAcpSession(m_app, payload.value("chatId", ""), &error, instructions != payload.end() && instructions->is_string() ? instructions->get<std::string>() : std::string{}, &instructions_used))
	{
		cb->Failure(409, FailureDetailOrFallback(error, "Manual compaction could not be requested."));
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(nlohmann::json{{"accepted", true}, {"instructionsUsed", instructions_used}}.dump());
}

void UamQueryHandler::HandleSendAcpPrompt(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	// Before any check or wait: a copy a send has named is never discarded with a chip, even while that send is
	// still preparing or is later refused.
	if (const nlohmann::json* named = uam::nlohmann_json::FindArrayField(payload, attachment_frontend_fields::kAttachmentsField); named != nullptr)
	{
		for (const nlohmann::json& item : *named)
		{
			if (item.is_object()) uam::staged_attachment_discard::ExchangeUnsent(uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kPathField}), uam::staged_attachment_discard::Unsent::Submit);
		}
	}
	const std::string chat_id = payload.value("chatId", "");
	const std::string text = payload.value("text", "");
	const int missing_chat_status = chat_id.empty() || text.empty() ? 400 : 404;
	ChatSession* chat = FindChatOrFail(m_app, chat_id, cb, "Chat not found.", missing_chat_status);
	if (chat == nullptr)
	{
		return;
	}
	if (chat->AwaitsAutomationApproval())
	{
		// Ahead of the initial-mention route, which launches a child without passing through SendAcpPrompt.
		cb->Failure(409, kAwaitingAutomationApprovalError);
		return;
	}
	std::string error;
	if (!StagedAttachmentSourcesSupported(payload, error))
	{
		cb->Failure(400, error);
		return;
	}

	using namespace uam::query_handler_async;
	const ChatDomainService domain;
	const auto pending = m_app.branch_preparations.find(chat_id);
	if (pending != m_app.branch_preparations.end() && !pending->second.expired())
	{
		cb->Failure(409, "Wait for chat preparation to finish before sending another prompt.");
		return;
	}
	if (!chat->messages_loaded)
	{
		const std::shared_ptr<ChatDomainService::ColdHistoryPreparation> preparation = domain.BeginColdHistoryPreparation(m_app, chat_id);
		if (!preparation)
		{
			cb->Failure(409, "Chat history is changing; retry after it settles.");
			return;
		}
		const bool queued = RunAsyncCefQuery(m_asyncLifetime, cb,
		    [domain, preparation]()
		    {
			    std::string error;
			    return domain.LoadColdHistoryPreparation(*preparation, error)
			        ? AsyncSuccess(nlohmann::json::object())
			        : AsyncFailure(409, FailureDetailOrFallback(error, "Chat history changed or preparation was stopped."));
		    },
		    [this, browser, payload, cb, domain, preparation](AsyncCefResult& result)
		    {
			    if (!result.ok)
			    {
				    (void)domain.ConsumeBranchPreparation(m_app, preparation->identity.chat_id, preparation->ownership);
				    return;
			    }
			    if (!domain.CompleteColdHistoryPreparation(m_app, *preparation))
			    {
				    result = AsyncFailure(409, "Chat history changed or preparation was stopped; retry the prompt.");
				    return;
			    }
			    HandleSendAcpPrompt(browser, payload, cb);
			    result.callback_deferred = true;
		    }, TID_FILE_USER_BLOCKING);
		if (!queued) (void)domain.ConsumeBranchPreparation(m_app, chat_id, preparation->ownership);
		return;
	}

	if (!ChatProviderAvailableOrFail(m_app, *chat, cb))
	{
		return;
	}

	const std::vector<std::string> markdown_store_files = uam::nlohmann_json::StringArrayField(payload, "markdownStoreFiles");

	const std::vector<MessageAttachment> attachments = ParseStagedAttachments(payload);
	if (chat->provider_id == uam::provider_ids::kClaudeCli && chat->execution_host_id == uam::execution_hosts::kLocalHostId &&
	    !uam::attachment_preview::ValidateImageAttachmentFiles(uam::paths::ResolveWorkspaceRootPath(m_app, *chat), uam::structured_attachments::WithoutWorktreeCopies(*chat, attachments), error))
	{
		cb->Failure(400, error);
		return;
	}
	// After the cheap refusals, so a send that cannot start leaves no branch behind.
	if (ApplyPendingChatBranch(browser, *chat, cb, [this, browser, payload, cb]() { HandleSendAcpPrompt(browser, payload, cb); }))
		return;
	// Claimed here because every asynchronous re-entry above replays this handler and only admission below is once-only.
	std::string send_idempotency_id;
	if (const auto id_it = payload.find("sendIdempotencyId"); id_it != payload.end() && id_it->is_string() && uam::input_provenance::ValidOriginRequestId(id_it->get_ref<const std::string&>()))
		send_idempotency_id = id_it->get<std::string>();
	if (!send_idempotency_id.empty())
	{
		const auto claim = m_recentSendIds.Begin(chat_id, send_idempotency_id, payload.value("_uamOriginRequestId", std::string{}));
		if (claim.claim == uam::cef::SendIdempotencyWindow::Claim::InProgress)
		{
			cb->Failure(409, "This message is still being sent; check the chat before sending it again.");
			return;
		}
		if (claim.claim == uam::cef::SendIdempotencyWindow::Claim::Admitted)
		{
			// The earlier attempt's request ID lets the client show that admitted row as this message.
			nlohmann::json duplicate{{"duplicateSend", true}};
			if (!claim.origin_request_id.empty()) duplicate["originRequestId"] = claim.origin_request_id;
			cb->Success(duplicate.dump());
			return;
		}
	}
	// Shared by every path that can finish this send, so the last one to drop it releases an unsettled claim.
	const auto settlement = std::make_shared<uam::cef::SendIdempotencySettlement>(m_recentSendIds, m_asyncLifetime, chat_id, send_idempotency_id);
	const auto settle_send_id = [settlement](bool admitted) { settlement->Settle(admitted); };
	const bool goal_mode = payload.value("goalMode", false);
	const std::string goal_id = AcpPromptGoalIdFromPayload(payload);
	const bool computer_use_mode = payload.value("computerUseMode", false);
	const bool steer_now = payload.value("steerNow", false);
	// Plain-text initial mentions use witnessed creation and one-shot owned dispatch.
	// Saved history remains read-only; continuation requires its own admitted turn.
	constexpr bool managed_initial_producer_enabled = true;
	if (managed_initial_producer_enabled && chat->agent_run_id.empty() && markdown_store_files.empty() && attachments.empty() && !goal_mode && goal_id.empty() && !computer_use_mode && !steer_now)
	{
		const std::weak_ptr<void> lifetime = m_asyncLifetime;
		const auto complete = [this, lifetime, browser, cb, chat_id, settle_send_id](const uam::ManagedInitialMentionResult& result) -> bool
		{
			if (lifetime.expired())
				return false;
			settle_send_id(result.input_recorded);
			nlohmann::json receipt{{"inputRecorded", result.input_recorded}, {"delegationState", result.delegation_state == uam::ManagedInitialDelegationState::Committed ? "committed" : result.delegation_state == uam::ManagedInitialDelegationState::Uncertain ? "uncertain" : "rejected"}, {"parentMessage", nullptr}, {"parentMessageIndex", nullptr}, {"error", std::string(uam::strings::Utf8Prefix(result.error, 4096))}};
			if (result.input_recorded && result.parent_message)
			{
				ChatMessagePage page;
				page.chat.id = chat_id;
				page.chat.messages.push_back(*result.parent_message);
				page.start_index = result.parent_message_index;
				page.total_count = result.parent_message_index + 1;
				receipt["parentMessage"] = uam::StateSerializer::SerializeDetachedMessagePage(page, false, {}, false).at("messages").at(0);
				receipt["parentMessageIndex"] = result.parent_message_index;
			}
			if (result.delegation_state == uam::ManagedInitialDelegationState::Committed && !result.run_id.empty() && !result.transcript_chat_id.empty())
			{
				receipt["runId"] = result.run_id;
				receipt["transcriptChatId"] = result.transcript_chat_id;
			}
			uam::PushStateUpdateIfChanged(browser, m_app);
			cb->Success(nlohmann::json{{"managedMention", std::move(receipt)}}.dump());
			return true;
		};
		const auto admission = uam::AgentRunScheduler::TryBeginInitialMention(m_app, chat_id, text, complete, &error);
		if (admission == uam::ManagedInitialMentionAdmission::Pending)
			return;
		if (admission == uam::ManagedInitialMentionAdmission::Rejected)
		{
			uam::ManagedInitialMentionResult result;
			result.error = FailureDetailOrFallback(error, "The managed request was not recorded.");
			(void)complete(result);
			return;
		}
		// Unknown @name: no task, mutation or receipt was created; retain the ordinary Send route.
	}
	std::optional<std::string> origin_request_id;
	const auto origin_it = payload.find("_uamOriginRequestId");
	if (origin_it != payload.end() && origin_it->is_string())
		origin_request_id = origin_it->get<std::string>();
	std::optional<uam::AcpInputAdmission> input_admission;
	const bool sent = steer_now
	                    ? uam::SteerAcpPrompt(m_app, chat_id, text, markdown_store_files, attachments, goal_mode, &error, goal_id, computer_use_mode)
	                    : uam::SendAcpPrompt(m_app, chat_id, text, markdown_store_files, attachments, goal_mode, &error, goal_id, computer_use_mode, origin_request_id, &input_admission);
	if (!sent)
	{
		settle_send_id(false);
		cb->Failure(chat_id.empty() || text.empty() ? 400 : 500, FailureDetailOrFallback(error, "Failed to send ACP prompt."));
		return;
	}

	// This invocation's copied admission is independent of save acknowledgement.
	const std::optional<uam::AcpInputAdmission> captured_admission = input_admission;
	nlohmann::json response = nlohmann::json::object();
	if (!steer_now && captured_admission)
	{
		const auto& admission = *captured_admission;
		nlohmann::json value{{"nativeInputId", admission.native_input_id}};
		if (admission.origin_request_id) value["originRequestId"] = *admission.origin_request_id;
		switch (admission.kind)
		{
		case uam::AcpInputAdmission::Kind::Queued:
			value["kind"] = "queued";
			if (admission.queued) value["queued"] = {{"id", admission.queued->id}, {"revision", admission.queued->revision}};
			break;
		case uam::AcpInputAdmission::Kind::RecordedRow:
			value["kind"] = "recordedRow";
			if (admission.recorded_row) value["recordedRow"] = {{"rawRowIndex", admission.recorded_row->raw_row_index}, {"createdAt", admission.recorded_row->created_at}};
			break;
		case uam::AcpInputAdmission::Kind::PreparingWithoutRow:
			value["kind"] = "preparingWithoutRow";
			break;
		}
		response["inputAdmission"] = std::move(value);
	}
	const std::string response_json = response.dump();
	uam::PushStateUpdateIfChanged(browser, m_app);
	const std::weak_ptr<void> lifetime = m_asyncLifetime;
	const std::filesystem::path data_root = m_app.data_root;
	if (uam::DeferChatSaveResult(m_app, chat_id, [this, lifetime, data_root, browser, cb, response_json, settle_send_id](bool saved)
	{
		if (lifetime.expired()) return;
		uam::PushStateUpdateIfChanged(browser, m_app);
		const bool committed = saved && m_app.data_root == data_root;
		settle_send_id(committed);
		if (committed) cb->Success(response_json);
		else cb->Failure(500, "Prompt was not sent because chat history could not be saved.");
	})) return;
	settle_send_id(true);
	cb->Success(response_json);
}

void UamQueryHandler::HandleManageQueuedAcpPrompt(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = payload.value("chatId", "");
	const std::string operation = payload.value("operation", "");
	if (chat_id.empty())
	{
		cb->Failure(400, "Invalid queued prompt action.");
		return;
	}
	// A displayed receipt may precede full native history. Prepare that history for this explicit
	// action; a detached UI page is not authority to remove or resend an authored message.
	if ((operation == "remove" || operation == "retry") && payload.contains("expected"))
	{
		const auto& expected = payload["expected"];
		if (!expected.is_object() || !expected.contains("id") || !expected["id"].is_string() ||
		    expected["id"].get_ref<const std::string&>().empty() || !expected.contains("revision") ||
		    !expected["revision"].is_number_integer() || expected["revision"] < 1 ||
		    expected["revision"] > std::numeric_limits<int>::max() || !payload.contains("index") ||
		    !payload["index"].is_number_integer() || payload["index"] < 0 || payload["index"] > std::numeric_limits<int>::max())
		{
			cb->Failure(400, "Invalid retained message action.");
			return;
		}
		ChatSession* chat = ChatDomainService().FindChatById(m_app, chat_id);
		const auto receipt = chat ? std::ranges::find(chat->acp_queued_prompts,
		    expected["id"].get<std::string>(), &uam::AcpQueuedUserPromptState::id) : std::vector<uam::AcpQueuedUserPromptState>::iterator{};
		if (chat && !chat->messages_loaded && receipt != chat->acp_queued_prompts.end() &&
		    receipt->revision == expected["revision"].get<int>() && !receipt->prepared_for_delivery && receipt->existing_user_message_index >= 0)
		{
			using namespace uam::query_handler_async;
			const ChatDomainService domain;
			const auto preparation = domain.BeginColdHistoryPreparation(m_app, chat_id);
			if (!preparation)
			{
				cb->Failure(409, "This chat is being saved or prepared, so your input is kept; try again when it finishes.");
				return;
			}
			const auto incarnation = chat->metadata_incarnation;
			const std::string queue = ChatRepository::QueueAdmissionFingerprint(*chat);
			const auto worker = [domain, preparation]()
			{
				std::string error;
				return domain.LoadColdHistoryPreparation(*preparation, error)
				    ? AsyncSuccess(nlohmann::json::object())
				    : AsyncFailure(409, "Saved history could not be checked, so your input is kept; try again.");
			};
			const auto complete = [this, browser, payload, cb, domain, preparation, incarnation, queue](AsyncCefResult& result)
			{
				ChatSession* current = domain.FindChatById(m_app, preparation->identity.chat_id);
				if (!result.ok || !current || current->metadata_incarnation != incarnation ||
				    ChatRepository::QueueAdmissionFingerprint(*current) != queue)
				{
					(void)domain.ConsumeBranchPreparation(m_app, preparation->identity.chat_id, preparation->ownership);
					if (result.ok) result = AsyncFailure(409, "The kept message changed while it was being checked, so your input is kept.");
					return;
				}
				if (!domain.CompleteColdHistoryPreparation(m_app, *preparation))
				{
					result = AsyncFailure(409, "Chat history changed while it was being checked, so your input is kept; try again.");
					return;
				}
				HandleManageQueuedAcpPrompt(browser, payload, cb);
				result.callback_deferred = true;
			};
			const bool queued = m_queuedPromptHistoryDispatcherForTests
			    ? m_queuedPromptHistoryDispatcherForTests(cb, worker, complete)
			    : RunAsyncCefQuery(m_asyncLifetime, cb, worker, complete, TID_FILE_USER_BLOCKING);
			if (!queued) (void)domain.ConsumeBranchPreparation(m_app, chat_id, preparation->ownership);
			return;
		}
	}
	std::string error;
	bool ok = false;
	if (operation == "editUnsent")
	{
		if (!payload.contains("messageIndex") || !payload["messageIndex"].is_number_integer() || payload["messageIndex"] < 0 || payload["messageIndex"] > std::numeric_limits<int>::max() || !payload.contains("expectedMessagesDigest") || !payload["expectedMessagesDigest"].is_string() || payload["expectedMessagesDigest"].get_ref<const std::string&>().size() != 16 || !payload.contains("text") || !payload["text"].is_string())
		{
			cb->Failure(400, "Invalid unsent input edit.");
			return;
		}
		std::optional<std::vector<std::string>> retained_attachments, retained_skills;
		const auto selection = [&](const char* field, std::optional<std::vector<std::string>>& target)
		{
			if (!payload.contains(field))
				return true;
			const auto& values = payload[field];
			if (!values.is_array() || values.size() > 128)
				return false;
			target.emplace();
			for (const auto& value : values)
			{
				if (!value.is_string() || value.get_ref<const std::string&>().empty() || value.get_ref<const std::string&>().size() > 16384)
					return false;
				target->push_back(value.get<std::string>());
			}
			return true;
		};
		if (!selection("retainedAttachmentIds", retained_attachments) || !selection("retainedMarkdownStoreFiles", retained_skills))
		{
			cb->Failure(400, "Invalid unsent input file or skill selection.");
			return;
		}
		const int index = payload["messageIndex"].get<int>();
		if (!uam::EditUnsentAcpMessage(m_app, chat_id, index, payload["expectedMessagesDigest"].get<std::string>(), payload["text"].get<std::string>(), &error, retained_attachments, retained_skills))
		{
			cb->Failure(409, FailureDetailOrFallback(error, "The unsent input could not be edited."));
			return;
		}
		// This operation has already completed its full primary save. It neither
		// schedules a queue save nor acknowledges an unrelated pending save.
		const ChatSession* committed = ChatDomainService().FindChatById(m_app, chat_id);
		if (!committed)
		{
			cb->Failure(409, "The saved chat changed; refresh before editing again.");
			return;
		}
		auto page = uam::StateSerializer::SerializeMessagePage(*committed, 1, static_cast<std::size_t>(index) + 1, true);
		page["chatId"] = chat_id;
		page["unchanged"] = false;
		uam::PushStateUpdateIfChanged(browser, m_app);
		cb->Success(page.dump());
		return;
	}
	if (operation == "discardUnsent")
	{
		if (!payload.contains("messageIndex") || !payload["messageIndex"].is_number_integer() ||
		    payload["messageIndex"] < 0 || payload["messageIndex"] > std::numeric_limits<int>::max() ||
		    !payload.contains("expectedMessagesDigest") || !payload["expectedMessagesDigest"].is_string() ||
		    payload["expectedMessagesDigest"].get_ref<const std::string&>().size() != 16)
		{
			cb->Failure(400, "Invalid unsent prompt removal.");
			return;
		}
		ok = uam::DiscardUnsentAcpMessage(m_app, chat_id, payload["messageIndex"].get<int>(),
		    payload["expectedMessagesDigest"].get<std::string>(), &error);
	}
	else if (operation == "edit")
	{
		if (!payload.contains("promptId") || !payload["promptId"].is_string() ||
		    !payload.contains("expectedRevision") || !payload["expectedRevision"].is_number_integer() ||
		    payload["expectedRevision"] < 1 || payload["expectedRevision"] > std::numeric_limits<int>::max() ||
		    !payload.contains("text") || !payload["text"].is_string())
		{
			cb->Failure(400, "Invalid queued prompt edit.");
			return;
		}
		std::optional<std::vector<std::string>> retained_attachment_ids;
		if (payload.contains("retainedAttachmentIds"))
		{
			const nlohmann::json& values = payload["retainedAttachmentIds"];
			if (!values.is_array() || values.size() > 128)
			{
				cb->Failure(400, "Invalid queued prompt attachment selection.");
				return;
			}
			retained_attachment_ids.emplace();
			for (const nlohmann::json& value : values)
			{
				if (!value.is_string() || value.get_ref<const std::string&>().empty() || value.get_ref<const std::string&>().size() > 128)
				{
					cb->Failure(400, "Invalid queued prompt attachment selection.");
					return;
				}
				retained_attachment_ids->push_back(value.get<std::string>());
			}
		}
		ok = uam::EditQueuedAcpPrompt(m_app, chat_id, payload["promptId"].get<std::string>(), payload["expectedRevision"].get<int>(),
		    payload["text"].get<std::string>(), &error, retained_attachment_ids);
	}
	else if (operation == "reorder")
	{
		if (!payload.contains("expected") || !payload["expected"].is_array() ||
		    !payload.contains("orderedIds") || !payload["orderedIds"].is_array() || payload["expected"].size() > 32 || payload["orderedIds"].size() > 32)
		{
			cb->Failure(400, "Invalid queued prompt order.");
			return;
		}
		std::vector<std::pair<std::string, int>> expected;
		std::vector<std::string> ordered_ids;
		for (const nlohmann::json& entry : payload["expected"])
		{
			if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string() ||
			    !entry.contains("revision") || !entry["revision"].is_number_integer() ||
			    entry["revision"] < 1 || entry["revision"] > std::numeric_limits<int>::max())
			{
				cb->Failure(400, "Invalid queued prompt identity.");
				return;
			}
			expected.emplace_back(entry["id"].get<std::string>(), entry["revision"].get<int>());
		}
		for (const nlohmann::json& id : payload["orderedIds"])
		{
			if (!id.is_string())
			{
				cb->Failure(400, "Invalid queued prompt identity.");
				return;
			}
			ordered_ids.push_back(id.get<std::string>());
		}
		ok = uam::ReorderQueuedAcpPrompts(m_app, chat_id, expected, ordered_ids, &error);
	}
	else
	{
		if (!payload.contains("index") || !payload["index"].is_number_integer() ||
		    payload["index"] < 0 || payload["index"] > std::numeric_limits<int>::max() ||
		    (operation != "remove" && operation != "steer" && operation != "retry"))
		{
			cb->Failure(400, "Invalid queued prompt action.");
			return;
		}
		const int index = payload["index"].get<int>();
		std::optional<std::pair<std::string, int>> expected;
		if (payload.contains("expected"))
		{
			const nlohmann::json& identity = payload["expected"];
			if (!identity.is_object() || !identity.contains("id") || !identity["id"].is_string() || identity["id"].get<std::string>().empty() ||
			    !identity.contains("revision") || !identity["revision"].is_number_integer() ||
			    identity["revision"] < 1 || identity["revision"] > std::numeric_limits<int>::max())
			{
				cb->Failure(400, "Invalid queued prompt identity.");
				return;
			}
			expected = std::make_pair(identity["id"].get<std::string>(), identity["revision"].get<int>());
		}
		if (operation == "retry")
		{
			if (!expected) { cb->Failure(400, "Retained message identity is required for Retry."); return; }
			ok = uam::RetryQueuedAcpPrompt(m_app, chat_id, *expected, &error);
		}
		else ok = operation == "steer"
		    ? uam::SteerQueuedAcpPrompt(m_app, chat_id, static_cast<std::size_t>(index), &error, expected)
		    : uam::RemoveQueuedAcpPrompt(m_app, chat_id, static_cast<std::size_t>(index), &error, expected);
	}

	if (!ok)
	{
		cb->Failure(409, FailureDetailOrFallback(error, "Failed to update queued prompt."));
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	const std::weak_ptr<void> lifetime = m_asyncLifetime;
	const std::filesystem::path data_root = m_app.data_root;
	if (uam::DeferChatSaveResult(m_app, chat_id, [this, lifetime, data_root, browser, cb](bool saved)
	{
		if (lifetime.expired()) return;
		uam::PushStateUpdateIfChanged(browser, m_app);
		if (saved && m_app.data_root == data_root) cb->Success("{}");
		else cb->Failure(500, "Queued prompts could not be saved.");
	})) return;
	cb->Success("{}");
}

void UamQueryHandler::HandleResumeQueuedAcpPrompts(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	if (!payload.contains("chatId") || !payload["chatId"].is_string() || payload["chatId"].get<std::string>().empty() ||
	    !payload.contains("expected") || !payload["expected"].is_array() || payload["expected"].empty() || payload["expected"].size() > 32)
	{
		cb->Failure(400, "Invalid held queue action.");
		return;
	}
	std::vector<std::pair<std::string, int>> expected;
	for (const nlohmann::json& entry : payload["expected"])
	{
		if (!entry.is_object() || !entry.contains("id") || !entry["id"].is_string() || entry["id"].get<std::string>().empty() ||
		    !entry.contains("revision") || !entry["revision"].is_number_integer() || entry["revision"] < 1 ||
		    entry["revision"] > std::numeric_limits<int>::max())
		{
			cb->Failure(400, "Invalid queued prompt identity.");
			return;
		}
		expected.emplace_back(entry["id"].get<std::string>(), entry["revision"].get<int>());
	}
	std::string error;
	if (!uam::ResumeQueuedAcpPrompts(m_app, payload["chatId"].get<std::string>(), expected, &error))
	{
		cb->Failure(409, FailureDetailOrFallback(error, "Failed to resume the held queue."));
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	const std::weak_ptr<void> lifetime = m_asyncLifetime;
	const std::filesystem::path data_root = m_app.data_root;
	const std::string chat_id = payload["chatId"].get<std::string>();
	if (uam::DeferChatSaveResult(m_app, chat_id, [this, lifetime, data_root, browser, cb](bool saved)
	{
		if (lifetime.expired()) return;
		uam::PushStateUpdateIfChanged(browser, m_app);
		if (saved && m_app.data_root == data_root) cb->Success("{}");
		else cb->Failure(500, "Queued prompts could not be saved.");
	})) return;
	cb->Success("{}");
}

void UamQueryHandler::HandleDiscoverProviderModels(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = uam::strings::Trim(payload.value("chatId", ""));
	ChatSession* chat = chat_id.empty() ? nullptr : FindChatOrFail(m_app, chat_id, cb, "Chat not found.");
	if (!chat_id.empty() && chat == nullptr) return;
	if (chat != nullptr && !ChatProviderAvailableOrFail(m_app, *chat, cb)) return;

	std::string provider_id;
	std::string workspace_directory;
	std::string execution_host_id = std::string(uam::execution_hosts::kLocalHostId);
	if (chat != nullptr)
	{
		provider_id = chat->provider_id;
		workspace_directory = uam::paths::PortablePathString(uam::paths::ResolveWorkspaceRootPath(m_app, *chat));
		execution_host_id = uam::strings::NonEmptyOrFallback(
		    uam::strings::Trim(chat->execution_host_id),
		    std::string(uam::execution_hosts::kLocalHostId));
	}
	else
	{
		provider_id = uam::provider_ids::NormalizeCliProviderAliasOrSelf(uam::strings::Trim(payload.value("providerId", "")));
		const ProviderProfile* provider = ProviderProfileStore::FindById(m_app.provider_profiles, provider_id);
		if (provider == nullptr || !provider->supports_structured)
		{
			cb->Failure(400, "A valid structured provider is required for model discovery.");
			return;
		}
		execution_host_id = uam::strings::NonEmptyOrFallback(
		    uam::strings::Trim(payload.value("executionHostId", "local")),
		    std::string(uam::execution_hosts::kLocalHostId));
		const ExecutionHost* execution_host = uam::execution_hosts::Find(
		    m_app.settings.execution_hosts, execution_host_id);
		if (execution_host == nullptr)
		{
			cb->Failure(400, "The selected execution host no longer exists.");
			return;
		}
		const std::string requested_workspace_text = uam::strings::Trim(payload.value("workspaceDirectory", ""));
		if (requested_workspace_text.empty())
		{
			cb->Failure(400, "Model discovery requires a configured workspace folder.");
			return;
		}
		if (execution_host->id != uam::execution_hosts::kLocalHostId)
		{
			if (!uam::remote::CanAttemptRunnerConnection(*execution_host))
			{
				cb->Failure(409, "The selected remote runner is not ready.");
				return;
			}
			if (!uam::execution_hosts::IsAbsoluteRemotePath(
			        execution_host->platform, requested_workspace_text))
			{
				cb->Failure(400, "Model discovery requires an absolute remote workspace path.");
				return;
			}
			workspace_directory = requested_workspace_text;
		}
		else
		{
			const std::filesystem::path absolute_workspace = uam::paths::AbsolutePathNoThrow(
			    PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(requested_workspace_text));
			const std::filesystem::path requested_workspace = uam::paths::NormalizeExistingPath(absolute_workspace);
			const auto matching_folder = std::ranges::find_if(
			    m_app.folders, [&requested_workspace](const ChatFolder& folder) {
				    if (!uam::paths::IsControllerLocalWorkspace(folder)) return false;
				    const std::filesystem::path folder_workspace =
				        uam::paths::NormalizeExistingPath(uam::paths::AbsolutePathNoThrow(
				            PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(
				                folder.directory)));
				    return !requested_workspace.empty() && folder_workspace == requested_workspace;
			    });
			if (matching_folder == m_app.folders.end())
			{
				// The picker also uses the resolved workspace of an existing chat, including its worktree.
				// Match the same path we publish to the picker, without probing every chat on disk.
				const std::filesystem::path advertised_workspace = absolute_workspace.lexically_normal();
				const bool matches_chat = !requested_workspace.empty() && std::ranges::any_of(
				    m_app.chats, [&](const ChatSession& candidate) {
					    const bool has_saved_workspace = !uam::strings::IsBlank(candidate.workspace_directory) ||
					                                     uam::paths::HasGitWorktreeDirectory(candidate);
					    return has_saved_workspace && !candidate.imported_read_only &&
					           uam::paths::IsControllerLocalWorkspace(candidate) &&
					           uam::paths::ResolveWorkspaceRootPath(m_app, candidate).lexically_normal() == advertised_workspace;
				    });
				if (!matches_chat)
				{
					cb->Failure(400, "Model discovery requires a configured folder or an existing chat workspace.");
					return;
				}
			}
			workspace_directory = uam::paths::PortablePathString(requested_workspace);
		}
	}
	if (m_app.provider_model_catalog == nullptr)
	{
		cb->Failure(500, "Provider model catalog is unavailable.");
		return;
	}
	if (execution_host_id == uam::execution_hosts::kLocalHostId &&
	    uam::provider_ids::NormalizeCliProviderAliasOrSelf(provider_id) == uam::provider_ids::kOpenCodeCli &&
	    uam::provider_availability::IsEnabled(m_app.settings, provider_id, execution_host_id))
	{
		(void)m_app.provider_model_catalog->StartConfiguredOpenCodeRefresh();
	}
	// A request the UI makes by itself (opening a model menu, showing a chat on the phone) is skipped while the cached
	// models are current or were already refreshed this run. Refresh and Retry always ask the provider.
	const bool automatic = payload.value("automatic", false);
	// Refresh and Retry are also the user's manual retry of an account refusal recorded for this provider and computer.
	if (!automatic) (void)m_app.provider_model_catalog->ClearAccountRefusal(provider_id, execution_host_id);
	const bool should_start = automatic
	    ? m_app.provider_model_catalog->BeginDiscoveryIfStale(provider_id, workspace_directory, execution_host_id)
	    : m_app.provider_model_catalog->BeginDiscovery(provider_id, workspace_directory, execution_host_id);
	if (!should_start)
	{
		const bool pending = m_app.provider_model_catalog->IsDiscoveryPending(provider_id, workspace_directory, execution_host_id);
		// A skipped automatic request is "current" only when there are models to show. A refresh that failed earlier
		// in this run answers with its stored error, so the menu is never empty without an explanation.
		const std::string stored_error = automatic && !pending
		    ? m_app.provider_model_catalog->GetProviderRefreshError(provider_id, workspace_directory, execution_host_id) : std::string{};
		const bool has_models = automatic && !pending &&
		    !m_app.provider_model_catalog->GetCachedProviderModels(provider_id, workspace_directory, execution_host_id).empty();
		uam::PushStateUpdateIfChanged(browser, m_app);
		if (!stored_error.empty()) cb->Failure(500, stored_error);
		else cb->Success(nlohmann::json{{"started", false}, {"pending", pending}, {"current", has_models}}.dump());
		return;
	}
	std::string error;
	bool admission_held = false;
	const bool started = uam::StartEphemeralAcpModelDiscovery(
	    m_app, provider_id, workspace_directory, execution_host_id, &error, &admission_held);
	if (!started && admission_held)
	{
		// The computer is at its background budget or busy: the discovery keeps its place and starts by itself.
		uam::QueueAcpModelDiscoveryAdmissionRetry(m_app, provider_id, workspace_directory, execution_host_id);
		uam::PushStateUpdateIfChanged(browser, m_app);
		cb->Success(nlohmann::json{{"started", false}, {"pending", true}, {"waiting", error}}.dump());
		return;
	}
	if (!started)
	{
		if (uam::QueueAcpModelDiscoveryCompatibilityRetry(
		        m_app, std::string{}, provider_id,
		        workspace_directory, execution_host_id, error))
		{
			uam::PushStateUpdateIfChanged(browser, m_app);
			cb->Success(nlohmann::json{{"started", false}, {"pending", true}, {"compatibilityBlocked", true}}.dump());
			return;
		}
		m_app.provider_model_catalog->RememberRefreshFailure(provider_id,
		    FailureDetailOrFallback(error, "Provider model discovery failed to start."),
		    workspace_directory, execution_host_id);
		uam::PushStateUpdateIfChanged(browser, m_app);
		cb->Failure(500, FailureDetailOrFallback(error, "Provider model discovery failed to start."));
		return;
	}
	m_app.provider_model_catalog->MarkDiscoveryLaunchStarted(
	    provider_id, workspace_directory, execution_host_id);
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(nlohmann::json{{"started", true}, {"pending", true}}.dump());
}

void UamQueryHandler::HandleSetAcpConfigOption(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = uam::strings::Trim(payload.value("chatId", ""));
	const std::string config_id = uam::strings::Trim(payload.value("configId", ""));
	const std::string value = uam::strings::Trim(payload.value("value", ""));
	if (chat_id.empty() || config_id.empty() || value.empty() || config_id.size() > 256 || value.size() > 512)
	{
		cb->Failure(400, "A valid chat, config option, and value are required.");
		return;
	}
	// The provider's model option is the chat's own model, so it is saved and applied as that.
	if (uam::ChatSettingOfAcpConfigOption(m_app, chat_id, config_id) == uam::AcpChatSetting::Model)
	{
		HandleSetChatModel(browser, {{"chatId", chat_id}, {"modelId", value}}, cb);
		return;
	}
	std::string error;
	if (!uam::SetAcpSessionConfigOption(m_app, chat_id, config_id, value, &error))
	{
		cb->Failure(409, FailureDetailOrFallback(error, "Failed to set provider model variant."));
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(nlohmann::json{{"pending", true}}.dump());
}

void UamQueryHandler::HandleSetNativeModelOption(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	HandleNativeModelOptions(browser, payload, cb, false);
}

void UamQueryHandler::HandleRefreshNativeModelOptions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	HandleNativeModelOptions(browser, payload, cb, true);
}

void UamQueryHandler::HandleNativeModelOptions(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb, bool refresh)
{
	if (!payload.is_object())
	{
		cb->Failure(400, "Native model options require an owned session request.");
		return;
	}
	nlohmann::json expected = nlohmann::json::object();
	for (const char* key : {"chatId", "nativeSessionId", "executionHostId", "lifetime"})
	{
		const auto value = payload.find(key);
		if (value == payload.end() || !value->is_string() || value->get_ref<const std::string&>().empty() || value->get_ref<const std::string&>().size() > 512)
		{
			cb->Failure(400, "Native model options require the current chat, session, host and lifetime.");
			return;
		}
		expected[key] = *value;
	}
	std::string option_id;
	if (!refresh)
	{
		const auto option = payload.find("optionId");
		const auto value = payload.find("value");
		if (option == payload.end() || !option->is_string() || option->get_ref<const std::string&>().empty() || option->get_ref<const std::string&>().size() > 128 || value == payload.end() || (!value->is_null() && (!value->is_string() || value->get_ref<const std::string&>().empty() || value->get_ref<const std::string&>().size() > 512)))
		{
			cb->Failure(400, "A native model option and an exact string or Default value are required.");
			return;
		}
		option_id = option->get<std::string>();
	}
	const std::string chat_id = expected["chatId"].get<std::string>();
	ChatSession* chat = FindChatOrFail(m_app, chat_id, cb, "Chat not found.");
	if (chat == nullptr)
		return;
	uam::AcpSessionState* session = uam::FindAcpSessionForChat(m_app, chat_id);
	if (chat->imported_read_only || session == nullptr || session->model_discovery_only || session->goal_internal_session || !session->managed_agent_run_id.empty() || session->provider_id != chat->provider_id || session->session_id != expected["nativeSessionId"].get_ref<const std::string&>() || session->process_execution_host_id != expected["executionHostId"].get_ref<const std::string&>())
	{
		cb->Failure(409, "The model options changed; refresh the chat and try again.");
		return;
	}
	const IProviderRuntime& runtime = ProviderRuntimeRegistry::ResolveById(session->provider_id);
	const nlohmann::json projection = runtime.OnAcpNativeModelOptionsForFrontend(*session);
	bool owned = false;
	if (projection.is_object())
		for (auto item = projection.begin(); item != projection.end(); ++item)
			if ((refresh || item.key() == option_id) && item->is_object() && item->contains("ownership") && (*item)["ownership"] == expected)
			{
				owned = true;
				break;
			}
	if (!owned)
	{
		cb->Failure(409, "The model options changed or are unavailable; refresh the chat and try again.");
		return;
	}
	std::string error;
	const bool admitted = refresh ? runtime.OnAcpRefreshNativeModelOptions(m_app, *session, *chat, &error) : runtime.OnAcpRequestNativeModelOption(m_app, *session, *chat, option_id, payload.at("value"), expected, &error);
	if (!admitted)
	{
		cb->Failure(409, FailureDetailOrFallback(error, "The provider could not accept the native model option request."));
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success(nlohmann::json{{"pending", true}}.dump());
}

void UamQueryHandler::HandleStageChatAttachments(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = payload.value("chatId", "");
	if (chat_id.empty())
	{
		cb->Failure(400, "Missing chat id.");
		return;
	}

	ChatSession* chat = FindChatOrFail(m_app, chat_id, cb, "Chat not found.");
	if (chat == nullptr)
	{
		return;
	}

	const nlohmann::json* items = uam::nlohmann_json::FindArrayField(payload, attachment_frontend_fields::kItemsField);
	if (items == nullptr)
	{
		cb->Failure(400, "Attachment staging requires an items array.");
		return;
	}
	const std::filesystem::path workspace_root = uam::paths::ResolveWorkspaceRootPath(m_app, *chat);
	if (workspace_root.empty())
	{
		cb->Failure(400, "Chat has no workspace directory.");
		return;
	}
	if (uam::SavedChangesInPlaceOfWorktree(m_app.data_root, *chat))
	{
		cb->Failure(409, std::string(uam::kWorktreeReducedMessage));
		return;
	}
	const ExecutionHost* execution_host = uam::execution_hosts::Find(
	    m_app.settings.execution_hosts, chat->execution_host_id);
	if (execution_host == nullptr)
	{
		cb->Failure(409, "The chat's execution host no longer exists.");
		return;
	}
	const bool remote = execution_host->id != uam::execution_hosts::kLocalHostId;
	const std::function<void(uam::query_handler_async::AsyncCefResult&)> complete = [this, chat_id, workspace_root, host = *execution_host](uam::query_handler_async::AsyncCefResult& response)
	{
		ChatSession* current = ChatDomainService().FindChatById(m_app, chat_id);
		const ExecutionHost* current_host = current == nullptr ? nullptr :
		    uam::execution_hosts::Find(m_app.settings.execution_hosts, current->execution_host_id);
		if (current == nullptr || current->imported_read_only || current_host == nullptr ||
		    !uam::execution_hosts::SameConnection(*current_host, host) ||
		    uam::paths::ResolveWorkspaceRootPath(m_app, *current) != workspace_root)
		{
			response = uam::query_handler_async::AsyncFailure(409, "Chat workspace or execution host changed while attachments were staging.");
		}
	};
	// A copy can run for minutes, so it gets a slow-query thread rather than the shared file lane that VCS status,
	// memory and saved-history reads use. A missing runner falls back to that lane.
	const CefRefPtr<CefTaskRunner> staging_runner = SlowQueryRunner("attachment:" + chat_id);
	// Progress for files copied from disk in chunks, at most five updates a second per request plus the last one.
	const AttachmentProgress progress = [browser, chat_id, last = std::make_shared<std::chrono::steady_clock::time_point>()](const std::string& attachment_id, const std::uintmax_t copied, const std::uintmax_t total)
	{
		const auto now = std::chrono::steady_clock::now();
		if (copied < total && now - *last < std::chrono::milliseconds(200)) return;
		*last = now;
		uam::PushAttachmentProgress(browser, chat_id, attachment_id, copied, total);
	};
	if (remote)
	{
		if (!uam::remote::CanAttemptRunnerConnection(*execution_host) ||
		    !uam::execution_hosts::IsAbsoluteRemotePath(execution_host->platform,
		        uam::paths::Utf8PathString(workspace_root)))
		{
			cb->Failure(409, "The selected remote runner or workspace is not ready.");
			return;
		}
		auto result = std::make_shared<RemoteAttachmentResult>();
		uam::query_handler_async::RunAsyncCefQuery(staging_runner, m_asyncLifetime,
		    cb,
		    [items = *items, host = *execution_host, chat_id,
		     workspace = uam::paths::Utf8PathString(workspace_root), data_root = m_app.data_root, result, progress]()
		    {
			    *result = StageRemoteAttachments(items, host, chat_id, workspace, data_root, progress);
			    return result->ok
			        ? uam::query_handler_async::AsyncSuccess(
			              {{"attachments", result->attachments}})
			        : uam::query_handler_async::AsyncFailure(result->status, result->error);
		    }, complete, TID_FILE_USER_VISIBLE);
		return;
	}

	uam::query_handler_async::RunAsyncCefQuery(staging_runner, m_asyncLifetime, cb,
	    [items = *items, workspace_root, chat_id, data_root = m_app.data_root, progress]()
	    {
		std::error_code ec;
		if (!uam::paths::CreateDirectoriesNoThrow(workspace_root, &ec))
		{
			return uam::query_handler_async::AsyncFailure(500, "Failed to create workspace directory.");
		}

		const std::filesystem::path workspace_data_root = workspace_root / ".UAM";
		if (!PlatformServicesFactory::Instance().path_service.EnsureHiddenDirectory(workspace_data_root, &ec))
		{
			return uam::query_handler_async::AsyncFailure(500, "Failed to create workspace data directory.");
		}

		const std::filesystem::path attachment_root = workspace_data_root / "attachments" / chat_id;
		if (!uam::paths::CreateDirectoriesNoThrow(attachment_root, &ec))
		{
			return uam::query_handler_async::AsyncFailure(500, "Failed to create attachment directory.");
		}

		auto staged = nlohmann::json::array();
		// Copies already written are removed when a later item fails, as SSH staging does.
		std::vector<std::filesystem::path> written;
		const auto fail = [&written](const int status, const std::string& message)
		{
			for (const std::filesystem::path& path : written)
			{
				std::error_code remove_error;
				std::filesystem::remove(path, remove_error);
			}
			return uam::query_handler_async::AsyncFailure(status, message);
		};
		std::size_t index = 0;
		for (const nlohmann::json& item : items)
		{
			if (!item.is_object())
			{
				continue;
			}

			const std::string requested_kind = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kKindField});
			const std::string mime_type = uam::nlohmann_json::TrimmedStringValue(item, {attachment_frontend_fields::kMimeTypeInputField});
			const std::string source_path_text = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kPathField});
			const std::string attachment_kind = NormalizeStagedAttachmentKind(requested_kind);
			const bool is_directory = attachment_kind == attachment_frontend_fields::kDirectoryKind;
			MessageAttachment attachment;
			attachment.id = uam::nlohmann_json::TrimmedStringValue(item, {attachment_fields::kIdField});
			if (attachment.id.empty())
			{
				attachment.id = AttachmentId();
			}
			const std::string fallback_name = source_path_text.empty() ? "attachment" : uam::paths::Utf8PathString(uam::paths::PathFromUtf8(source_path_text).filename());
			attachment.name = SafeAttachmentName(uam::strings::TrimOrFallback(uam::nlohmann_json::StringViewOrEmpty(item, attachment_fields::kNameField), fallback_name), "attachment");
			attachment.kind = attachment_kind;
			attachment.mime_type = mime_type;

			if (is_directory)
			{
				if (source_path_text.empty())
				{
					return fail(400, "Directory attachments require a filesystem path.");
				}
				const std::filesystem::path source_path = PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(source_path_text);
				if (!uam::paths::IsDirectoryNoThrow(source_path))
				{
					uam::diagnostics::Write("[stageChatAttachments] Directory attachment does not exist: " + source_path_text);
					return fail(400, "The attached folder no longer exists.");
				}
				attachment.path = PathForPrompt(workspace_root, source_path);
				attachment.copied = false;
				staged.push_back(AttachmentToJson(attachment));
				continue;
			}

			// A file over the in-memory limit is copied from disk in chunks; everything else is loaded and checked whole.
			std::string bytes;
			int load_status = 500;
			std::string load_error;
			std::filesystem::path streamed_source;
			std::uintmax_t streamed_size = 0;
			const bool streamed = uam::attachment_payload::IsStreamedSource(item, source_path_text, streamed_source, streamed_size, load_status, load_error);
			if ((streamed && !load_error.empty()) || (!streamed && !uam::attachment_payload::Load(item, source_path_text, bytes, load_status, load_error)))
			{
				return fail(load_status, load_error);
			}

			const std::string prefix = uam::time::SystemEpochMicrosecondsTokenNow() + "-" + std::to_string(index++);
			const std::filesystem::path target = attachment_root / (prefix + "-" + attachment.name);
			if (streamed)
			{
				if (!uam::attachment_payload::CopyStreamed(streamed_source, target, streamed_size,
				        [&progress, &attachment](const std::uintmax_t copied, const std::uintmax_t total) { if (progress) progress(attachment.id, copied, total); }, load_error,
				        [&attachment] { return uam::attachment_payload::ExchangeCanceled(attachment.id, false); }))
				{
					return fail(500, load_error);
				}
			}
			else if (!uam::io::WriteBinaryFile(target, bytes))
			{
				return fail(500, "Failed to write attachment.");
			}
			written.push_back(target);
			attachment.path = PathForPrompt(workspace_root, target);
			attachment.preview_origin_path = uam::paths::Utf8PathString(std::filesystem::absolute(target));
			if (!streamed) attachment.preview_key = uam::attachment_preview::Store(data_root, bytes);
			attachment.size_bytes = streamed ? streamed_size : bytes.size();
			attachment.copied = true;
			uam::staged_attachment_discard::ExchangeUnsent(attachment.path, uam::staged_attachment_discard::Unsent::Stage);
			staged.push_back(AttachmentToJson(attachment));
		}

		return uam::query_handler_async::AsyncSuccess({{"attachments", staged}});
	    }, complete, TID_FILE_USER_VISIBLE);
}

namespace
{
	/// Regular files among `paths`, each with its name and size, for the composer to stage by path.
	nlohmann::json AttachmentFileEntries(const std::vector<std::string>& paths)
	{
		nlohmann::json files = nlohmann::json::array();
		for (const std::string& text : paths)
		{
			const std::filesystem::path path = uam::paths::PathFromUtf8(text);
			const std::optional<std::uintmax_t> size = uam::paths::FileSizeNoThrow(path);
			if (!size || !uam::paths::IsRegularFileNoThrow(path))
			{
				continue;
			}
			files.push_back({{"path", text}, {"name", uam::paths::Utf8PathString(path.filename())}, {"size", *size}});
		}
		return files;
	}

	class AttachmentFileDialogCallback final : public CefRunFileDialogCallback
	{
	  public:
		AttachmentFileDialogCallback(std::weak_ptr<void> lifetime, CefRefPtr<CefMessageRouterBrowserSide::Callback> callback) : m_lifetime(std::move(lifetime)), m_callback(std::move(callback)) {}
		void OnFileDialogDismissed(const std::vector<CefString>& file_paths) override
		{
			std::vector<std::string> paths;
			for (const CefString& path : file_paths)
			{
				paths.push_back(path.ToString());
			}
			// Sizes are read off the UI thread: a picked file can sit on a slow or dead network share.
			uam::query_handler_async::RunAsyncCefQuery(m_lifetime, m_callback, [paths]() { return uam::query_handler_async::AsyncSuccess({{"files", AttachmentFileEntries(paths)}}); });
		}

	  private:
		std::weak_ptr<void> m_lifetime;
		CefRefPtr<CefMessageRouterBrowserSide::Callback> m_callback;
		IMPLEMENT_REFCOUNTING(AttachmentFileDialogCallback);
	};
} // namespace

// The desktop composer picks files through the native dialog so each attachment has a path to copy from; the
// renderer's own file input gives bytes only. Never offered to the phone companion.
void UamQueryHandler::HandlePickChatAttachmentFiles(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	(void)payload;
	if (m_dispatchingCompanion || browser == nullptr || browser->GetHost() == nullptr)
	{
		cb->Failure(403, "Files can be picked only from the desktop app.");
		return;
	}
	browser->GetHost()->RunFileDialog(FILE_DIALOG_OPEN_MULTIPLE, "Attach files", CefString(), {}, new AttachmentFileDialogCallback(m_asyncLifetime, cb));
}

void UamQueryHandler::HandleTakeDroppedAttachmentPaths(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	(void)browser;
	(void)payload;
	if (m_dispatchingCompanion)
	{
		cb->Failure(403, "Dropped files are available only in the desktop app.");
		return;
	}
	uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb, [paths = uam::cef::ExchangeDroppedAttachmentPaths()]() { return uam::query_handler_async::AsyncSuccess({{"files", AttachmentFileEntries(paths)}}); });
}

// The composer calls this when a chip is removed while its file is still being copied.
void UamQueryHandler::HandleCancelChatAttachmentStaging(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	(void)browser;
	const std::string attachment_id = payload.value("attachmentId", "");
	if (attachment_id.empty() || attachment_id.size() > 1024)
	{
		cb->Failure(400, "An attachment id is required.");
		return;
	}
	uam::attachment_payload::ExchangeCanceled(attachment_id, true);
	cb->Success("{}");
}

// The composer calls this when the user removes a chip whose copy already finished. Only a copy this chat staged
// and nothing has sent, queued or recorded is deleted; a sent attachment keeps its file.
void UamQueryHandler::HandleDiscardStagedChatAttachment(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	(void)browser;
	const std::string chat_id = payload.value("chatId", "");
	const std::string path = payload.value("path", "");
	ChatSession* chat = FindChatOrFail(m_app, chat_id, cb, "Chat not found.");
	if (chat == nullptr)
	{
		return;
	}
	if (m_dispatchingCompanion || !uam::staged_attachment_discard::IsStagedCopyPath(path, chat_id))
	{
		cb->Failure(400, "Only an attachment copy staged for this chat can be discarded.");
		return;
	}
	const std::filesystem::path workspace_root = uam::paths::ResolveWorkspaceRootPath(m_app, *chat);
	const ExecutionHost* execution_host = uam::execution_hosts::Find(m_app.settings.execution_hosts, chat->execution_host_id);
	// Taken out of the unsent set here, on the UI thread, so a send that arrives later cannot race the delete below.
	if (uam::staged_attachment_discard::IsReferenced(m_app, path) || workspace_root.empty() || execution_host == nullptr ||
	    !uam::staged_attachment_discard::ExchangeUnsent(path, uam::staged_attachment_discard::Unsent::TakeForDiscard))
	{
		cb->Success(R"({"removed":false})");
		return;
	}
	const std::string portable = uam::staged_attachment_discard::Portable(path);
	const bool remote = execution_host->id != uam::execution_hosts::kLocalHostId;
	uam::query_handler_async::RunAsyncCefQuery(SlowQueryRunner("attachment:" + chat_id), m_asyncLifetime, cb,
	    [remote, host = *execution_host, workspace_root, portable]()
	    {
		    bool removed = false;
		    if (remote)
		    {
			    uam::remote::RunnerClient client(PlatformServicesFactory::Instance().process_service, host);
			    removed = uam::remote::CanAttemptRunnerConnection(host) && client.Connect(nullptr) &&
			              client.RemoveFile("discard-" + uam::time::SystemEpochMicrosecondsTokenNow(),
			                  uam::paths::PathFromUtf8(uam::execution_hosts::JoinRemotePath(host.platform, uam::paths::Utf8PathString(workspace_root), portable)));
		    }
		    else
		    {
			    const std::filesystem::path target = workspace_root / uam::paths::PathFromUtf8(portable);
			    removed = uam::paths::IsRegularFileNoThrow(target) && uam::paths::RemoveFileNoThrow(target);
		    }
		    uam::diagnostics::Write(std::string("[stageChatAttachments] Unsent attachment copy discarded: remote=") + (remote ? "1" : "0") + " removed=" + (removed ? "1" : "0"));
		    return uam::query_handler_async::AsyncSuccess({{"removed", removed}});
	    }, {}, TID_FILE_USER_VISIBLE);
}

void UamQueryHandler::HandleCancelAcpTurn(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = payload.value("chatId", "");

	std::string error;
	// A desktop Cancel turn keeps queued input and holds it, so nothing sends until the user resumes or removes it.
	// The phone has no Resume control yet, so a companion cancel keeps the earlier discard (pending the owner's decision).
	const bool hold_queue = !m_dispatchingCompanion;
	if (!uam::CancelAcpTurn(m_app, chat_id, &error, true, hold_queue, hold_queue))
	{
		// A refusal that names its own cause wins over the flags below: this call stopped nothing.
		if (error == "Could not save quota continuation cancellation.")
		{
			cb->Failure(500, "The quota wait could not be cancelled because its state could not be saved.");
			return;
		}
		if (error.starts_with("Held prompts could not be discarded because ") ||
		    error == "The referenced unsent draft has pending delivery or later work. Remove it after that settles.")
		{
			cb->Failure(500, error);
			return;
		}
		// A remote stop in flight, or one UAM is reconnecting to confirm (helper not reattached), is progress.
		const uam::AcpSessionState* session = uam::FindAcpSessionForChat(m_app, chat_id);
		if (session != nullptr && (session->remote_stop_pending || (session->remote_stop_unconfirmed && !session->running)))
		{
			if (m_app.pr_watch_service != nullptr) (void)m_app.pr_watch_service->EndWatchesForChat(chat_id);
			if (m_app.timer_service != nullptr) (void)m_app.timer_service->CancelWakesForChat(chat_id);
			uam::PushStateUpdateIfChanged(browser, m_app);
			cb->Success(R"({"pending":true})");
			return;
		}
		// Transport errors and the status line can carry OS text; only fixed runtime wording reaches the notice.
		uam::diagnostics::Write("[cancelAcpTurn] Cancel was refused; the runtime diagnostics hold the cause.");
		cb->Failure(500, "The turn could not be cancelled.");
		return;
	}

	// Pressing Stop also ends the chat's pull request watches and scheduled follow-ups, so a later wake cannot restart the work.
	if (m_app.pr_watch_service != nullptr) (void)m_app.pr_watch_service->EndWatchesForChat(chat_id);
	if (m_app.timer_service != nullptr) (void)m_app.timer_service->CancelWakesForChat(chat_id);
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success("{}");
}

void UamQueryHandler::HandleResolveAcpPermission(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	std::string chat_id = payload.value("chatId", "");
	std::string request_id = payload.value("requestId", "");
	const std::string option_id = payload.value("optionId", "");
	const bool cancelled = payload.value("cancelled", false) || option_id == uam::acp_permissions::kCancelledOptionId;

	std::string error;
	if (!uam::ManagedSubagentControlService::ResolveRequestOwner(m_app, chat_id, request_id))
	{
		cb->Failure(409, "This permission request is no longer active.");
		return;
	}
	if (!uam::ResolveAcpPermission(m_app, chat_id, request_id, option_id, cancelled, &error))
	{
		cb->Failure(409, FailureDetailOrFallback(error, "Failed to resolve ACP permission request."));
		return;
	}

	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success("{}");
}

void UamQueryHandler::HandleResolveAcpUserInput(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	std::string chat_id = payload.value("chatId", "");
	std::string request_id = payload.value("requestId", "");
	std::map<std::string, std::vector<std::string>> answers;

	const nlohmann::json* raw_answers = uam::nlohmann_json::FindObjectField(payload, "answers");
	if (raw_answers == nullptr)
	{
		cb->Failure(400, "ACP user input answers must be an object.");
		return;
	}

	for (auto it = raw_answers->begin(); it != raw_answers->end(); ++it)
	{
		if (it.key().empty())
		{
			continue;
		}

		answers[it.key()] = uam::nlohmann_json::StringListValue(it.value());
	}

	std::string error;
	if (!uam::ManagedSubagentControlService::ResolveRequestOwner(m_app, chat_id, request_id))
	{
		cb->Failure(409, "This question is no longer active.");
		return;
	}
	const bool is_uam_control_request = request_id.rfind("uam-control:", 0) == 0;
	const bool resolved = is_uam_control_request
		? uam::UamControlService::ResolveApproval(m_app, chat_id, request_id, answers, &error)
		: uam::ResolveAcpUserInput(m_app, chat_id, request_id, answers, &error);
	if (!resolved)
	{
		cb->Failure(409, FailureDetailOrFallback(error, "Failed to resolve ACP user input request."));
		return;
	}

	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success("{}");
}

/// The user-facing reason a stop was refused, from the chat's own state; the global status line can hold
/// another operation's text (a quota-wait refusal sets none), so it is never forwarded.
static std::string StopRefusalReason(uam::AppState& app, const std::string& chat_id)
{
	const uam::AcpSessionState* session = uam::FindAcpSessionForChat(app, chat_id);
	const ChatSession* chat = ChatDomainService().FindChatById(app, chat_id);
	if (session != nullptr && session->restart_marker_save_pending)
		return "The remote restart is waiting for its recovery data to be saved; try again shortly.";
	if (session != nullptr && !session->running && chat != nullptr && chat->execution_host_id != uam::execution_hosts::kLocalHostId &&
	    (chat->remote_turn_reconnect_pending || chat->remote_process_exists))
		return "The remote host is disconnected; reconnect it so UAM can confirm the turn stopped.";
	if (session != nullptr && session->queue_held)
		return "Held prompts could not be discarded, so the runtime was not stopped.";
	if (session != nullptr && session->running && chat != nullptr && chat->execution_host_id != uam::execution_hosts::kLocalHostId)
		return "The remote stop could not be recorded, so nothing was stopped.";
	return "The runtime could not be stopped.";
}

void UamQueryHandler::HandleStopAcpSession(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string chat_id = payload.value("chatId", "");
	const uam::AcpStopPurpose purpose = payload.value("purpose", "interrupt") == "timeout" ? uam::AcpStopPurpose::Timeout : uam::AcpStopPurpose::Interrupt;
	if (!uam::StopAcpSession(m_app, chat_id, purpose))
	{
		const uam::AcpSessionState* session = uam::FindAcpSessionForChat(m_app, chat_id);
		// A stop in flight, or an unconfirmed remote stop UAM retries after reconnecting, is progress. With the helper
		// reattached (running) this call should have sent the stop, so a false return there is a real refusal.
		if (session != nullptr && (session->local_stop_pending || session->remote_stop_pending || (session->remote_stop_unconfirmed && !session->running)))
		{
			uam::PushStateUpdateIfChanged(browser, m_app);
			cb->Success(R"({"pending":true})");
			return;
		}
		uam::PushStateUpdateIfChanged(browser, m_app);
		cb->Failure(409, StopRefusalReason(m_app, chat_id));
		return;
	}
	uam::PushStateUpdateIfChanged(browser, m_app);
	cb->Success("{}");
}

void UamQueryHandler::HandleTreatRemoteStopAsStopped(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	// Desktop only: the phone has no confirmation for an override that can leave a process running on the host.
	std::string error;
	const bool settled = uam::TreatUnconfirmedRemoteStopAsStopped(m_app, payload.value("chatId", ""), &error);
	uam::PushStateUpdateIfChanged(browser, m_app);
	if (settled) cb->Success("{}");
	else cb->Failure(409, error);
}

void UamQueryHandler::HandleWriteClipboardText(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string text = payload.value("text", "");
	if (text.empty())
	{
		cb->Failure(400, "Clipboard text is empty.");
		return;
	}
	if (text.size() > kMaxClipboardTextBytes)
	{
		cb->Failure(413, "Clipboard text is too large.");
		return;
	}

	uam::query_handler_async::RunAsyncCefQuery(m_asyncLifetime, cb, [text]() {
		std::string error;
		if (!WriteNativeClipboardText(text, &error))
		{
			return uam::query_handler_async::AsyncFailure(500, FailureDetailOrFallback(error, "Failed to write clipboard text."));
		}
		return uam::query_handler_async::AsyncSuccess({{"copied", true}});
	});
}
