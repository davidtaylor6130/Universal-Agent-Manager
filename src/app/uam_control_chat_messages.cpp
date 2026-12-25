#include "app/uam_control_chat_messages.h"

#include "app/chat_domain_service.h"
#include "app/git_worktree_service.h"
#include "common/config/approval_modes.h"
#include "common/security/command_safety.h"
#include "common/utils/string_utils.h"

namespace uam::uam_control_chat_messages
{
	namespace
	{
		constexpr std::size_t kMaxNoteBytes = 16U * 1024U;
		constexpr std::size_t kMaxSummaryBytes = 128U * 1024U;
		constexpr std::size_t kMaxIdBytes = 256;

		bool OptionalString(const nlohmann::json& arguments, const char* key, std::size_t limit)
		{
			const auto value = arguments.find(key);
			return value == arguments.end() || (value->is_string() && value->get_ref<const std::string&>().size() <= limit);
		}

		constexpr std::size_t kMaxCardTextBytes = 2048;

		/// The text the user approves, in full up to the card limit (as chat_create's card shows its task), marked when cut.
		std::string CardText(std::string_view value)
		{
			const std::string full = uam::strings::SafeLine(value, std::string::npos, true);
			const std::string shown = uam::strings::SafeLine(full, kMaxCardTextBytes, true);
			if (shown.size() == full.size()) return shown;
			return shown + " [truncated: " + std::to_string(full.size() - shown.size()) + " more bytes not shown]";
		}

		int ApprovalRank(std::string_view mode)
		{
			const std::string app_mode = uam::approval_modes::AppApprovalModeOrEmpty(mode);
			if (app_mode == uam::approval_modes::kPlanApprovalMode) return 0;
			if (app_mode == uam::approval_modes::kAcceptEditsApprovalMode) return 2;
			return 1;
		}

		std::string ReceiverTierName(uam::command_safety::Tier tier)
		{
			switch (tier)
			{
				case uam::command_safety::Tier::Yolo: return "YOLO";
				case uam::command_safety::Tier::AiReview: return "AI Review";
				case uam::command_safety::Tier::AcceptEdits: return "Accept Edits";
				default: return "Default";
			}
		}

		/// Says so when the receiver may do more than the caller: the note runs under the receiver's own, wider permissions.
		std::string WiderReceiverNotice(const ChatSession& caller, const ChatSession& receiver)
		{
			const auto receiver_tier = uam::command_safety::ParseTier(receiver.command_safety_tier);
			std::string notice;
			if (static_cast<int>(receiver_tier) > static_cast<int>(uam::command_safety::ParseTier(caller.command_safety_tier)))
				notice += " Receiver runs in " + ReceiverTierName(receiver_tier) + ", wider than this chat.";
			if (ApprovalRank(receiver.approval_mode) > ApprovalRank(caller.approval_mode))
				notice += " Receiver's approval mode (" + uam::strings::SafeLine(receiver.approval_mode, 32, true) + ") is wider than this chat's.";
			return notice;
		}

		bool RequiredText(const nlohmann::json& arguments, const char* key, std::size_t limit)
		{
			const auto value = arguments.find(key);
			if (value == arguments.end() || !value->is_string()) return false;
			const std::string& text = value->get_ref<const std::string&>();
			return text.size() <= limit && text.find('\0') == std::string::npos && !uam::strings::IsBlank(text);
		}
	} // namespace

	bool IsCrossChatMethod(std::string_view method)
	{
		return method == "chat_message" || method == "handoff";
	}

	bool ValidArguments(std::string_view method, const nlohmann::json& arguments)
	{
		if (!arguments.is_object()) return false;
		if (method == "chat_message")
			return arguments.size() == 2 && RequiredText(arguments, "chatId", kMaxIdBytes) && RequiredText(arguments, "text", kMaxNoteBytes);
		if (method == "handoff")
		{
			for (auto value = arguments.begin(); value != arguments.end(); ++value)
				if (value.key() != "summary" && value.key() != "providerId" && value.key() != "modelId") return false;
			return RequiredText(arguments, "summary", kMaxSummaryBytes) && OptionalString(arguments, "providerId", kMaxIdBytes) &&
			    OptionalString(arguments, "modelId", kMaxIdBytes);
		}
		return false;
	}

	std::string CallerRefusal(const ChatSession& caller)
	{
		if (caller.imported_read_only) return "A read-only imported chat cannot message or hand off to other chats.";
		if (!caller.temporary_parent_chat_id.empty()) return "A side chat cannot message or hand off to other chats.";
		if (!caller.goal_owner_chat_id.empty()) return "A goal iteration cannot message or hand off to other chats.";
		return {};
	}

	std::string TargetRefusal(const AppState& app, const ChatSession& caller, std::string_view target_chat_id)
	{
		const std::string target_id = uam::strings::Trim(std::string(target_chat_id));
		if (target_id == caller.id) return "A chat cannot send a message to itself.";
		const ChatSession* target = ChatDomainService().FindChatById(app, target_id);
		if (target == nullptr) return "No chat with that id exists; it may have been deleted.";
		if (target->imported_read_only) return "That chat is a read-only import and cannot receive messages.";
		if (!target->temporary_parent_chat_id.empty()) return "That chat is a side chat and cannot receive messages.";
		if (!target->agent_run_id.empty()) return "That chat is a managed subagent; only its parent run sends it work.";
		if (!target->goal_owner_chat_id.empty()) return "That chat is a goal iteration and cannot receive messages.";
		return GitWorktreeService::PendingBranchSendRefusal(*target);
	}

	std::string NoteText(const ChatSession& caller, std::string_view text)
	{
		// Provenance only: the note carries no approval mode, permission, tool grant or agent selection.
		return "Message from another UAM chat, \"" + uam::strings::SafeLine(caller.title, 120, true) + "\" (" + caller.id +
		       "), delivered with the user's approval:\n\n" + uam::strings::Trim(std::string(text));
	}

	nlohmann::json HandoffChatCreateArguments(const nlohmann::json& arguments)
	{
		nlohmann::json mapped = {{"task", arguments.value("summary", "")}};
		for (const char* key : {"providerId", "modelId"})
			if (arguments.contains(key)) mapped[key] = arguments[key];
		return mapped;
	}

	std::string CardHeader(std::string_view method)
	{
		return method == "handoff" ? "Hand off to a new chat" : "Message another chat";
	}

	std::string CardQuestion(const AppState& app, const ChatSession& caller, std::string_view method, const nlohmann::json& arguments)
	{
		const std::string from = "\"" + uam::strings::SafeLine(caller.title, 120, true) + "\"";
		if (method == "handoff")
		{
			const std::string provider = uam::strings::SafeLine(uam::strings::NonEmptyOrFallback(uam::strings::Trim(arguments.value("providerId", "")), caller.provider_id), 64, true);
			return "Allow " + from + " to start a new " + provider + " chat with this summary? The original chat stays as it is. " +
			       CardText(arguments.value("summary", ""));
		}
		const ChatSession* target = ChatDomainService().FindChatById(app, uam::strings::Trim(arguments.value("chatId", "")));
		const std::string to = target == nullptr ? std::string("another chat") : "\"" + uam::strings::SafeLine(target->title, 120, true) + "\"";
		return "Allow " + from + " to send this message to " + to + "? It is queued like your own message and runs with that chat's own permissions." +
		       (target == nullptr ? std::string{} : WiderReceiverNotice(caller, *target)) + " " + CardText(arguments.value("text", ""));
	}
} // namespace uam::uam_control_chat_messages
