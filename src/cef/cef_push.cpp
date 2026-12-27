#include "cef/cef_push.h"
#include "common/secrets/secret_redactor.h"
#include "cef/state_serializer.h"

#include "app/chat_domain_service.h"
#include "common/runtime/acp/acp_session_runtime.h"

#include "common/config/custom_icon.h"
#include "common/paths/recent_path_probe.h"
#include "include/cef_browser.h"
#include "include/cef_frame.h"
#include "include/wrapper/cef_helpers.h"

#include "common/utils/base64.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <optional>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

// ---------------------------------------------------------------------------
// Internal helpers
// ---------------------------------------------------------------------------

namespace
{
	constexpr const char* kPushTypeStateUpdate = "stateUpdate";
	constexpr const char* kPushTypeStatePatch = "statePatch";
	constexpr const char* kPushTypeStreamToken = "streamToken";
	constexpr const char* kPushTypeStreamDone = "streamDone";
	constexpr const char* kPushTypeCliOutput = "cliOutput";
	constexpr const char* kPushTypeDictation = "dictation";
	constexpr const char* kPushTypeAttachmentProgress = "attachmentProgress";
	constexpr const char* kPushTypeCompanionConfirmations = "companionConfirmations";
	constexpr long long kStatePatchSlowSerializationMs = 50;
	constexpr std::size_t kStatePatchLargeMessageBytes = 64 * 1024;
	// Streaming chat summaries (selected or background) carry the live turn
	// timeline (turnEvents), which grows on nearly every tick during a turn;
	// 10 updates per chat per second is plenty for streamed text and tool-call
	// progress. Summaries that introduce a pending permission or user-input
	// request, or a new CLI launch, bypass the throttle so prompts are never delayed.
	constexpr std::chrono::milliseconds kChatSummaryMinPushInterval{100};
	constexpr std::chrono::seconds kInitialDesktopSnapshotHold{1};

	std::unordered_map<std::string, std::chrono::steady_clock::time_point> g_last_summary_push_time_by_chat_id;
	bool g_state_push_deferred = false;
	// Earliest moment a deferred summary leaves its throttle window; quiet ticks skip the fingerprint until then.
	std::chrono::steady_clock::time_point g_deferred_state_push_due_at{};
	// Throttle decisions read this clock so unit tests can step time deterministically.
	std::chrono::steady_clock::time_point (*g_state_push_clock)() = &std::chrono::steady_clock::now;
	// Poll ticks run every 16 ms while a turn streams; rebuilding the full fingerprint on each one is wasted work
	// because throttled summaries publish at most every 100 ms.
	std::chrono::steady_clock::time_point g_last_runtime_state_rebuild_at{};
	// Pending requests and CLI launch identities seen by the last poll rebuild; a change bypasses the window.
	std::string g_last_runtime_urgent_signature;
	std::size_t g_runtime_state_rebuild_count = 0;
	// What the page last received about the chats, by place in the chat list the digests came from (ChatDigestScan::layout).
	struct PushedChats
	{
		std::uint64_t layout = 0;
		// Digest of each chat's compact summary as pushed; zero for a chat the page does not have. A push builds JSON only where it differs.
		std::vector<std::uint64_t> digests;
		std::vector<std::string> ids;
		// Every chat id in list order, as last sent.
		std::vector<std::string> order;
	};
	PushedChats g_pushed_chats;
	// The terminal launch each listed chat last showed; a new launch is published before its output, outside the throttle.
	struct CliLaunchIdentity
	{
		std::string terminal_id;
		double startup_time_s = 0.0;
		bool operator==(const CliLaunchIdentity&) const = default;
	};
	std::unordered_map<std::string, CliLaunchIdentity> g_pushed_cli_launches_by_chat_id;
	nlohmann::json g_last_pushed_folders_fingerprint;
	nlohmann::json g_last_pushed_resource_collections_fingerprint;
	nlohmann::json g_last_pushed_providers_fingerprint;
	nlohmann::json g_last_pushed_provider_model_catalogs_fingerprint;
	nlohmann::json g_last_pushed_startup_native_imports_fingerprint;
	nlohmann::json g_last_pushed_settings_fingerprint;
	nlohmann::json g_last_pushed_memory_fingerprint;
	nlohmann::json g_last_pushed_cli_version_manager_fingerprint;
	nlohmann::json g_last_pushed_shell_actions_fingerprint;
	nlohmann::json g_last_pushed_compute_pool_usage_fingerprint;
	nlohmann::json g_last_pushed_host_admission_usage_fingerprint;
	nlohmann::json g_last_pushed_execution_host_load_fingerprint;
	nlohmann::json g_last_pushed_pr_watches_fingerprint;
	nlohmann::json g_last_pushed_timers_fingerprint;
	std::string g_last_pushed_shell_action_notification;
	nlohmann::json g_last_pushed_pending_deletion;
	nlohmann::json g_last_pushed_deletion_progress;
	std::string g_last_pushed_status_line;
	std::string g_last_pushed_selected_chat_id;
	// Model catalogue ids the page holds from patches; patches send only catalogues missing here.
	std::unordered_set<std::string> g_sent_model_catalog_ids;
	// After the set is cleared, the next patch with chats tells the page to clear its table too, so both stay equal.
	bool g_model_catalogs_reset_pending = false;
	// Large fields of each chat as the page last received them in a patch, under a revision the page keeps beside
	// its copy. A patch leaves out a field (or the leading array entries) that still matches (#947).
	struct RetainedChatFields
	{
		std::uint64_t revision = 0;
		// One digest per array entry, or the value's own: a copy of each field here held every live tool output twice.
		std::unordered_map<std::string, std::vector<std::uint64_t>> fields;
	};
	std::unordered_map<std::string, RetainedChatFields> g_retained_chat_fields_by_chat_id;
	// Process-wide and never reused, so a page copy from before a reset can never match a later revision.
	std::uint64_t g_last_retained_chat_fields_revision = 0;
	// Live-session fields that grow with a turn or a session (tool calls carry up to 64 KB of content each) or are
	// long lists that rarely change. Every other acpSession field is small and always sent.
	// The lists among them come as LiveChatSummary::fields; these are single values.
	constexpr const char* kRetainedAcpSessionValues[] = {"nativeModelOptions", "providerUsage", "recentStderr"};
	// The first desktop full reply supplies the initial state; a prior poll must not duplicate that catalogue.
	// Preparation is not a browser acknowledgement. Reloads and IPC recovery keep using full state pulls.
	bool g_initial_desktop_snapshot_prepared = false;
	std::optional<std::chrono::steady_clock::time_point> g_initial_desktop_snapshot_hold_started_at;
	// ponytail: a cap instead of tracking which ids the page still references; a reset only resends catalogues.
	constexpr std::size_t kMaxSentModelCatalogIds = 256;
	// Pushes reuse values by revision stamp (see StateSerializer::StampedCacheMode). A push that starts at least
	// this long after the last verifying one recomputes them instead, so a write that bypassed a stamp reaches the
	// frontend with a [desync] log line instead of never: the poll loop wakes when the interval ends, and the
	// reconciling push can then wait out one 100 ms rebuild window, so about 3.1 s after the push that missed it.
	constexpr std::chrono::seconds kStateReconciliationInterval{3};
	// One verifying push recomputes only a slice of a large install; until everything was compared the next slice follows after this pause.
	constexpr std::chrono::milliseconds kStateReconciliationPause{100};
	std::chrono::steady_clock::time_point g_last_state_reconciliation_at{};
	// The last verifying push left something to compare; it ran at g_last_state_reconciliation_at.
	bool g_state_reconciliation_unfinished = false;
	// A push since then trusted a stamp; the poll loop runs one more push when the interval ends even if nothing reports a change.
	bool g_state_reconciliation_pending = false;
	// RecentPathProbeChangeCount when the last verifying push began: a slow drive's answer can arrive after that push.
	std::size_t g_reconciled_path_changes = 0;
	// Tests: after every push, recompute everything the stamps vouch for and count differences.
	bool g_verify_state_caches_after_every_push = false;

	std::chrono::milliseconds ReconciliationInterval()
	{
		return g_state_reconciliation_unfinished ? kStateReconciliationPause : std::chrono::milliseconds(kStateReconciliationInterval);
	}

	/// <summary>A clock that moved backwards (stepped test clocks) counts as elapsed, so verification is never postponed by it.</summary>
	bool ReconciliationIntervalElapsed(std::chrono::steady_clock::time_point now)
	{
		return now < g_last_state_reconciliation_at || now - g_last_state_reconciliation_at >= ReconciliationInterval();
	}

	/// <summary>Shows in the log whether non-const reads are defeating the transcript stamps, at most once a minute.</summary>
	void ReportRestampedTranscripts()
	{
		static std::size_t reported = 0;
		static auto last_report = std::chrono::steady_clock::time_point::min();
		const std::size_t transcripts = uam::StateSerializer::RestampedUnchangedTranscriptCount();
		const std::size_t tool_calls = uam::StateSerializer::RestampedUnchangedToolCallCount();
		const std::size_t total = transcripts + tool_calls;
		const auto now = std::chrono::steady_clock::now();
		if (total == reported || (last_report != std::chrono::steady_clock::time_point::min() && now - last_report < std::chrono::seconds(60))) return;
		uam::diagnostics::Write("[performance] State pushes recomputed " + std::to_string(total - reported) +
		    " stamped value(s) whose content had not changed since the last report: a non-const read restamped them. Totals: loaded transcripts rehashed " +
		    std::to_string(transcripts) + ", live tool call lists rebuilt " + std::to_string(tool_calls) + ".");
		reported = total;
		last_report = now;
	}

	/// <summary>Chooses whether this push verifies or trusts stamped values, and records what it did.</summary>
	class ReconciledPush
	{
	  public:
		ReconciledPush()
		    : m_now(g_state_push_clock()), m_verify(ReconciliationIntervalElapsed(m_now)),
		      m_mode(m_verify ? uam::StateSerializer::StampedCacheMode::Verify : uam::StateSerializer::StampedCacheMode::Trust),
		      m_trusted_before(uam::StateSerializer::TrustedCacheReadCount()), m_path_changes(uam::paths::RecentPathProbeChangeCount())
		{
		}
		~ReconciledPush()
		{
			if (m_verify)
			{
				g_last_state_reconciliation_at = m_now;
				g_state_reconciliation_unfinished = m_unfinished;
				g_state_reconciliation_pending = m_unfinished;
				g_reconciled_path_changes = m_path_changes;
				uam::StateSerializer::FlushCacheDivergenceReport();
			}
			else if (uam::StateSerializer::TrustedCacheReadCount() != m_trusted_before) g_state_reconciliation_pending = true;
			ReportRestampedTranscripts();
		}
		/// <summary>The chats as this push sees them. Call it once: a verifying push compares its slice here.</summary>
		uam::StateSerializer::ChatDigestScan ScanChats(const uam::AppState& app)
		{
			uam::StateSerializer::ChatDigestScan scan = uam::StateSerializer::ScanChatDigests(app, m_now);
			m_unfinished = !scan.verified;
			return scan;
		}

	  private:
		std::chrono::steady_clock::time_point m_now;
		bool m_verify;
		bool m_unfinished = false;
		uam::StateSerializer::ScopedStampedCacheMode m_mode;
		std::size_t m_trusted_before;
		const std::size_t m_path_changes;
	};

	void VerifyStateCachesForTests(const uam::AppState& app)
	{
		if (!g_verify_state_caches_after_every_push) return;
		const uam::StateSerializer::ScopedStampedCacheMode verification(uam::StateSerializer::StampedCacheMode::Verify);
		const uam::StateSerializer::ScopedCompleteVerification complete;
		const uam::StateSerializer::StablePass stable_pass;
		uam::StateSerializer::CaptureCatalogInputs(app);
		(void)uam::StateSerializer::SerializeFingerprint(app, true, false);
		(void)uam::StateSerializer::ScanChatDigests(app, g_state_push_clock());
	}

	// Tests observe every built statePatch message; nullptr in production.
	void (*g_state_patch_observer)(const std::string& message) = nullptr;

	std::string DumpFrontendJson(const nlohmann::json& value)
	{
		return value.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
	}

	/// Posts a window.uamPush(json) call to the browser's main frame.
	void PostPush(CefRefPtr<CefBrowser> browser, const std::string& json)
	{
		if (!browser)
			return;

		CefRefPtr<CefFrame> frame = browser->GetMainFrame();
		if (!frame)
			return;

		// Last stop before the page: any registered secret still in the payload is replaced.
		std::string scrubbed;
		if (uam::secrets::Active())
		{
			scrubbed = json;
			// A raw match can sit inside a number or eat an escape; then scrub the string values and serialize again.
			if (uam::secrets::ScrubInPlace(scrubbed) && !nlohmann::json::accept(scrubbed))
			{
				nlohmann::json value = nlohmann::json::parse(json, nullptr, false);
				(void)uam::secrets::ScrubJsonStrings(value);
				scrubbed = value.is_discarded() ? std::string("null") : DumpFrontendJson(value);
			}
		}
		const std::string js = "window.uamPush && window.uamPush(" + (scrubbed.empty() ? json : scrubbed) + ");";
		frame->ExecuteJavaScript(js, frame->GetURL(), 0);
	}

	nlohmann::json PushMessage(const char* type)
	{
		nlohmann::json message;
		message["type"] = type;
		return message;
	}

	void ResetPushedChats(const uam::AppState& app, const nlohmann::json& chats, const uam::StateSerializer::ChatDigestScan& scan);

	/// <summary>Takes a full state the page receives as what later patches are compared with. scan: the chats that state was built from.</summary>
	void ResetPatchBaselines(const uam::AppState& app, nlohmann::json fingerprint_state, const uam::StateSerializer::ChatDigestScan& scan)
	{
		g_last_pushed_folders_fingerprint = std::move(fingerprint_state.at("folders"));
		g_last_pushed_resource_collections_fingerprint = std::move(fingerprint_state.at("resourceCollections"));
		g_last_pushed_providers_fingerprint = std::move(fingerprint_state.at("providers"));
		g_last_pushed_provider_model_catalogs_fingerprint = std::move(fingerprint_state.at("providerModelCatalogs"));
		// The serializer may omit a slice only relative to a baseline it saw compared; these came from elsewhere.
		uam::StateSerializer::ForgetComparedSlices();
		g_last_pushed_startup_native_imports_fingerprint = std::move(fingerprint_state.at("startupNativeImports"));
		g_last_pushed_settings_fingerprint = uam::StateSerializer::SerializeSettingsForPatch(app);
		g_last_pushed_memory_fingerprint = std::move(fingerprint_state.at("memoryActivity"));
		g_last_pushed_cli_version_manager_fingerprint = std::move(fingerprint_state.at("cliVersionManager"));
		g_last_pushed_shell_actions_fingerprint = std::move(fingerprint_state.at("shellActions"));
		g_last_pushed_compute_pool_usage_fingerprint = std::move(fingerprint_state.at("computePoolUsage"));
		g_last_pushed_host_admission_usage_fingerprint = std::move(fingerprint_state.at("hostAdmissionUsage"));
		g_last_pushed_execution_host_load_fingerprint = std::move(fingerprint_state.at("executionHostLoad"));
		g_last_pushed_pr_watches_fingerprint = std::move(fingerprint_state.at("prWatches"));
		g_last_pushed_timers_fingerprint = std::move(fingerprint_state.at("timers"));
		g_last_pushed_shell_action_notification = uam::nlohmann_json::TrimmedStringValue(fingerprint_state, {"shellActionNotification"});
		g_last_pushed_pending_deletion = std::move(fingerprint_state.at("pendingDeletion"));
		g_last_pushed_deletion_progress = fingerprint_state.value("deletionProgress", nlohmann::json(nullptr));
		g_last_pushed_status_line = fingerprint_state.value("statusLine", std::string{});
		g_last_pushed_selected_chat_id = ChatDomainService().SelectedChatId(app);
		g_last_summary_push_time_by_chat_id.clear();
		g_sent_model_catalog_ids.clear();
		g_model_catalogs_reset_pending = false;
		// Patches after a full state send each chat's large fields whole once; the page's older copies are then replaced.
		g_retained_chat_fields_by_chat_id.clear();
		if (const nlohmann::json::const_iterator catalogs = fingerprint_state.find("modelCatalogs"); catalogs != fingerprint_state.end() && catalogs->is_object())
			for (const auto& entry : catalogs->items()) g_sent_model_catalog_ids.insert(entry.key());
		g_last_runtime_state_rebuild_at = {};
		g_last_runtime_urgent_signature.clear();
		g_state_push_deferred = false;

		ResetPushedChats(app, fingerprint_state.at("chats"), scan);
	}

	nlohmann::json BuildFullStateUpdateMessage(const uam::AppState& app)
	{
		nlohmann::json msg = PushMessage(kPushTypeStateUpdate);
		msg["data"] = uam::StateSerializer::Serialize(app, true);
		return msg;
	}

	/// <summary>Reports slow patches and large patches in every build, each at most once per five seconds.</summary>
	void MaybeLogLargePatch(const std::string& message, int changed_chat_count, std::chrono::steady_clock::duration elapsed)
	{
		const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
		const auto now = std::chrono::steady_clock::now();
		const auto due = [now](std::chrono::steady_clock::time_point& last_report)
		{
			if (last_report != std::chrono::steady_clock::time_point::min() && now - last_report < std::chrono::seconds(5)) return false;
			last_report = now;
			return true;
		};
		const std::string detail = "bytes=" + std::to_string(message.size()) + ", changedChats=" + std::to_string(changed_chat_count);
		// Separate limits: a large but fast patch must not hide a slow one, nor be reported as slow.
		static auto last_slow_report = std::chrono::steady_clock::time_point::min();
		static auto last_large_report = std::chrono::steady_clock::time_point::min();
		// A patch that is both slow and large falls through to the large line while the slow line is rate-limited.
		if (elapsed_ms > kStatePatchSlowSerializationMs && due(last_slow_report))
			uam::diagnostics::Write("[performance] statePatch serialization took " + std::to_string(elapsed_ms) + " ms, " + detail);
		else if (message.size() > kStatePatchLargeMessageBytes && due(last_large_report))
			uam::diagnostics::Write("[performance] statePatch is large: " + detail + ", built in " + std::to_string(elapsed_ms) + " ms");
	}

	// Structural comparison: dumping these slices (folder icons carry PNG data URLs) cost milliseconds per tick.
	// Unlike dumped text, 1 and 1.0 compare equal and a NaN never does; these slices carry neither in practice.
	void AddChangedJsonField(nlohmann::json& patch_data, const char* field_name, const nlohmann::json& value, nlohmann::json& last_value)
	{
		if (value == last_value)
		{
			return;
		}

		patch_data[field_name] = value;
		last_value = value;
	}

	bool ChatSummaryHasPendingInteraction(const nlohmann::json& chat)
	{
		const auto acp_it = chat.find("acpSession");
		if (acp_it == chat.end() || !acp_it->is_object())
		{
			return false;
		}
		const auto permission_it = acp_it->find("pendingPermission");
		if (permission_it != acp_it->end() && !permission_it->is_null())
		{
			return true;
		}
		const auto user_input_it = acp_it->find("pendingUserInput");
		return user_input_it != acp_it->end() && !user_input_it->is_null();
	}

	/// <summary>The terminal launch a chat summary shows, or nothing without a terminal.</summary>
	std::optional<CliLaunchIdentity> CliLaunchIdentityOf(const nlohmann::json& chat)
	{
		const nlohmann::json::const_iterator terminal = chat.find("cliTerminal");
		if (terminal == chat.end() || !terminal->is_object() || !terminal->contains("terminalId")) return std::nullopt;
		return CliLaunchIdentity{terminal->value("terminalId", std::string{}), terminal->value("startupTime", 0.0)};
	}

	void RememberCliLaunch(const std::string& chat_id, const nlohmann::json& chat)
	{
		if (std::optional<CliLaunchIdentity> launch = CliLaunchIdentityOf(chat)) g_pushed_cli_launches_by_chat_id[chat_id] = std::move(*launch);
		else g_pushed_cli_launches_by_chat_id.erase(chat_id);
	}

	/// <summary>Publish launch ownership before output, independently of transcript throttling.</summary>
	bool CliLaunchIdentityChanged(const std::string& chat_id, const nlohmann::json& chat)
	{
		const auto before = g_pushed_cli_launches_by_chat_id.find(chat_id);
		const std::optional<CliLaunchIdentity> after = CliLaunchIdentityOf(chat);
		return before == g_pushed_cli_launches_by_chat_id.end() ? after.has_value() : !after || *after != before->second;
	}

	std::vector<std::string> ChatOrder(const uam::AppState& app)
	{
		std::vector<std::string> order;
		order.reserve(app.chats.size());
		for (const ChatSession& chat : app.chats) order.push_back(chat.id);
		return order;
	}

	/// <summary>The listed chats' ids by place; empty where the interface lists no chat.</summary>
	std::vector<std::string> ListedChatIds(const uam::AppState& app, const std::vector<std::uint64_t>& digests)
	{
		std::vector<std::string> ids(digests.size());
		for (std::size_t place = 0; place < digests.size(); ++place)
			if (digests[place] != 0) ids[place] = uam::strings::Trim(app.chats[place].id);
		return ids;
	}

	void ResetPushedChats(const uam::AppState& app, const nlohmann::json& chats, const uam::StateSerializer::ChatDigestScan& scan)
	{
		// The pushed state covers every compact summary field, so its digests are the next push's baseline.
		g_pushed_chats = {scan.layout, *scan.digests, ListedChatIds(app, *scan.digests), ChatOrder(app)};
		g_pushed_cli_launches_by_chat_id.clear();
		for (const nlohmann::json& chat : chats)
		{
			if (!chat.is_object()) continue;
			if (const std::string chat_id = uam::nlohmann_json::TrimmedStringValue(chat, {"id"}); !chat_id.empty()) RememberCliLaunch(chat_id, chat);
		}
	}

	void ForgetPushedChat(const std::string& chat_id)
	{
		g_pushed_cli_launches_by_chat_id.erase(chat_id);
		g_last_summary_push_time_by_chat_id.erase(chat_id);
		g_retained_chat_fields_by_chat_id.erase(chat_id);
	}

	/// <summary>Moves what was pushed to the chats' present places after the list changed; adds the ids the page must drop and the new order.</summary>
	void AlignPushedChats(const uam::AppState& app, const uam::StateSerializer::ChatDigestScan& scan, nlohmann::json& data)
	{
		if (g_pushed_chats.layout == scan.layout) return;
		std::unordered_map<std::string_view, std::uint64_t> pushed;
		pushed.reserve(g_pushed_chats.ids.size());
		for (std::size_t place = 0; place < g_pushed_chats.ids.size(); ++place)
			if (!g_pushed_chats.ids[place].empty() && g_pushed_chats.digests[place] != 0) pushed.emplace(g_pushed_chats.ids[place], g_pushed_chats.digests[place]);
		std::vector<std::string> ids = ListedChatIds(app, *scan.digests);
		std::vector<std::uint64_t> digests(ids.size(), 0);
		for (std::size_t place = 0; place < ids.size(); ++place)
			if (const auto known = pushed.find(ids[place]); known != pushed.end()) digests[place] = known->second;
		const std::unordered_set<std::string_view> listed(ids.begin(), ids.end());
		nlohmann::json removed = nlohmann::json::array();
		for (const auto& [chat_id, digest] : pushed)
		{
			if (listed.contains(chat_id)) continue;
			removed.push_back(std::string(chat_id));
			ForgetPushedChat(std::string(chat_id));
		}
		if (!removed.empty()) data["removedChatIds"] = std::move(removed);
		std::vector<std::string> order = ChatOrder(app);
		if (order != g_pushed_chats.order) data["chatOrder"] = order;
		g_pushed_chats = {scan.layout, std::move(digests), std::move(ids), std::move(order)};
	}

	void ReuseRetainedChatFields(nlohmann::json& chat, const uam::AcpSessionState* session, const std::vector<uam::StateSerializer::LiveChatSummary::Field>& lists);

	/// <summary>
	/// The summaries of the chats that changed since they were pushed, ready for the page. A chat inside its 100 ms window
	/// is left for a later push. catalogs receives every model catalogue stopped chats name; live_catalogs the chats whose
	/// session names its own, which is built only if the page lacks it.
	/// </summary>
	nlohmann::json BuildChangedChats(const uam::AppState& app, uam::StateSerializer::ChatDigestScan& scan, nlohmann::json& catalogs, std::unordered_map<std::string, const ChatSession*>& live_catalogs)
	{
		nlohmann::json changed = nlohmann::json::array();
		g_state_push_deferred = false;
		const auto now = g_state_push_clock();
		for (std::size_t place = 0; place < scan.digests->size(); ++place)
		{
			const std::uint64_t digest = (*scan.digests)[place];
			if (digest == g_pushed_chats.digests[place] || g_pushed_chats.ids[place].empty()) continue;
			const std::string& chat_id = g_pushed_chats.ids[place];
			const ChatSession& source = app.chats[place];
			nlohmann::json chat_catalogs = nlohmann::json::object();
			nlohmann::json chat;
			std::vector<uam::StateSerializer::LiveChatSummary::Field> lists;
			const auto live = scan.live_summaries.find(place);
			if (live != scan.live_summaries.end())
			{
				chat = std::move(live->second.summary);
				lists = std::move(live->second.fields);
			}
			else
			{
				chat = uam::StateSerializer::SerializeChatSummary(app, source, &chat_catalogs);
				// The scan already counted the chat's sub-agents.
				chat["managedSubagentCount"] = scan.ManagedSubagentCount(source.id);
			}
			const auto last_summary_push_it = g_last_summary_push_time_by_chat_id.find(chat_id);
			const bool launch_changed = g_pushed_chats.digests[place] == 0 || CliLaunchIdentityChanged(chat_id, chat);
			const bool summary_throttled = !launch_changed &&
			                               !ChatSummaryHasPendingInteraction(chat) &&
			                               last_summary_push_it != g_last_summary_push_time_by_chat_id.end() &&
			                               now - last_summary_push_it->second < kChatSummaryMinPushInterval;
			if (summary_throttled)
			{
				// The pushed digest stays, so the deferred change is retried on a later tick instead of silently dropped.
				const auto due = last_summary_push_it->second + kChatSummaryMinPushInterval;
				if (!g_state_push_deferred || due < g_deferred_state_push_due_at) g_deferred_state_push_due_at = due;
				g_state_push_deferred = true;
				continue;
			}
			g_last_summary_push_time_by_chat_id[chat_id] = now;
			g_pushed_chats.digests[place] = digest;
			RememberCliLaunch(chat_id, chat);
			catalogs.update(chat_catalogs);
			if (live != scan.live_summaries.end()) live_catalogs.emplace(chat["acpSession"].value("modelCatalogId", ""), &source);
			// The frontend replaces the whole chat, so a patched PNG icon needs its data URL as in stateUpdate.
			uam::icons::AddFrontendAsset(chat, app.data_root, source.custom_icon);
			// ...unless the page already holds it, or the chat's other large fields, from an earlier patch.
			ReuseRetainedChatFields(chat, live != scan.live_summaries.end() ? FindAcpSessionForChat(app, chat_id) : nullptr, lists);
			changed.push_back(std::move(chat));
		}
		return changed;
	}

	bool IsEmptyRetainedField(const nlohmann::json& value)
	{
		return value.is_null() || ((value.is_array() || value.is_object()) && value.empty()) || (value.is_string() && value.get_ref<const std::string&>().empty());
	}

	/// <summary>
	/// Leaves out of a patched chat the large fields the page already holds for it (#947): a PNG customIcon with its
	/// data URL, the live session's lists and kRetainedAcpSessionValues (named "acpSession.toolCalls" and so on).
	/// "reusedFields" maps a field to true (unchanged, omitted) or, for an array, to the count of leading entries the
	/// page keeps from its copy, the patch carrying only the entries after them; "reusedFieldsFrom" names the
	/// revision of that copy. While any such field is non-empty, "retainedFieldsRevision" asks the page to keep this
	/// patch's values. A page without that revision leaves the chat out, applies the rest and pulls full state, which clears this record.
	/// </summary>
	void ReuseRetainedChatFields(nlohmann::json& chat, const uam::AcpSessionState* session, const std::vector<uam::StateSerializer::LiveChatSummary::Field>& lists)
	{
		const std::string chat_id = uam::nlohmann_json::TrimmedStringValue(chat, {"id"});
		if (chat_id.empty()) return;
		const auto known = g_retained_chat_fields_by_chat_id.find(chat_id);
		std::unordered_map<std::string, std::vector<std::uint64_t>> current;
		nlohmann::json reused = nlohmann::json::object();
		// How many leading entries the page keeps; notes in the patch what it takes from its copy.
		const auto kept_entries = [&](const std::string& name, const std::vector<std::uint64_t>& entries) -> std::size_t
		{
			if (known == g_retained_chat_fields_by_chat_id.end()) return 0;
			const auto previous = known->second.fields.find(name);
			if (previous == known->second.fields.end()) return 0;
			const std::size_t kept = static_cast<std::size_t>(std::ranges::mismatch(entries, previous->second).in1 - entries.begin());
			if (kept == entries.size() && kept == previous->second.size()) reused[name] = true;
			// A streamed turn appends: earlier turn events and finished tool calls stay with the page.
			else if (kept > 0) reused[name] = kept;
			return kept;
		};
		const auto reuse_value = [&](nlohmann::json& owner, const char* field_name, const std::string& name)
		{
			const nlohmann::json::iterator field = owner.find(field_name);
			if (field == owner.end() || IsEmptyRetainedField(*field)) return;
			std::vector<std::uint64_t> digest{uam::StateSerializer::ValueDigest(*field)};
			if (kept_entries(name, digest) != 0) owner.erase(field);
			current[name] = std::move(digest);
		};
		// Other icons are a few bytes; a PNG icon carries its whole file as a data URL.
		if (const nlohmann::json::const_iterator icon = chat.find("customIcon"); icon != chat.end() && icon->is_object() && icon->contains("dataUrl"))
			reuse_value(chat, "customIcon", "customIcon");
		if (const nlohmann::json::iterator acp = chat.find("acpSession"); session != nullptr && acp != chat.end() && acp->is_object())
		{
			for (const uam::StateSerializer::LiveChatSummary::Field& list : lists)
			{
				const std::string name = std::string("acpSession.") + list.name;
				if (list.entries.empty())
				{
					(*acp)[list.name] = nlohmann::json::array();
					continue;
				}
				const std::size_t kept = kept_entries(name, list.entries);
				if (!reused.contains(name) || reused[name] != true) (*acp)[list.name] = uam::StateSerializer::LiveSessionFieldEntries(*session, list.name, kept);
				current[name] = list.entries;
			}
			for (const char* field_name : kRetainedAcpSessionValues) reuse_value(*acp, field_name, std::string("acpSession.") + field_name);
		}
		if (!reused.empty())
		{
			chat["reusedFields"] = std::move(reused);
			chat["reusedFieldsFrom"] = known->second.revision;
		}
		if (current.empty())
		{
			if (known != g_retained_chat_fields_by_chat_id.end()) g_retained_chat_fields_by_chat_id.erase(known);
			return;
		}
		const std::uint64_t revision = ++g_last_retained_chat_fields_revision;
		chat["retainedFieldsRevision"] = revision;
		g_retained_chat_fields_by_chat_id[chat_id] = RetainedChatFields{revision, std::move(current)};
	}

	std::string BuildStatePatchMessage(const uam::AppState& app, const nlohmann::json& fingerprint_state, uam::StateSerializer::ChatDigestScan scan, bool* has_payload = nullptr)
	{
		const auto started = std::chrono::steady_clock::now();
		const std::string selected_chat_id = ChatDomainService().SelectedChatId(app);
		nlohmann::json data = nlohmann::json::object();

		data["stateRevision"] = app.state_revision + 1;

		// A slice is absent when the serializer vouches that it equals the one last compared here.
		const auto compare_slice = [&](const char* name, nlohmann::json& baseline)
		{
			if (const nlohmann::json::const_iterator slice = fingerprint_state.find(name); slice != fingerprint_state.end()) AddChangedJsonField(data, name, *slice, baseline);
		};
		compare_slice("folders", g_last_pushed_folders_fingerprint);
		compare_slice("resourceCollections", g_last_pushed_resource_collections_fingerprint);
		compare_slice("providers", g_last_pushed_providers_fingerprint);
		compare_slice("providerModelCatalogs", g_last_pushed_provider_model_catalogs_fingerprint);
		compare_slice("startupNativeImports", g_last_pushed_startup_native_imports_fingerprint);
		compare_slice("settings", g_last_pushed_settings_fingerprint);
		compare_slice("memoryActivity", g_last_pushed_memory_fingerprint);
		compare_slice("cliVersionManager", g_last_pushed_cli_version_manager_fingerprint);
		compare_slice("shellActions", g_last_pushed_shell_actions_fingerprint);
		compare_slice("computePoolUsage", g_last_pushed_compute_pool_usage_fingerprint);
		compare_slice("hostAdmissionUsage", g_last_pushed_host_admission_usage_fingerprint);
		compare_slice("executionHostLoad", g_last_pushed_execution_host_load_fingerprint);
		compare_slice("prWatches", g_last_pushed_pr_watches_fingerprint);
		compare_slice("timers", g_last_pushed_timers_fingerprint);
		compare_slice("pendingDeletion", g_last_pushed_pending_deletion);
		// null means that nothing is being deleted.
		AddChangedJsonField(data, "deletionProgress", fingerprint_state.value("deletionProgress", nlohmann::json(nullptr)), g_last_pushed_deletion_progress);

		const std::string shell_notification = uam::nlohmann_json::TrimmedStringValue(fingerprint_state, {"shellActionNotification"});
		if (shell_notification != g_last_pushed_shell_action_notification)
		{
			data["shellActionNotification"] = shell_notification;
			g_last_pushed_shell_action_notification = shell_notification;
		}

		const std::string status_line = fingerprint_state.value("statusLine", std::string{});
		if (status_line != g_last_pushed_status_line)
		{
			data["statusLine"] = status_line;
			g_last_pushed_status_line = status_line;
		}

		if (selected_chat_id != g_last_pushed_selected_chat_id)
		{
			data["selectedChatId"] = uam::nlohmann_json::StringOrNull(selected_chat_id);
			g_last_pushed_selected_chat_id = selected_chat_id;
		}

		AlignPushedChats(app, scan, data);
		// Chats reference their catalogue by id; only catalogues the page has not been sent yet travel with them.
		nlohmann::json catalogs = nlohmann::json::object();
		std::unordered_map<std::string, const ChatSession*> live_catalogs;
		if (nlohmann::json changed_chats = BuildChangedChats(app, scan, catalogs, live_catalogs); !changed_chats.empty())
		{
			data["chats"] = std::move(changed_chats);
			nlohmann::json unsent = nlohmann::json::object();
			if (g_model_catalogs_reset_pending || g_sent_model_catalog_ids.size() > kMaxSentModelCatalogIds)
			{
				g_sent_model_catalog_ids.clear();
				g_model_catalogs_reset_pending = false;
				data["modelCatalogsReset"] = true;
			}
			for (auto& entry : catalogs.items())
				if (g_sent_model_catalog_ids.insert(entry.key()).second) unsent[entry.key()] = std::move(entry.value());
			for (const auto& [id, chat] : live_catalogs)
				if (g_sent_model_catalog_ids.insert(id).second) unsent[id] = uam::StateSerializer::LiveSessionModelCatalog(app, *chat);
			if (!unsent.empty()) data["modelCatalogs"] = std::move(unsent);
		}
		if (has_payload != nullptr)
		{
			*has_payload = data.size() > 1;
		}

		nlohmann::json msg = PushMessage(kPushTypeStatePatch);
		msg["data"] = std::move(data);
		const std::string message = DumpFrontendJson(msg);
		MaybeLogLargePatch(message, static_cast<int>(uam::nlohmann_json::ArrayFieldOrEmpty(msg["data"], "chats").size()), std::chrono::steady_clock::now() - started);
		if (g_state_patch_observer != nullptr) g_state_patch_observer(message);
		return message;
	}

	void BumpStateRevision(uam::AppState& app)
	{
		++app.state_revision;
	}

} // anonymous namespace

// ---------------------------------------------------------------------------
// Public push functions
// ---------------------------------------------------------------------------

namespace uam
{

	std::string StateUpdateForTests(const AppState& app)
	{
		return DumpFrontendJson(BuildFullStateUpdateMessage(app));
	}

	std::string SettingsPatchForTests(const AppState& app)
	{
		return DumpFrontendJson(StateSerializer::SerializeSettingsForPatch(app));
	}

	std::string StatePatchForTests(const AppState& before, const AppState& after)
	{
		ResetPatchBaselines(before, StateSerializer::SerializeFingerprint(before, true), StateSerializer::ScanChatDigests(before, g_state_push_clock()));
		return BuildStatePatchMessage(after, StateSerializer::SerializeFingerprint(after, true, false), StateSerializer::ScanChatDigests(after, g_state_push_clock()));
	}

	void SetStatePatchObserverForTests(void (*observer)(const std::string& message))
	{
		g_state_patch_observer = observer;
	}

	void ForgetSentModelCatalogs()
	{
		g_sent_model_catalog_ids.clear();
		g_model_catalogs_reset_pending = true;
		// A reloaded page holds no chat field copies either; the next patch sends each chat's large fields whole.
		g_retained_chat_fields_by_chat_id.clear();
	}

	void PrepareInitialDesktopStatePushBaseline(const AppState& app, nlohmann::json snapshot, bool summary_only)
	{
		const bool first_snapshot = !std::exchange(g_initial_desktop_snapshot_prepared, true);
		// Even a loading or non-summary reply releases the initial poll hold. A loading summary is an exact
		// baseline too: the later loaded chat catalogue must still publish its ordinary changed-chat patch.
		if (!first_snapshot || !summary_only || app.state_revision != 0) return;
		const StateSerializer::ScopedStampedCacheMode exact(StateSerializer::StampedCacheMode::Exact);
		const StateSerializer::StablePass stable_pass;
		StateSerializer::CaptureCatalogInputs(app);
		ResetPatchBaselines(app, std::move(snapshot), StateSerializer::ScanChatDigests(app, g_state_push_clock()));
		// Desktop pulls retain the existing reset/resend contract for the next patch that carries chats.
		ForgetSentModelCatalogs();
	}

	bool HasDeferredStatePush()
	{
		return g_state_push_deferred;
	}

	int MillisecondsUntilDeferredStatePushDue()
	{
		const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(g_deferred_state_push_due_at - g_state_push_clock()).count();
		return remaining < 1 ? 1 : static_cast<int>(remaining);
	}

	int CapPollDelayForDeferredStatePush(int delay_ms)
	{
		if (HasDeferredStatePush()) delay_ms = std::min(delay_ms, MillisecondsUntilDeferredStatePushDue());
		// The reconciliation bound holds only if the poll loop wakes for it instead of on its idle interval.
		if (g_state_reconciliation_pending)
		{
			const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(g_last_state_reconciliation_at + ReconciliationInterval() - g_state_push_clock()).count();
			delay_ms = std::min(delay_ms, remaining < 1 ? 1 : static_cast<int>(std::min<long long>(remaining, ReconciliationInterval().count())));
		}
		return delay_ms;
	}

	void SetStatePushClockForTests(std::chrono::steady_clock::time_point (*clock)())
	{
		g_state_push_clock = clock != nullptr ? clock : &std::chrono::steady_clock::now;
	}

	bool DeferredStatePushDue()
	{
		return g_state_push_deferred && g_state_push_clock() >= g_deferred_state_push_due_at;
	}

	bool StateReconciliationDue()
	{
		return (g_state_reconciliation_pending || uam::paths::RecentPathProbeChangeCount() != g_reconciled_path_changes) &&
		    ReconciliationIntervalElapsed(g_state_push_clock());
	}

	void SetStateCacheVerificationAfterEveryPushForTests(bool verify)
	{
		g_verify_state_caches_after_every_push = verify;
	}

	static bool PushStateUpdateIfChangedOnce(CefRefPtr<CefBrowser> browser, AppState& app);

	bool PushStateUpdateIfChanged(CefRefPtr<CefBrowser> browser, AppState& app)
	{
		const bool pushed = PushStateUpdateIfChangedOnce(browser, app);
		VerifyStateCachesForTests(app);
		return pushed;
	}

	static bool PushStateUpdateIfChangedOnce(CefRefPtr<CefBrowser> browser, AppState& app)
	{
		ReconciledPush reconciled_push;
		// The slices, the digest scan and the summaries built for changed chats read the same unchanged state.
		const uam::StateSerializer::StablePass stable_pass;
		uam::StateSerializer::CaptureCatalogInputs(app);
		const auto fingerprint_started = std::chrono::steady_clock::now();
		const nlohmann::json fingerprint_state = uam::StateSerializer::SerializeFingerprint(app, true, false);
		const auto fingerprint_finished = std::chrono::steady_clock::now();
		static auto last_slow_fingerprint_report = std::chrono::steady_clock::time_point::min();
		const auto fingerprint_ms = std::chrono::duration_cast<std::chrono::milliseconds>(fingerprint_finished - fingerprint_started);
		if (fingerprint_ms >= std::chrono::milliseconds(50) &&
		    (last_slow_fingerprint_report == std::chrono::steady_clock::time_point::min() ||
		     fingerprint_finished - last_slow_fingerprint_report >= std::chrono::seconds(5)))
		{
			uam::diagnostics::Write("[performance] State fingerprint took " + std::to_string(fingerprint_ms.count()) +
			                        " ms across " + std::to_string(app.chats.size()) + " chats.");
			last_slow_fingerprint_report = fingerprint_finished;
		}
		bool has_payload = false;
		const std::string message = BuildStatePatchMessage(app, fingerprint_state, reconciled_push.ScanChats(app), &has_payload);
		if (!has_payload)
		{
			return false;
		}
		BumpStateRevision(app);
		PostPush(browser, message);
		return true;
	}

	/// <summary>Cheap key of the summary classes that bypass the 100 ms window inside BuildChangedChats.</summary>
	std::string RuntimeUrgentSignature(const AppState& app)
	{
		std::string signature;
		for (const auto& session : app.acp_sessions)
		{
			if (session == nullptr) continue;
			signature += session->pending_permission.request_id_json;
			signature += '|';
			signature += session->pending_user_input.request_id_json;
			signature += ';';
		}
		for (const UamControlCapability& capability : app.uam_control_capabilities)
		{
			if (capability.pending_approval.has_value()) signature += "a" + capability.pending_approval->request_id + ';';
		}
		for (const auto& [chat_id, state] : app.computer_use_by_chat_id)
		{
			if (!state.application_request_id.empty()) signature += "r" + chat_id + state.application_request_id + ';';
		}
		for (const auto& terminal : app.cli_terminals)
		{
			if (terminal == nullptr) continue;
			signature += terminal->terminal_id;
			signature += '@';
			signature += std::to_string(terminal->startup_time_s);
			signature += ';';
		}
		return signature;
	}

	bool PushRuntimeStateUpdateIfChanged(CefRefPtr<CefBrowser> browser, AppState& app, bool urgent)
	{
		const auto now = g_state_push_clock();
		std::string urgent_signature = RuntimeUrgentSignature(app);
		// A real desktop has not received any full state yet. Its first bridge snapshot covers these changes;
		// sending a diff now duplicates all chats and can overtake that snapshot on the separate push channel.
		// Headless polling and explicit request-handler pushes retain their ordinary revision/publication path.
		if (browser && !g_initial_desktop_snapshot_prepared && app.state_revision == 0 && urgent_signature.empty())
		{
			if (!g_initial_desktop_snapshot_hold_started_at) g_initial_desktop_snapshot_hold_started_at = now;
			const auto due = *g_initial_desktop_snapshot_hold_started_at + kInitialDesktopSnapshotHold;
			// A failed frontend must not stop revisions advancing for phone clients. Schedule the existing
			// deferred-push wakeup too, so even a single held change publishes when this bounded hold ends.
			if (now >= *g_initial_desktop_snapshot_hold_started_at && now < due)
			{
				if (!g_state_push_deferred || due < g_deferred_state_push_due_at || g_deferred_state_push_due_at <= now) g_deferred_state_push_due_at = due;
				g_state_push_deferred = true;
				return false;
			}
		}
		if (urgent_signature != g_last_runtime_urgent_signature) urgent = true;
		if (!urgent && g_last_runtime_state_rebuild_at != std::chrono::steady_clock::time_point{} &&
		    now - g_last_runtime_state_rebuild_at < kChatSummaryMinPushInterval)
		{
			// Defer instead of dropping: the poll scheduler wakes when the window ends.
			// A past-due deadline cannot publish before the window ends, so it moves out too; left in the past it makes the scheduler poll every 1 ms.
			const auto due = g_last_runtime_state_rebuild_at + kChatSummaryMinPushInterval;
			if (!g_state_push_deferred || due < g_deferred_state_push_due_at || g_deferred_state_push_due_at <= now) g_deferred_state_push_due_at = due;
			g_state_push_deferred = true;
			return false;
		}
		g_last_runtime_state_rebuild_at = now;
		g_last_runtime_urgent_signature = std::move(urgent_signature);
		++g_runtime_state_rebuild_count;
		return PushStateUpdateIfChanged(browser, app);
	}

	std::size_t RuntimeStateRebuildCountForTests() { return g_runtime_state_rebuild_count; }

	void PushStateUpdate(CefRefPtr<CefBrowser> browser, AppState& app)
	{
		BumpStateRevision(app);
		{
			ReconciledPush reconciled_push;
			// The full state and the digest baselines taken from it read the same unchanged state.
			const uam::StateSerializer::StablePass stable_pass;
			uam::StateSerializer::CaptureCatalogInputs(app);
			nlohmann::json message = BuildFullStateUpdateMessage(app);
			const std::string serialized_message = DumpFrontendJson(message);
			// Reuse this push snapshot; strip baseline telemetry only after serializing its wire payload.
			ResetPatchBaselines(app, std::move(message["data"]), reconciled_push.ScanChats(app));
			PostPush(browser, serialized_message);
		}
		VerifyStateCachesForTests(app);
	}

	namespace
	{
		/// Streamed tokens can split a secret; each stream holds back a possible secret prefix until it resolves.
		struct SecretStream
		{
			uam::secrets::StreamFilter filter;
			int message_index = 0;
		};
		std::mutex g_secret_streams_mutex;
		std::unordered_map<std::string, SecretStream> g_secret_streams;

		void PostStreamToken(CefRefPtr<CefBrowser> browser, const std::string& chat_id, int message_index, const std::string& token)
		{
			nlohmann::json msg = PushMessage(kPushTypeStreamToken);
			msg["chatId"] = chat_id;
			msg["token"] = token;
			msg["messageIndex"] = message_index;
			PostPush(browser, DumpFrontendJson(msg));
		}
	}

	void PushStreamToken(CefRefPtr<CefBrowser> browser, const std::string& chat_id, int message_index, const std::string& token)
	{
		if (!uam::secrets::Active())
		{
			PostStreamToken(browser, chat_id, message_index, token);
			return;
		}
		std::string safe;
		std::string previous;
		int previous_index = 0;
		{
			std::lock_guard lock(g_secret_streams_mutex);
			SecretStream& stream = g_secret_streams[chat_id];
			if (stream.message_index != message_index)
			{
				previous = stream.filter.Flush();
				previous_index = stream.message_index;
			}
			stream.message_index = message_index;
			safe = stream.filter.Push(token);
		}
		if (!previous.empty()) PostStreamToken(browser, chat_id, previous_index, previous);
		if (!safe.empty()) PostStreamToken(browser, chat_id, message_index, safe);
	}

	void PushStreamDone(CefRefPtr<CefBrowser> browser, const std::string& chat_id)
	{
		std::optional<SecretStream> held;
		{
			std::lock_guard lock(g_secret_streams_mutex);
			if (const auto found = g_secret_streams.find(chat_id); found != g_secret_streams.end())
			{
				held = std::move(found->second);
				g_secret_streams.erase(found);
			}
		}
		if (held.has_value())
			if (const std::string rest = held->filter.Flush(); !rest.empty()) PostStreamToken(browser, chat_id, held->message_index, rest);
		nlohmann::json msg = PushMessage(kPushTypeStreamDone);
		msg["chatId"] = chat_id;
		PostPush(browser, DumpFrontendJson(msg));
	}

	void PushCliOutput(CefRefPtr<CefBrowser> browser, const std::string& frontend_chat_id, const std::string& source_chat_id, const std::string& terminal_id, double startup_time_s, const std::string& raw_bytes)
	{
		nlohmann::json msg = PushMessage(kPushTypeCliOutput);
		msg["sessionId"] = frontend_chat_id;
		msg["sourceChatId"] = source_chat_id;
		msg["terminalId"] = terminal_id;
		msg["startupTime"] = startup_time_s;
		msg["data"] = uam::base64::Encode(raw_bytes);
		PostPush(browser, DumpFrontendJson(msg));
	}

	void PushAttachmentProgress(CefRefPtr<CefBrowser> browser, const std::string& chat_id, const std::string& attachment_id, const std::uintmax_t copied_bytes, const std::uintmax_t total_bytes)
	{
		nlohmann::json msg = PushMessage(kPushTypeAttachmentProgress);
		msg["chatId"] = chat_id;
		msg["attachmentId"] = attachment_id;
		msg["copiedBytes"] = copied_bytes;
		msg["totalBytes"] = total_bytes;
		PostPush(browser, DumpFrontendJson(msg));
	}

	void PushCompanionConfirmations(CefRefPtr<CefBrowser> browser, const nlohmann::json& items)
	{
		nlohmann::json msg = PushMessage(kPushTypeCompanionConfirmations);
		msg["items"] = items;
		PostPush(browser, DumpFrontendJson(msg));
	}

	void PushDictationEvent(CefRefPtr<CefBrowser> browser, const DictationEvent& event)
	{
		nlohmann::json msg = PushMessage(kPushTypeDictation);
		msg["dictationId"] = event.dictation_id;
		switch (event.type)
		{
			case DictationEventType::Interim:
				msg["event"] = "interim";
				msg["text"] = event.text;
				break;
			case DictationEventType::Final:
				msg["event"] = "final";
				msg["text"] = event.text;
				break;
			case DictationEventType::Error:
				msg["event"] = "error";
				msg["message"] = event.text;
				break;
			case DictationEventType::End:
				msg["event"] = "end";
				break;
		}
		PostPush(browser, DumpFrontendJson(msg));
	}

} // namespace uam
