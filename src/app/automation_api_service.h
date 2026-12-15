#pragma once

#include "common/config/build_features.h"

#include <nlohmann/json.hpp>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

struct ChatSession;

namespace uam
{
	struct AppState;

	/// <summary>One automation HTTP request after transport; the raw bearer token has already been reduced to its hash.</summary>
	struct AutomationApiRequest
	{
		std::string method;
		std::string path;
		std::string token_hash;
		std::string body;
	};

	struct AutomationApiResponse
	{
		int status = 200;
		nlohmann::json body = nlohmann::json::object();
		/// Set when a trusted token's chat was created and the caller must start it.
		std::string launch_chat_id;
	};

	/// <summary>The prepared first turn of an automation chat, returned so a refused send can be undone.</summary>
	struct AutomationChatLaunch
	{
		std::string text;
		std::string goal_id;
	};

	/// <summary>The credential an automation schedule runs under. It is the schedule itself: chosen in desktop Settings,
	/// kept only inside UAM and never expiring, unlike external tokens.</summary>
	struct AutomationScheduleCredential
	{
		std::string id;
		std::string name;
		bool trusted = false;
	};

	/// <summary>Token-scoped automation API. Tokens live only as hashes in one file, read per request, so revocation needs no cache invalidation.</summary>
	class AutomationApiService
	{
	  public:
		static constexpr std::size_t kMaxBodyBytes = 256 * 1024;
#if UAM_ENABLE_WEBHOOKS
		/// Webhook requests: the raw body is capped here, and values a prompt takes from it at 4 KiB in total.
		static constexpr std::size_t kMaxWebhookBodyBytes = 64 * 1024;
		static constexpr std::size_t kMaxWebhookInsertBytes = 4 * 1024;
		static constexpr std::string_view kWebhookPathPrefix = "/automation/hooks/";

#endif
		static bool IsApiPath(std::string_view path);
#if UAM_ENABLE_WEBHOOKS
		/// <summary>POST /automation/hooks/<schedule id>: a schedule's webhook, served by the same listener.</summary>
		static bool IsWebhookPath(std::string_view path);
		/// <summary>The listener's own checks of a webhook request, before its body is read or the UI thread sees it: a
		/// program UAM started (or one whose owner cannot be established) is refused, then anything but POST, a browser
		/// Origin, and a body over the cap. Nullopt when the request may go on to DeliverWebhook.</summary>
		static std::optional<AutomationApiResponse> WebhookTransportRefusal(std::string_view method, bool has_origin, std::optional<bool> client_launched_by_uam, std::size_t body_bytes);
		/// <summary>Lower-case hex HMAC-SHA256 of message under key; empty when hashing is unavailable.</summary>
		static std::string HmacSha256Hex(std::string_view key, std::string_view message);
		/// <summary>A new webhook signing secret from the OS random source; the caller stores it in the keychain.</summary>
		static std::string NewWebhookSecret();
		/// <summary>Replaces each {{body.path}} in a schedule's prompt with that string value from the JSON body (array
		/// items by index). Any other value, or a missing one, inserts nothing. Refuses a body that is not JSON when the
		/// prompt needs one, and more than 4 KiB of inserted text. The body never reaches the chat any other way.</summary>
		static std::optional<std::string> FillWebhookPrompt(std::string_view prompt, std::string_view body, std::string* error_out = nullptr);
#endif
		/// <summary>Hashes a well-formed "Bearer uamat_..." header; malformed headers return nothing.</summary>
		static std::optional<std::string> TokenHashFromAuthorization(std::string_view header);
		static bool ConstantTimeEquals(std::string_view left, std::string_view right);
		/// <summary>Authorizes and serves one request. Every refusal returns before any chat is created.</summary>
		static AutomationApiResponse Handle(AppState& app, const AutomationApiRequest& request);

		/// <summary>Checks a schedule's stored chat request without creating anything; empty when it is valid. One line for Settings.</summary>
		static std::string ScheduledRequestRefusal(const AppState& app, const nlohmann::json& body);
		/// <summary>Creates one scheduled run's chat through the same checks as POST /automation/chats. A trusted
		/// schedule's response carries launch_chat_id for the caller to start; every refusal creates nothing.</summary>
		static AutomationApiResponse CreateScheduledChat(AppState& app, const AutomationScheduleCredential& credential, const nlohmann::json& body);

		/// <summary>Token metadata for Settings; never contains a secret or its hash.</summary>
		static std::optional<nlohmann::json> ListTokens(const AppState& app, std::string* error_out);
		/// <summary>Creates a token. The result's "secret" is the only time the plaintext exists outside the caller.</summary>
		static std::optional<nlohmann::json> CreateToken(const AppState& app, const nlohmann::json& spec, std::string* error_out);
		static bool RevokeToken(const AppState& app, std::string_view token_id, std::string* error_out);
		/// <summary>Replaces one token's secret, keeping its settings and restarting its expiry. The old secret stops working at once.</summary>
		static std::optional<nlohmann::json> RegenerateToken(const AppState& app, std::string_view token_id, std::string* error_out);

		/// <summary>Why a chat linked to an automation token or schedule may not start another chat: the token is unreadable,
		/// revoked or expired, the schedule is deleted, unreadable or paused, or the credential already has 16 open chats.
		/// Empty for an ordinary chat or when the start is allowed.</summary>
		static std::string StartedChatRefusal(const AppState& app, const ChatSession& caller);
		/// <summary>Creates the capped goal and releases the approval hold. Only an awaiting chat can launch.</summary>
		static std::optional<AutomationChatLaunch> BeginLaunch(AppState& app, const std::string& chat_id, std::string* error_out);
		/// <summary>Restores the approval hold after a refused send, so the chat waits instead of being lost. Returns false when the prompt may already have been delivered.</summary>
		static bool AbandonLaunch(AppState& app, const std::string& chat_id, const AutomationChatLaunch& launch);
	};
} // namespace uam
