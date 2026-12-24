#pragma once

#include "common/state/app_state.h"

// nlohmann/json is provided by the CMake dependency target.
// and the include path is added to the target, so this include works
// once CMake has run FetchContent.
#include <nlohmann/json.hpp>

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct ChatMessagePage;

namespace uam
{
struct StartupNativeImportSnapshot;

/// <summary>
/// Converts AppState to a nlohmann::json object suitable for serialising
/// to window.uamPush() or returning from a getInitialState CEF query.
///
/// Only the fields the React frontend needs are included — internal runtime
/// state such as pending calls and platform task handles is omitted.
/// </summary>
class StateSerializer
{
  public:
	/// <summary>
	/// While one is alive on this thread, serializations share catalog snapshots and workspace roots instead of
	/// recomputing them per call. AppState must not change during its lifetime.
	/// </summary>
	class StablePass
	{
	  public:
		StablePass() : m_owner(BeginStablePass()) {}
		~StablePass() { if (m_owner) EndStablePass(); }
		StablePass(const StablePass&) = delete;
		StablePass& operator=(const StablePass&) = delete;

	  private:
		bool m_owner;
	};

	/// <summary>Transcript messages hashed on this thread so far, so tests can bound the hashing one push performs.</summary>
	static std::size_t HashedTranscriptMessageCountForTests();

	/// <summary>
	/// How serializations on this thread treat values cached by revision stamp (a loaded transcript digest).
	/// Exact, the default, computes from the source and stores nothing: a digest stored outside a push could be
	/// pinned by a later write through a reference taken before it was computed, with no Verify pass owed for it.
	/// Trust reuses a value whose stamp is unchanged; only state pushes do, because only they are followed by a Verify pass. Verify recomputes every value Trust would
	/// have reused; a difference is repaired, counted and logged. That is the full reconciliation behind the stamps.
	/// </summary>
	enum class StampedCacheMode { Exact, Trust, Verify };

	class ScopedStampedCacheMode
	{
	  public:
		explicit ScopedStampedCacheMode(StampedCacheMode mode) : m_previous(SetStampedCacheMode(mode)) {}
		~ScopedStampedCacheMode() { SetStampedCacheMode(m_previous); }
		ScopedStampedCacheMode(const ScopedStampedCacheMode&) = delete;
		ScopedStampedCacheMode& operator=(const ScopedStampedCacheMode&) = delete;

	  private:
		StampedCacheMode m_previous;
	};

	/// <summary>Values reused by revision stamp on this thread so far without recomputing them.</summary>
	static std::size_t TrustedCacheReadCount();

	/// <summary>Times a live session's tool calls were serialized from the session on this thread so far.</summary>
	static std::size_t LiveToolCallSerializationCountForTests();

	/// <summary>Entries of live sessions' lists (tool calls, turn events, diagnostics and so on) pushes on this thread serialized to digest them so far.</summary>
	static std::size_t LiveEntrySerializationCountForTests();

	/// <summary>Times the providerModelCatalogs slice was built on this thread so far.</summary>
	static std::size_t CatalogSliceBuildCountForTests();

	/// <summary>Times a push built one of the slices it may leave out (folders, settings, provider installations and so on) on this thread so far.</summary>
	static std::size_t PushedSliceBuildCountForTests();

	/// <summary>Chat summaries ScanChatDigests computed on this thread so far.</summary>
	static std::size_t ScannedChatSummaryCountForTests();

	/// <summary>Drops what pushes remember about slices the page holds; call when the pushed baselines are replaced, so the next push compares every slice again.</summary>
	static void ForgetComparedSlices();

	/// <summary>The settings as patches carry them.</summary>
	static nlohmann::json SerializeSettingsForPatch(const AppState& app);

	/// <summary>Reused values verifying passes found different from their source so far, on any thread.</summary>
	static std::size_t CacheDivergenceCount();

	/// <summary>Writes one [desync] line naming up to five values the verifying pass on this thread repaired, if any.</summary>
	static void FlushCacheDivergenceReport();

	/// <summary>
	/// Loaded transcripts pushes on this thread rehashed although their content had not changed: something read
	/// them through a non-const path, which restamps. A count that keeps rising means the stamps are being defeated.
	/// </summary>
	static std::size_t RestampedUnchangedTranscriptCount();

	/// <summary>The same for live sessions' tool calls: rebuilt after a restamp although nothing in them had changed.</summary>
	static std::size_t RestampedUnchangedToolCallCount();

	/// <summary>
	/// Reads the catalogue inputs (including the service generation) for the current StablePass now. A push calls
	/// it before it serializes anything, so a catalogue value computed during the pass is never stored under a
	/// generation read after a writer on another thread had already changed the service.
	/// </summary>
	static void CaptureCatalogInputs(const AppState& app);

	/// Serialise the application state, optionally omitting loaded chat messages. Chats reference their model
	/// catalogue by acpSession.modelCatalogId; "modelCatalogs" holds each referenced catalogue once.
	static nlohmann::json Serialize(const AppState& app, bool summary_only = false);

	/// Serialise state summaries; compact catalogs are internal comparison tokens and need patch hydration.
	/// Without include_chats the "chats" slice is omitted; pushes compare ScanChatDigests instead. Such a push also leaves
	/// out each slice that equals the one it last compared with its baseline (see ForgetComparedSlices).
	static nlohmann::json SerializeFingerprint(const AppState& app, bool compact_catalogs = false, bool include_chats = true);

	/// <summary>Digest of one visible chat's compact fingerprint summary; the chat pointer is valid until AppState changes.</summary>
	struct ChatSummaryDigest
	{
		const ChatSession* chat = nullptr;
		std::uint64_t digest = 0;
	};

	/// <summary>
	/// Digests every visible chat's compact fingerprint summary, in SerializeFingerprint order, from the same field
	/// code that builds its JSON but without building it: equal digests mean an unchanged summary.
	/// </summary>
	static std::vector<ChatSummaryDigest> SerializeChatFingerprintDigests(const AppState& app);

	/// <summary>
	/// A live session's summary as a push describes it: the lists that grow with a turn or a session are given by the
	/// digest of each entry, so the push builds only the entries the page lacks, and the model catalogue by its id.
	/// </summary>
	struct LiveChatSummary
	{
		struct Field
		{
			/// Its name in acpSession.
			const char* name = "";
			std::vector<std::uint64_t> entries;
		};
		/// Without those fields and without the wait counter, which alone never publishes a summary.
		nlohmann::json summary;
		std::vector<Field> fields;
	};

	/// <summary>The entries of a LiveChatSummary field from the given one on, as Serialize writes them.</summary>
	static nlohmann::json LiveSessionFieldEntries(const AcpSessionState& session, std::string_view name, std::size_t from);

	/// <summary>The catalogue behind the modelCatalogId of a live session's summary.</summary>
	static nlohmann::json LiveSessionModelCatalog(const AppState& app, const ChatSession& chat);

	/// <summary>Content digest of a serialized value, stable within this process.</summary>
	static std::uint64_t ValueDigest(const nlohmann::json& value);

	/// <summary>What one push learns about every chat, at a cost that follows how many changed.</summary>
	struct ChatDigestScan
	{
		/// Changes whenever a chat is added, removed, moved, shown or hidden; until then a place in the list names the same chat.
		std::uint64_t layout = 0;
		/// One digest per chat by its place in app.chats, zero for a chat the interface does not list. Valid until this thread's next scan.
		const std::vector<std::uint64_t>* digests = nullptr;
		/// What the scan already built of the chats with a live session, by place.
		std::unordered_map<std::size_t, LiveChatSummary> live_summaries;
		/// A verifying pass has now compared everything it owed; otherwise the next one continues.
		bool verified = true;

		std::size_t ManagedSubagentCount(const std::string& chat_id) const;
		const std::unordered_map<std::string, std::size_t>* managed_subagent_counts = nullptr;
	};

	/// <summary>
	/// The digests SerializeChatFingerprintDigests computes, reusing each chat's previous one while neither the chat nor
	/// anything outside it that its summary reads has moved. Under Verify it also recomputes a slice of the reused ones
	/// and of the transcripts and catalogues behind them, and repairs and reports what differs.
	/// </summary>
	static ChatDigestScan ScanChatDigests(const AppState& app, std::chrono::steady_clock::time_point now);

	/// <summary>While one is alive, a verifying pass on this thread compares everything at once instead of a slice.</summary>
	class ScopedCompleteVerification
	{
	  public:
		ScopedCompleteVerification() { BeginCompleteVerification(); }
		~ScopedCompleteVerification() { EndCompleteVerification(); }
		ScopedCompleteVerification(const ScopedCompleteVerification&) = delete;
		ScopedCompleteVerification& operator=(const ScopedCompleteVerification&) = delete;
	};

	/// Hydrate a changed chat summary for frontend patches. With model_catalogs, its acpSession carries a
	/// modelCatalogId into that table instead of availableModels and configOptions.
	static nlohmann::json SerializeChatSummary(const AppState& app, const ChatSession& chat, nlohmann::json* model_catalogs = nullptr);

	/// <summary>
	/// Moves an acpSession's availableModels and configOptions into catalogs under their content digest and leaves
	/// a modelCatalogId in their place, as Serialize does for every chat ("modelCatalogs" maps id to catalogue).
	/// </summary>
	static void ReferenceModelCatalog(nlohmann::json& acp_session, nlohmann::json& catalogs);

	/// <summary>Serializes bounded startup discovery metadata without private transcript payloads.</summary>
	static nlohmann::json SerializeStartupNativeImports(const StartupNativeImportSnapshot& snapshot);

	/// Serialise a single chat session (messages included).
	static nlohmann::json SerializeSession(const ChatSession& session, bool reuse_selected_history = false);

	/// Return the message digest used in serialized chat state.
	static std::string MessageDigest(const ChatSession& session, bool reuse_selected_history = false);

	/// <summary>Number of messages hashed by the latest selected-history summary, for performance diagnostics.</summary>
	static std::size_t SelectedHistoryRehashedMessageCount();

	/// Serialise one bounded message page without serialising the rest of the session.
	static nlohmann::json SerializeMessagePage(const ChatSession& session,
	                                           std::size_t limit,
	                                           std::optional<std::size_t> before,
	                                           bool defer_tool_call_content = false,
	                                           std::string_view known_digest = {}, bool reuse_selected_history = false);

	/// Build the full persisted tool-call detail returned on demand.
	static std::string ToolCallContentForFrontend(const ToolCall& tool_call);
	static std::string ToolCallContentForFrontend(const AcpToolCallState& tool_call);

	/// Return one bounded, UTF-8-safe page of tool-call output.
	/// <summary>Serializes detached global page coordinates without digesting or hydrating the full transcript.</summary>
	static nlohmann::json SerializeDetachedMessagePage(const ChatMessagePage& page,
	    bool defer_tool_call_content, std::string_view known_digest = {}, bool allow_unchanged = true);
	static nlohmann::json ToolCallContentPageForFrontend(std::string_view content,
	                                                     std::size_t offset);
	static nlohmann::json ToolCallContentPageForFrontend(const ToolCall& tool, std::size_t offset);
	static nlohmann::json ToolCallContentPageForFrontend(const AcpToolCallState& tool, std::size_t offset);

	/// Serialise a single folder.
	static nlohmann::json SerializeFolder(const ChatFolder& folder, bool probe_directory = true);

	/// Serialise a resource collection and its ordered references.
	static nlohmann::json SerializeResourceCollection(const ResourceCollection& collection);

	/// Serialise a single resource reference.
	static nlohmann::json SerializeResourceReference(const ResourceReference& reference);

	/// Adds what the settings fields alone cannot supply to each host: its icon image and the checksum of the helper this build
	/// packages for it. Every settings slice sent to the page needs it, because a slice replaces the page's hosts whole.
	static void DecorateExecutionHosts(const AppState& app, nlohmann::json& settings);

	/// Serialise a provider profile.
	/// <summary>Unused worktrees that wait for an answer, and the chats whose worktree was reduced to its changed files.</summary>
	static nlohmann::json SerializeWorktreeCleanup(const AppState& app);
	static nlohmann::json SerializeProvider(const ProviderProfile& profile);

  private:
	static bool BeginStablePass();
	static void EndStablePass();
	static StampedCacheMode SetStampedCacheMode(StampedCacheMode mode);
	static void BeginCompleteVerification();
	static void EndCompleteVerification();
};

} // namespace uam
