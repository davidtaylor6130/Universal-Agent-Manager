#pragma once

#include "app/automation_api_service.h"
#include "common/scheduling/schedule_rules.h"

#include <nlohmann/json.hpp>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uam
{
	struct AppState;

	/// The app's one wall-clock timer service. It owns two saved timer lists and fires them from the app's poll:
	/// - chat wakes: one-shot follow-ups a chat asks for through the UAM `schedule` tool (#965), delivered into that
	///   chat like a pull request watch message;
	/// - automation schedules: recurring automation-API chat requests the user configures in Settings (#518).
	/// Timers are local, so they run whether or not Phone access is on. Every member runs on the UI thread, and the
	/// clock is passed in, so tests drive time directly.
	class TimerService
	{
	  public:
		/// Delivers a wake's or schedule's text into its chat; a busy chat queues it for after the current turn. When it was
		/// accepted, input_id receives the native input ID that identifies it in the chat's queue.
		using WakeSender = std::function<bool(AppState& app, const std::string& chat_id, const std::string& text, std::string* error, std::string* input_id)>;
		/// Creates one scheduled run's chat (tests replace it). Defaults to AutomationApiService::CreateScheduledChat.
		using ChatCreator = std::function<AutomationApiResponse(AppState& app, const AutomationScheduleCredential& credential, const nlohmann::json& request)>;
		/// Starts a trusted run's chat, which was created waiting; the outcome comes back through RecordLaunchResult.
		/// Registered by the desktop bridge; without one a trusted run's chat waits for the user like an untrusted one.
		using Launcher = std::function<void(AppState& app, const std::string& schedule_id, const std::string& chat_id)>;
#if UAM_ENABLE_WEBHOOKS
		/// Webhook signing secrets, one per schedule ID. Defaults to the OS keychain (macOS Keychain, Windows Credential
		/// Manager); a write that returns false means there is no keychain, and a signed webhook is then refused.
		struct SecretStore
		{
			std::function<std::optional<std::string>(const std::string& schedule_id)> read;
			std::function<bool(const std::string& schedule_id, const std::string& secret)> write;
		};
		/// One webhook request after transport: the raw body and the two headers it is checked with.
		struct WebhookDelivery
		{
			std::string body;
			/// X-UAM-Signature: "sha256=" and the hex HMAC-SHA256 of delivery_id + "." + timestamp + "." + raw body under
			/// the schedule's secret (either hex case).
			std::string signature;
			/// X-UAM-Timestamp: Unix seconds when the sender signed; a signed request more than 5 minutes off is refused.
			std::string timestamp;
			/// X-UAM-Delivery: the sender's ID for this delivery; a repeated ID never runs again.
			std::string delivery_id;
		};
#endif

		static constexpr int kMinWakeMinutes = 1;
		static constexpr int kMaxWakeMinutes = 24 * 60;
		static constexpr std::size_t kMaxWakesPerChat = 3;
		static constexpr std::size_t kMaxWakeNoteBytes = 500;
		static constexpr std::size_t kMaxSchedules = 32;
		/// Delivery IDs a webhook schedule remembers, so a retried delivery does not run twice.
		static constexpr std::size_t kMaxRememberedDeliveries = 64;
#if UAM_ENABLE_WEBHOOKS
		/// Per webhook schedule and rolling minute: accepted runs, and refused signatures before any secret is checked.
		static constexpr std::size_t kMaxWebhookRunsPerMinute = 10;
		static constexpr std::size_t kMaxWebhookSignatureFailuresPerMinute = 10;
		static constexpr std::int64_t kWebhookTimestampToleranceMs = 5 * 60 * 1000;
#endif
		/// Refused deliveries, a minute apart, after which a wake is dropped instead of retried for ever.
		static constexpr int kWakeRefusalLimit = 30;

		struct ChatWake
		{
			std::string id;
			std::string chat_id;
			std::string note;
			std::int64_t created_ms = 0;
			std::int64_t due_ms = 0;
			/// The chat's settled time when the wake was set; a different one later means the user has marked it done since.
			std::string settled_seen;
			/// Saved just before a delivery attempt, so a crash during one drops the wake rather than sending it twice.
			bool delivering = false;
			// This app run only.
			int refusals = 0;
			std::int64_t retry_at_ms = 0;
		};

		struct Schedule
		{
			std::string id;
			std::string name;
			bool paused = false;
			bool trusted = false;
			scheduling::Trigger trigger;
			scheduling::MissedPolicy missed_policy = scheduling::MissedPolicy::Skip;
			/// The same body as POST /automation/chats. A schedule that sends to an existing chat keeps only the prompt.
			nlohmann::json request = nlohmann::json::object();
			/// The chat each run sends its prompt to, chosen in Settings; empty when each run starts a new chat.
			std::string target_chat_id;
			std::string created_at;
			/// Intervals count from here: creation, an edit or a resume.
			std::int64_t anchor_ms = 0;
			std::int64_t next_run_ms = 0;
			std::int64_t last_run_ms = 0;
			/// "started", "awaitingApproval", "starting", "sent" or "failed"; empty before the first run.
			std::string last_result;
			std::string last_error;
			std::string last_chat_id;
			/// Missed slots the last decision did not run.
			int last_skipped = 0;
			/// The native input ID of the last prompt sent to the existing chat; no run sends another while it is still queued.
			std::string sent_input_id;
			/// Timed runs skipped since that prompt was sent because it was still queued.
			int waiting_skipped = 0;
			/// Webhook: the most recent delivery IDs, oldest first, and the outcome of the last request that named this schedule.
			std::vector<std::string> recent_deliveries;
			std::int64_t last_delivery_ms = 0;
			int last_delivery_status = 0;
			std::string last_delivery_error;
			/// A trigger this build does not include, kept exactly as saved so a build that has it can run it again;
			/// null for every runnable schedule. Such a schedule never runs here and cannot be resumed until edited.
			nlohmann::json unavailable_trigger;
		};

#if UAM_ENABLE_WEBHOOKS
		explicit TimerService(std::filesystem::path data_root, WakeSender sender = {}, ChatCreator creator = {}, scheduling::LocalClock clock = {}, SecretStore secrets = {});
#else
		explicit TimerService(std::filesystem::path data_root, WakeSender sender = {}, ChatCreator creator = {}, scheduling::LocalClock clock = {});
#endif

		/// Fires what is due: delivers wakes and starts scheduled runs. True when UI state changed.
		bool Poll(AppState& app, std::int64_t now_ms);
		bool Poll(AppState& app);

		// Chat wakes.
		/// Sets one wake for the chat. Returns the wake, or a one-line reason in error_out.
		std::optional<ChatWake> ScheduleWake(const AppState& app, std::string_view chat_id, int minutes, std::string_view note, std::int64_t now_ms, std::string* error_out = nullptr);
		/// The user pressed Stop on the chat: every pending wake of that chat is dropped.
		bool CancelWakesForChat(std::string_view chat_id);
		/// Removes one wake, e.g. when the tool call that set it could not be recorded.
		bool CancelWake(std::string_view wake_id);
		std::vector<ChatWake> WakesForChat(std::string_view chat_id) const;

		// Automation schedules; desktop Settings only.
		void SetLauncher(Launcher launcher) { m_launcher = std::move(launcher); }
		std::optional<nlohmann::json> ListSchedules(std::string* error_out = nullptr) const;
		std::optional<nlohmann::json> CreateSchedule(const AppState& app, const nlohmann::json& spec, std::int64_t now_ms, std::string* error_out = nullptr);
		std::optional<nlohmann::json> UpdateSchedule(const AppState& app, std::string_view id, const nlohmann::json& spec, std::int64_t now_ms, std::string* error_out = nullptr);
		std::optional<nlohmann::json> SetSchedulePaused(std::string_view id, bool paused, std::int64_t now_ms, std::string* error_out = nullptr);
		bool DeleteSchedule(std::string_view id, std::string* error_out = nullptr);
#if UAM_ENABLE_WEBHOOKS
		/// Runs a webhook schedule for one request from the Phone-access listener. Checks the schedule, the body size, the
		/// signature (unless the schedule allows unsigned requests) and the delivery ID before anything runs; the status
		/// and one-line error follow the automation API's. A repeated delivery ID answers 200 with "duplicate".
		AutomationApiResponse DeliverWebhook(AppState& app, std::string_view schedule_id, const WebhookDelivery& delivery, std::int64_t now_ms);
#endif
		/// The launcher's outcome for a trusted run's chat. A stale chat (an earlier run) changes nothing.
		void RecordLaunchResult(std::string_view schedule_id, std::string_view chat_id, bool started, std::string_view error);
		/// The schedule a schedule-started chat runs under, for that chat's chat_create check. Null when it was deleted
		/// or the saved list could not be read.
		const Schedule* ScheduleById(std::string_view id) const;
		const std::vector<Schedule>& SchedulesForTests() const { return m_schedules; }

		/// {"notices": [{serial, title, message, tone, chatId?}]}: titled one-line messages for the notification system.
		nlohmann::json SerializeForFrontend() const;

	  private:
		void LoadWakes();
		void LoadSchedules();
		bool SaveWakes();
		bool SaveSchedules();
		bool PollWakes(AppState& app, std::int64_t now_ms);
		bool PollSchedules(AppState& app, std::int64_t now_ms);
		void RunSchedule(AppState& app, Schedule& schedule, const nlohmann::json& request);
		void SendToExistingChat(AppState& app, Schedule& schedule, const std::string& prompt);
		void RecordRunFailure(Schedule& schedule, std::string error, const std::string& previous_error);
#if UAM_ENABLE_WEBHOOKS
		/// The schedule's webhook secret: from this run's cache, else one keychain read.
		std::optional<std::string> WebhookSecret(const std::string& schedule_id);
#endif
		/// Adds one notice. The title names what happened in the notifications panel; the message is one line.
		void Notify(std::string title, std::string message, std::string tone, std::string chat_id = {});
		Schedule* FindSchedule(std::string_view id);
		std::optional<Schedule> ScheduleFromSpec(const AppState& app, const nlohmann::json& spec, std::string* error_out) const;
		static nlohmann::json ScheduleJson(const Schedule& schedule);

		struct Notice
		{
			int serial = 0;
			std::string title;
			std::string message;
			std::string tone;
			std::string chat_id;
		};

		std::filesystem::path m_wakes_file;
		std::filesystem::path m_schedules_file;
		WakeSender m_sender;
		ChatCreator m_creator;
#if UAM_ENABLE_WEBHOOKS
		SecretStore m_secrets;
#endif
		Launcher m_launcher;
		scheduling::LocalClock m_clock;
		std::vector<ChatWake> m_wakes;
		std::vector<Schedule> m_schedules;
		/// The saved schedule list exists but could not be read; nothing runs and nothing overwrites it.
		bool m_schedules_unreadable = false;
		/// Schedules whose last run's chat was created but not started when UAM stopped; checked on the first poll.
		std::vector<std::string> m_unstarted_after_restart;
		bool m_chats_seen = false;
		bool m_wakes_save_failed = false;
		bool m_schedules_save_failed = false;
		std::vector<Notice> m_notices;
#if UAM_ENABLE_WEBHOOKS
		/// Webhook secrets read from the keychain once, or just written; dropped when a schedule is deleted. This app run only.
		std::map<std::string, std::string, std::less<>> m_secret_cache;
		/// This app run only: times of accepted webhook runs and of refused signatures per schedule, for the rate limits.
		std::map<std::string, std::vector<std::int64_t>, std::less<>> m_webhook_runs;
		std::map<std::string, std::vector<std::int64_t>, std::less<>> m_webhook_signature_failures;
#endif
		int m_notice_serial = 0;
		std::int64_t m_next_housekeeping_ms = 0;
	};
} // namespace uam
