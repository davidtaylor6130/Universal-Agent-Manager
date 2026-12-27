#include "test_harness.h"
#include "app/execution_routing_integration.h"
#include "app/execution_routing_service.h"
#include "app/memory_service.h"
#include "app/persistence_coordinator.h"
#include "app/transcript_retention_service.h"
#include "app/uam_control_service.h"
#include "cef/chat_digest_table.h"
#include "computer_use/computer_use_mcp_server.h"
#include "common/config/custom_icon.h"
#include "common/memory/memory_levels.h"
#include "common/memory/memory_policy.h"
#include "common/paths/recent_path_probe.h"
#include "common/runtime/acp/acp_session_internal.h"
#include "common/secrets/secret_redactor.h"

#include <algorithm>
#include <atomic>
#include <array>
#include <future>
#include <memory>
#include <numeric>
#include <set>
#include <thread>

using namespace uam_test;

namespace
{
	constexpr std::chrono::milliseconds kInteractionBudget{250};
	constexpr std::chrono::milliseconds kHistoryPageBudget{1000};
	constexpr std::chrono::milliseconds kStartupBudget{10000};

	/// <summary>Times real service completion on this machine and reports the failing operation.</summary>
	void RequireBudget(const std::string& label, std::chrono::steady_clock::time_point started,
	                   std::chrono::milliseconds budget)
	{
		const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
		std::cout << "[TIMING] " << label << ": " << elapsed << " ms (limit " << budget.count() << " ms)\n";
		if (elapsed > static_cast<double>(budget.count()))
		{
			throw TestFailure(label + " took " + std::to_string(elapsed) + " ms; limit " + std::to_string(budget.count()) + " ms");
		}
	}

	ChatSession HistoryFixture(std::size_t count)
	{
		ChatSession chat;
		chat.id = "performance-history";
		chat.updated_at = "2026-10-11T20:00:00Z";
		chat.messages.reserve(count);
		for (std::size_t index = 0; index < count; ++index)
		{
			Message message;
			message.role = index % 2 == 0 ? MessageRole::User : MessageRole::Assistant;
			message.content = "Message " + std::to_string(index) + ": " + std::string(2048, 'x');
			chat.messages.push_back(std::move(message));
		}
		return chat;
	}

	void CheckColdHistoryPage(std::size_t count)
	{
		TempDir temp("uam-performance-cold-history");
		const ChatSession fixture = HistoryFixture(count);
		UAM_ASSERT(ChatRepository::SaveChat(temp.root, fixture));
		// Fixture creation and writes are excluded; the timed path is the actual cold-read fallback.
		const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, fixture.id, true);
		UAM_ASSERT(loaded.has_value());
		const nlohmann::json page = uam::StateSerializer::SerializeMessagePage(*loaded, 50, std::nullopt, true);
		UAM_ASSERT_EQ(page["totalCount"].get<std::size_t>(), count);
		UAM_ASSERT_EQ(page["messages"].size(), std::min(count, std::size_t{50}));
		UAM_ASSERT_EQ(page["messages"].back()["content"].get<std::string>(), fixture.messages.back().content);
		RequireBudget("cold initial history page, " + std::to_string(count) + " messages", started, kHistoryPageBudget);
	}
}

UAM_TEST(PerformanceColdHistoryPage20Messages)
{
	CheckColdHistoryPage(20);
}

UAM_TEST(PerformanceColdHistoryPage50Messages)
{
	CheckColdHistoryPage(50);
}

UAM_TEST(PerformanceColdHistoryPage200Messages)
{
	CheckColdHistoryPage(200);
}

UAM_TEST(PerformanceColdHistoryPage10000Messages)
{
	CheckColdHistoryPage(10000);
}

UAM_TEST(PerformanceCachedHugeHistoryPageResponse)
{
	TempDir temp("uam-performance-cached-history");
	const ChatSession fixture = HistoryFixture(10000);
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, fixture));
	const std::optional<ChatSession> loaded = ChatRepository::LoadLocalChat(temp.root, fixture.id, true);
	UAM_ASSERT(loaded.has_value());
	const std::shared_ptr<PreparedChatSave> prepared = uam::MessageTailCache::Prepare(temp.root, *loaded);
	UAM_ASSERT(prepared != nullptr);
	UAM_ASSERT(ChatRepository::PublishPreparedChatSave(prepared));
	const ChatSession summary = ChatRepository::LoadLocalChatSummaries(temp.root).front();
	for (int repetition = 0; repetition < 5; ++repetition)
	{
		const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		const std::optional<nlohmann::json> page = uam::MessageTailCache::Read(temp.root, fixture.id,
		    summary.persisted_message_count, summary.persisted_messages_digest, 50);
		UAM_ASSERT(page.has_value());
		UAM_ASSERT_EQ((*page)["messages"].size(), std::size_t{50});
		UAM_ASSERT_EQ((*page)["startIndex"].get<std::size_t>(), std::size_t{9950});
		RequireBudget("cached huge history page", started, kInteractionBudget);
	}
}

UAM_TEST(PerformanceInitialStateSummaryResponse)
{
	uam::AppState app;
	for (int index = 0; index < 1000; ++index)
	{
		ChatSession chat;
		chat.id = "summary-" + std::to_string(index);
		chat.title = chat.id;
		chat.messages_loaded = false;
		chat.persisted_message_count = 10000;
		chat.persisted_messages_digest = "persisted-summary";
		app.chats.push_back(std::move(chat));
	}
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const nlohmann::json response = uam::StateSerializer::Serialize(app, true);
	UAM_ASSERT_EQ(response["chats"].size(), std::size_t{1000});
	RequireBudget("initial-state summary service response (not application launch)", started, kStartupBudget);
}

UAM_TEST(PerformanceColdLocalSummaryCatalogue)
{
	TempDir temp("uam-performance-cold-summary-catalogue");
	const fs::path chats = AppPaths::UamChatsRootPath(temp.root);
	fs::create_directories(chats);
	for (int index = 0; index < 1000; ++index)
	{
		const std::string id = "cold-summary-" + std::to_string(index);
		const nlohmann::json document = {
		    {"id", id}, {"title", id}, {"provider_id", "gemini-cli"},
		    {"created_at", "2026-01-01 12:00:00"}, {"updated_at", "2026-01-01 12:00:00"},
		    {"messages", nlohmann::json::array({{{"role", "user"}, {"content", "Request"}},
		                                      {{"role", "assistant"}, {"content", "Response"}}})}};
		std::ofstream file(chats / (id + ".json"));
		file << document.dump();
		UAM_ASSERT(file.good());
	}
	// The catalogue must read every primary and republish every summary cache, so on shared runners the
	// file-system floor alone approaches the fixed 1000 ms (#526). Measure that floor on this machine with
	// the same reads plus a plain unsynced temp write and rename per file, outside production code; the
	// budget allows twice it with 1000 ms kept as the floor, so a durable sync per cache write still fails.
	TempDir floor_root("uam-performance-cold-summary-floor");
	std::array<std::chrono::steady_clock::duration, 3> floors{};
	for (std::size_t sample = 0; sample < floors.size(); ++sample)
	{
		const fs::path copies = floor_root.root / std::to_string(sample);
		fs::create_directories(copies);
		const std::chrono::steady_clock::time_point floor_started = std::chrono::steady_clock::now();
		for (const fs::directory_entry& entry : fs::directory_iterator(chats))
		{
			const fs::path temp_copy = copies / (entry.path().filename().string() + ".tmp");
			{
				std::ofstream copy(temp_copy, std::ios::binary);
				copy << ReadFile(entry.path());
				UAM_ASSERT(copy.good());
			}
			fs::rename(temp_copy, copies / entry.path().filename());
		}
		floors[sample] = std::chrono::steady_clock::now() - floor_started;
		fs::remove_all(copies);
	}
	std::ranges::sort(floors);
	const std::chrono::milliseconds budget = std::max(kHistoryPageBudget,
	    std::chrono::ceil<std::chrono::milliseconds>(2 * floors[1]));
	std::cout << "[TIMING] cold catalogue file-system floor: "
	          << std::chrono::duration<double, std::milli>(floors[1]).count() << " ms\n";
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	const std::vector<ChatSession> summaries = ChatRepository::LoadLocalChatSummaries(temp.root);
	UAM_ASSERT_EQ(summaries.size(), std::size_t{1000});
	for (const ChatSession& chat : summaries)
	{
		UAM_ASSERT(chat.messages.empty());
		UAM_ASSERT_EQ(chat.persisted_message_count, std::size_t{2});
	}
	RequireBudget("cold 1000-chat summary catalogue with cache regeneration", started, budget);
}

UAM_TEST(ColdSummaryCacheRegenerationPreservesPrimaryHistory)
{
	TempDir temp("uam-cold-summary-recovery");
	const ChatSession fixture = HistoryFixture(20);
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, fixture));
	const fs::path primary = AppPaths::UamChatFilePath(temp.root, fixture.id);
	const fs::path cache = AppPaths::UamChatSummaryFilePath(temp.root, fixture.id);
	const std::string original = uam::io::ReadTextFile(primary);
	for (const bool corrupt : {false, true})
	{
		if (corrupt) UAM_ASSERT(uam::io::WriteTextFile(cache, "invalid cache"));
		else fs::remove(cache);
		std::vector<ChatSession> summaries = ChatRepository::LoadLocalChatSummaries(temp.root);
		UAM_ASSERT_EQ(summaries.size(), std::size_t{1});
		UAM_ASSERT_EQ(summaries.front().persisted_message_count, std::size_t{20});
		UAM_ASSERT(summaries.front().messages.empty());
		UAM_ASSERT(ChatRepository::HydrateChatMessages(temp.root, summaries.front()));
		UAM_ASSERT_EQ(summaries.front().messages.back().content, fixture.messages.back().content);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(primary), original);
		UAM_ASSERT(!uam::io::ReadTextFile(cache).empty());
	}
}

UAM_TEST(UndatedChatSummaryCacheIsReusedWithoutRegeneration)
{
	TempDir temp("uam-undated-summary-reuse");
	ChatSession chat;
	chat.id = "undated-summary";
	chat.messages = {Message{MessageRole::User, "Request"}};
	UAM_ASSERT(ChatRepository::SaveChat(temp.root, chat));
	const fs::path cache = AppPaths::UamChatSummaryFilePath(temp.root, chat.id);
	const std::string saved = uam::io::ReadTextFile(cache);
	const std::vector<ChatSession> summaries = ChatRepository::LoadLocalChatSummaries(temp.root);
	UAM_ASSERT_EQ(summaries.size(), std::size_t{1});
	// A rejected cache is rewritten from the primary on every catalogue load.
	UAM_ASSERT_EQ(uam::io::ReadTextFile(cache), saved);
	const std::optional<ChatSession> full = ChatRepository::LoadLocalChat(temp.root, chat.id, true);
	UAM_ASSERT(full.has_value());
	UAM_ASSERT_EQ(summaries.front().persisted_messages_digest, full->persisted_messages_digest);
}

UAM_TEST(AtomicCacheWritesPreserveFaultSafetyAndDurableDefaults)
{
	TempDir temp("uam-atomic-cache-safety");
	const fs::path cache = temp.root / "cache.json";
	bool synced = false;
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(cache, "old", [&](uam::io::AtomicWriteStage stage)
	{
		if (stage == uam::io::AtomicWriteStage::AfterFileSync) synced = true;
		return true;
	}).success);
	UAM_ASSERT(synced);
	for (const uam::io::AtomicWriteStage fault : {uam::io::AtomicWriteStage::DuringWrite, uam::io::AtomicWriteStage::BeforeReplace})
	{
		const uam::io::AtomicWriteResult interrupted = uam::io::AtomicWriteFileDetailed(cache, "partial replacement", [&](uam::io::AtomicWriteStage stage)
		{
			return stage != fault;
		}, false, false);
		UAM_ASSERT(!interrupted.success);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(cache), std::string("old"));
	}
	synced = false;
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(cache, "new", [&](uam::io::AtomicWriteStage stage)
	{
		if (stage == uam::io::AtomicWriteStage::AfterFileSync) synced = true;
		return true;
	}, false, false).success);
	UAM_ASSERT(!synced);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(cache), std::string("new"));
	UAM_ASSERT(uam::io::WriteCacheFile(cache, "complete"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(cache), std::string("complete"));
	UAM_ASSERT(!uam::io::WriteCacheFile(temp.root, "invalid destination"));
#if !defined(_WIN32)
	const fs::path link = temp.root / "linked-cache.json";
	fs::create_symlink(cache, link);
	UAM_ASSERT(!uam::io::WriteCacheFile(link, "invalid link write"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(cache), std::string("complete"));
#endif
}

UAM_TEST(PerformanceSettingsSaveResponse)
{
	TempDir temp("uam-performance-settings-save");
	AppSettings settings;
	settings.git_enabled = false;
	settings.svn_enabled = false;
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	RequireBudget("settings durable save response", started, kInteractionBudget);
	AppSettings restored;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", restored).loaded);
	UAM_ASSERT(!restored.git_enabled && !restored.svn_enabled);
}

UAM_TEST(PerformanceSettingsLoadResponse)
{
	TempDir temp("uam-performance-settings-load");
	AppSettings settings;
	settings.git_enabled = false;
	settings.svn_enabled = true;
	UAM_ASSERT(SettingsStore::Save(temp.root / "settings.txt", settings));
	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	AppSettings restored;
	UAM_ASSERT(SettingsStore::Load(temp.root / "settings.txt", restored).loaded);
	UAM_ASSERT(!restored.git_enabled && restored.svn_enabled);
	RequireBudget("settings load response", started, kInteractionBudget);
}

namespace
{
	// The streaming fixture's UI-thread cost (ms of push work per simulated second) is printed, not gated:
	// on the shared, heavily loaded build host the same binary measured 230-446 ms/s between runs, so a
	// wall-clock limit only measured host load. Its deterministic push/rebuild counts are the regression gate
	// (they fail without the throttle fixes), and CustomPngDataUrlIsReusedUntilTheIconFileChanges guards the icon cache.
	// The structural slice comparison is not gated; a revert would show only in the printed figure.

	std::string FixturePng(std::size_t size)
	{
		std::string bytes("\x89PNG\r\n\x1a\n", 8);
		bytes += std::string("\0\0\0\rIHDR", 8);
		bytes += std::string("\0\0\1\0\0\0\1\0", 8); // 256 x 256
		bytes.resize(size, '\x5a');
		return bytes;
	}

	Message StreamingTurn(std::size_t tool_count, std::size_t tool_bytes)
	{
		Message message{MessageRole::Assistant, "Working on it"};
		message.created_at = "2026-10-25T10:00:00Z";
		for (std::size_t index = 0; index < tool_count; ++index)
		{
			ToolCall tool;
			tool.id = "tool-" + std::to_string(index);
			tool.name = "Read";
			tool.kind = "read";
			tool.status = "completed";
			tool.args_json = "{\"path\":\"src/file_" + std::to_string(index) + ".cpp\"}";
			tool.result_text = std::string(tool_bytes, static_cast<char>('a' + index % 26));
			message.tool_calls.push_back(std::move(tool));
		}
		return message;
	}

	std::unique_ptr<uam::AcpSessionState> StreamingSession(const ChatSession& chat, std::size_t tool_count, std::size_t tool_bytes)
	{
		std::unique_ptr<uam::AcpSessionState> session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = chat.id;
		session->provider_id = chat.provider_id;
		session->session_id = chat.id + "-native";
		session->running = true;
		session->processing = true;
		session->lifecycle_state = "processing";
		for (std::size_t index = 0; index < tool_count; ++index)
		{
			uam::AcpToolCallState tool;
			tool.id = "tool-" + std::to_string(index);
			tool.title = "Read src/file_" + std::to_string(index) + ".cpp";
			tool.kind = "read";
			tool.status = "completed";
			tool.content = std::string(tool_bytes, static_cast<char>('a' + index % 26));
			session->tool_calls.push_back(tool);
			session->turn_events.push_back({"assistant_text", "Reading file " + std::to_string(index) + ". "});
			session->turn_events.push_back({"tool_call", "", tool.id});
		}
		session->turn_events.push_back({"assistant_text", "Summarising"});
		return session;
	}

	/// 63 chats, PNG folder/chat icons, one selected streaming chat with 30 x 50 KB tools, two background streaming chats.
	void BuildStreamingPushFixture(uam::AppState& app, const fs::path& root)
	{
		app.data_root = root;
		fs::create_directories(root / "icons");
		std::vector<CustomIcon> icons;
		for (int index = 0; index < 8; ++index)
		{
			const CustomIcon icon{"png", "00000000-0000-4000-8000-00000000000" + std::to_string(index) + ".png"};
			UAM_ASSERT(uam::icons::IsValid(icon));
			UAM_ASSERT(uam::io::WriteBinaryFile(root / "icons" / icon.value, FixturePng(100 * 1024 + index * 20 * 1024)));
			icons.push_back(icon);
			ChatFolder folder;
			folder.id = "folder-" + std::to_string(index);
			folder.title = folder.id;
			folder.directory = (root / folder.id).generic_string();
			folder.custom_icon = icon;
			app.folders.push_back(std::move(folder));
		}
		for (int index = 0; index < 63; ++index)
		{
			ChatSession chat;
			chat.id = "push-chat-" + std::to_string(index);
			chat.title = chat.id;
			chat.provider_id = "claude-cli";
			chat.folder_id = "folder-" + std::to_string(index % 8);
			chat.custom_icon = icons[index % icons.size()];
			chat.updated_at = "2026-10-25T10:00:00Z";
			if (index < 3)
			{
				const std::size_t history = index == 0 ? 120 : 200;
				for (std::size_t message = 0; message < history; ++message)
					chat.messages.push_back(Message{message % 2 == 0 ? MessageRole::User : MessageRole::Assistant,
					    "History " + std::to_string(message) + ": " + std::string(2048, 'h')});
				chat.messages.push_back(StreamingTurn(index == 0 ? 30 : 5, 50 * 1024));
				app.acp_sessions.push_back(StreamingSession(chat, index == 0 ? 30 : 5, 50 * 1024));
			}
			else
			{
				chat.messages_loaded = false;
				chat.persisted_message_count = 80;
				chat.persisted_messages_digest = "persisted-" + std::to_string(index);
			}
			app.chats.push_back(std::move(chat));
		}
		app.selected_chat_index = 0;
	}

	void AppendStreamToken(uam::AppState& app, int token)
	{
		for (std::size_t index = 0; index < 3; ++index)
		{
			const std::string text = " token-" + std::to_string(token);
			app.chats[index].messages.back().content += text;
			app.acp_sessions[index]->turn_events.back().text += text;
		}
	}

	double Median(std::vector<double> values)
	{
		if (values.empty()) return 0.0;
		std::sort(values.begin(), values.end());
		const std::size_t middle = values.size() / 2;
		return values.size() % 2 == 0 ? (values[middle - 1] + values[middle]) / 2.0 : values[middle];
	}
}

namespace
{
	std::chrono::steady_clock::time_point g_fake_push_now;

	/// <summary>Steps the push throttle clock by hand and restores the real clock even when an assertion throws.</summary>
	struct FakeStatePushClock
	{
		// Starts at real time so recorded push times stay plausible for later tests.
		FakeStatePushClock() { g_fake_push_now = std::chrono::steady_clock::now(); uam::SetStatePushClockForTests([] { return g_fake_push_now; }); }
		~FakeStatePushClock() { uam::SetStatePushClockForTests(nullptr); }
		void Advance(std::chrono::milliseconds by) { g_fake_push_now += by; }
	};
}

UAM_TEST(PerformanceStreamingStatePushTick)
{
	const WithoutStateCacheVerification unverified;
	TempDir temp("uam-performance-streaming-push");
	uam::AppState app;
	BuildStreamingPushFixture(app, temp.root);

	std::vector<double> fingerprints;
	for (int iteration = 0; iteration < 11; ++iteration)
	{
		const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		const nlohmann::json fingerprint = uam::StateSerializer::SerializeFingerprint(app, true);
		fingerprints.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
		UAM_ASSERT_EQ(fingerprint["chats"].size(), std::size_t{63});
	}

	// Mirrors Application::PollTick: tokens land on every other 16 ms tick; quiet ticks only flush deferred pushes.
	// Throttle decisions use a stepped clock so counts are deterministic; push work is timed with the real clock.
	// The one-second window runs three times; the cheapest run is reported as the least load-affected figure.
	FakeStatePushClock clock;
	constexpr int kTicks = 62;
	constexpr std::chrono::milliseconds kTick{16};
	const double window_seconds = std::chrono::duration<double>(kTicks * kTick).count();
	double per_second = 0.0;
	std::vector<double> calls;
	std::vector<double> rebuilds;
	int pushes = 0;
	for (int run = 0; run < 3; ++run)
	{
		uam::PushStateUpdate(nullptr, app);
		std::vector<double> run_calls;
		std::vector<double> run_rebuilds;
		int run_pushes = 0;
		for (int tick = 0; tick < kTicks; ++tick)
		{
			const bool streamed = tick % 2 == 0;
			if (streamed) AppendStreamToken(app, run * kTicks + tick);
			if (streamed || uam::DeferredStatePushDue())
			{
				const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
				const std::size_t rebuilds_before = uam::RuntimeStateRebuildCountForTests();
				run_pushes += uam::PushRuntimeStateUpdateIfChanged(nullptr, app) ? 1 : 0;
				const double elapsed = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
				run_calls.push_back(elapsed);
				if (uam::RuntimeStateRebuildCountForTests() != rebuilds_before) run_rebuilds.push_back(elapsed);
			}
			clock.Advance(kTick);
		}

		// The three streaming chats share one 100 ms window: pushes land on ticks 0, 7, 14 ... 56 (every 112 ms),
		// so 9 pushes; calls are the 31 streamed ticks plus the quiet ticks 7, 21, 35 and 49 that are due.
		// Only the 9 due calls rebuild the fingerprint; before the runtime rebuild window all 35 rebuilt.
		// Without the background-chat throttle pushes rise to ~31; rebuilding every deferred quiet tick gives ~58.
		UAM_ASSERT_EQ(run_pushes, 9);
		UAM_ASSERT_EQ(run_calls.size(), std::size_t{35});
		UAM_ASSERT_EQ(run_rebuilds.size(), std::size_t{9});

		// Final streamed state must reach the frontend: flush deferred work, then nothing may remain unsent.
		for (int tick = 0; tick < 20 && uam::HasDeferredStatePush(); ++tick)
		{
			clock.Advance(kTick);
			if (uam::DeferredStatePushDue()) uam::PushRuntimeStateUpdateIfChanged(nullptr, app);
		}
		UAM_ASSERT(!uam::HasDeferredStatePush());
		clock.Advance(std::chrono::milliseconds(120));
		UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));

		const double run_per_second = std::accumulate(run_calls.begin(), run_calls.end(), 0.0) / window_seconds;
		if (run == 0 || run_per_second < per_second)
		{
			per_second = run_per_second;
			calls = std::move(run_calls);
			rebuilds = std::move(run_rebuilds);
			pushes = run_pushes;
		}
	}

	std::cout << "[TIMING] streaming push fixture: fingerprint p50=" << Median(fingerprints) << " ms; ticks=62 calls="
	          << calls.size() << " rebuilds=" << rebuilds.size() << " pushes=" << pushes << " per-rebuild p50=" << Median(rebuilds)
	          << " ms; UI-thread push cost="
	          << per_second << " ms/s, cheapest of 3 windows\n";
}


UAM_TEST(RuntimeStatePushBypassesRebuildWindowForPendingRequestsAndCliLaunches)
{
	FakeStatePushClock clock;
	uam::AppState app;
	ChatSession chat;
	chat.id = "urgent-poll";
	app.chats.push_back(chat);
	app.selected_chat_index = 0;
	auto session = std::make_unique<uam::AcpSessionState>();
	session->chat_id = chat.id;
	session->running = true;
	uam::AcpSessionState* acp = session.get();
	app.acp_sessions.push_back(std::move(session));
	uam::PushStateUpdate(nullptr, app);

	// Open a rebuild window with an ordinary change, then make a non-urgent change inside it: deferred.
	app.chats.front().title = "first";
	UAM_ASSERT(uam::PushRuntimeStateUpdateIfChanged(nullptr, app));
	clock.Advance(std::chrono::milliseconds(16));
	app.chats.front().title = "second";
	UAM_ASSERT(!uam::PushRuntimeStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(uam::HasDeferredStatePush());

	// A new pending permission inside the same window is pushed on this tick.
	clock.Advance(std::chrono::milliseconds(16));
	acp->pending_permission.request_id_json = "41";
	UAM_ASSERT(uam::PushRuntimeStateUpdateIfChanged(nullptr, app));

	// A new CLI launch inside the next window is pushed on this tick too.
	clock.Advance(std::chrono::milliseconds(16));
	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->terminal_id = "term-urgent";
	terminal->frontend_chat_id = chat.id;
	terminal->running = true;
	terminal->startup_time_s = 1.0;
	app.cli_terminals.push_back(std::move(terminal));
	UAM_ASSERT(uam::PushRuntimeStateUpdateIfChanged(nullptr, app));

	// Caller-flagged urgent slices (settings, catalogs, folders) also rebuild inside the window.
	clock.Advance(std::chrono::milliseconds(16));
	const std::size_t rebuilds = uam::RuntimeStateRebuildCountForTests();
	uam::PushRuntimeStateUpdateIfChanged(nullptr, app, true);
	UAM_ASSERT_EQ(uam::RuntimeStateRebuildCountForTests(), rebuilds + 1);
}

namespace
{
	/// <summary>Follows PollTick's delay from an idle 1000 ms tick: sleeps the capped delay, then ticks. Returns the wake-ups used.</summary>
	int WakeUpsUntilDeferredPushPublishes(FakeStatePushClock& clock, uam::AppState& app)
	{
		int wake_ups = 0;
		bool published = false;
		while (!published && wake_ups < 20)
		{
			clock.Advance(std::chrono::milliseconds(uam::CapPollDelayForDeferredStatePush(1000)));
			++wake_ups;
			if (uam::DeferredStatePushDue()) published = uam::PushRuntimeStateUpdateIfChanged(nullptr, app);
		}
		return wake_ups;
	}
}

UAM_TEST(DeferredStatePushThatComesDueInsideARebuildWindowDoesNotBusyPoll)
{
	FakeStatePushClock clock;
	uam::AppState app;
	ChatSession chat;
	chat.id = "deferred-in-window";
	app.chats.push_back(chat);
	app.selected_chat_index = 0;
	uam::PushStateUpdate(nullptr, app);

	// t=0 publishes the summary, so its next publish is due at t=100.
	app.chats.front().title = "first";
	UAM_ASSERT(uam::PushRuntimeStateUpdateIfChanged(nullptr, app));
	// t=30: an urgent rebuild restarts the rebuild window (until t=130) and defers the summary to t=100.
	clock.Advance(std::chrono::milliseconds(30));
	app.chats.front().title = "second";
	UAM_ASSERT(!uam::PushRuntimeStateUpdateIfChanged(nullptr, app, true));
	UAM_ASSERT_EQ(uam::MillisecondsUntilDeferredStatePushDue(), 70);
	// t=100: the tick cannot rebuild yet; the scheduler must sleep to the window's end instead of polling every 1 ms.
	clock.Advance(std::chrono::milliseconds(70));
	UAM_ASSERT(uam::DeferredStatePushDue());
	UAM_ASSERT(!uam::PushRuntimeStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(!uam::DeferredStatePushDue());
	UAM_ASSERT_EQ(uam::CapPollDelayForDeferredStatePush(1000), 30);
	UAM_ASSERT_EQ(uam::CapPollDelayForDeferredStatePush(16), 16);
	UAM_ASSERT_EQ(WakeUpsUntilDeferredPushPublishes(clock, app), 1);
	UAM_ASSERT(!uam::HasDeferredStatePush());
	UAM_ASSERT_EQ(uam::CapPollDelayForDeferredStatePush(1000), 1000);
	// PollTick needs CEF to run, so this checks that every schedule (each tick and a bridge action's reschedule) goes through the capped delay.
	const std::string application = ReadFile(fs::path(__FILE__).parent_path().parent_path() / "src/app/application.cpp");
	UAM_ASSERT(application.find("return uam::CapPollDelayForDeferredStatePush(delay_ms);") != std::string::npos);
	UAM_ASSERT(application.find("ScheduleNextUpdate(NextPollDelay());") != std::string::npos);
	UAM_ASSERT(application.find("const int delay_ms = NextPollDelay();") != std::string::npos);

	// A bridge push's per-chat window can end inside a later rebuild window: bridge at t=0, rebuild at t=62, due at t=100,
	// rebuild window until t=162, so the summary publishes 162 ms after the previous publish.
	clock.Advance(std::chrono::milliseconds(200));
	app.chats.front().title = "bridge";
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	clock.Advance(std::chrono::milliseconds(62));
	app.chats.front().title = "streamed";
	UAM_ASSERT(!uam::PushRuntimeStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::MillisecondsUntilDeferredStatePushDue(), 38);
	clock.Advance(std::chrono::milliseconds(38));
	UAM_ASSERT(!uam::PushRuntimeStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::MillisecondsUntilDeferredStatePushDue(), 62);
	UAM_ASSERT_EQ(WakeUpsUntilDeferredPushPublishes(clock, app), 1);
}

UAM_TEST(StatePushThrottlesBackgroundSummariesAndFlushesOnlyWhenDue)
{
	FakeStatePushClock clock;
	uam::AppState app;
	for (const char* id : {"selected-chat", "background-chat"})
	{
		ChatSession chat;
		chat.id = id;
		chat.title = "Original";
		app.chats.push_back(std::move(chat));
	}
	app.selected_chat_index = 0;
	uam::PushStateUpdate(nullptr, app);
	app.chats[1].title = "First stream update";
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	clock.Advance(std::chrono::milliseconds(50));
	app.chats[1].title = "Second stream update";
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(uam::HasDeferredStatePush());
	// A quiet tick inside the window must not rebuild the fingerprint.
	UAM_ASSERT(!uam::DeferredStatePushDue());
	// The poll scheduler wakes exactly when the window ends.
	UAM_ASSERT_EQ(uam::MillisecondsUntilDeferredStatePushDue(), 50);
	clock.Advance(std::chrono::milliseconds(49));
	UAM_ASSERT(!uam::DeferredStatePushDue());
	UAM_ASSERT_EQ(uam::MillisecondsUntilDeferredStatePushDue(), 1);
	clock.Advance(std::chrono::milliseconds(1));
	UAM_ASSERT(uam::DeferredStatePushDue());
	UAM_ASSERT_EQ(uam::MillisecondsUntilDeferredStatePushDue(), 1);
	// The deferred final state is published once due; nothing is lost or repeated.
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(!uam::HasDeferredStatePush());
	UAM_ASSERT(!uam::DeferredStatePushDue());
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
}

UAM_TEST(CustomPngDataUrlIsReusedUntilTheIconFileChanges)
{
	TempDir temp("uam-custom-icon-cache");
	const CustomIcon icon{"png", "11111111-2222-4333-8444-555555555555.png"};
	const fs::path file = temp.root / "icons" / icon.value;
	fs::create_directories(file.parent_path());
	std::string first = FixturePng(4096);
	UAM_ASSERT(uam::io::WriteBinaryFile(file, first));
	const std::string original = uam::icons::PngDataUrl(temp.root, icon);
	UAM_ASSERT(original.starts_with("data:image/png;base64,"));
	const fs::file_time_type stamp = fs::last_write_time(file);
	// Same size and timestamp: served from the cache without rereading the file.
	std::string same_shape = first;
	same_shape.back() = 'q';
	UAM_ASSERT(uam::io::WriteBinaryFile(file, same_shape));
	fs::last_write_time(file, stamp);
	UAM_ASSERT_EQ(uam::icons::PngDataUrl(temp.root, icon), original);
	// A newer timestamp or different size re-encodes the replacement.
	fs::last_write_time(file, stamp + std::chrono::seconds(2));
	const std::string touched = uam::icons::PngDataUrl(temp.root, icon);
	UAM_ASSERT(touched != original);
	std::string encoded_replacement;
	UAM_ASSERT(uam::base64::Decode(touched.substr(std::string_view("data:image/png;base64,").size()), encoded_replacement));
	UAM_ASSERT_EQ(encoded_replacement, same_shape);
	UAM_ASSERT(uam::io::WriteBinaryFile(file, FixturePng(8192)));
	UAM_ASSERT(uam::icons::PngDataUrl(temp.root, icon).size() > touched.size());
	// Validation still runs before the cache: a removed asset yields no data URL.
	fs::remove(file);
	UAM_ASSERT(uam::icons::PngDataUrl(temp.root, icon).empty());
}

namespace
{
	/// <summary>Representative large catalog: six providers, 20 folders, idle unloaded chats and a few retained transcripts.</summary>
	void BuildLargeCatalogFixture(uam::AppState& app, const fs::path& root, int chat_count)
	{
		app.data_root = root;
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
		app.provider_model_catalog->Initialize(app.data_root);
		const std::vector<std::string> providers = {"claude-cli", "codex-cli", "gemini-cli", "opencode-cli", "copilot-cli", "antigravity-cli"};
		for (int index = 0; index < 20; ++index)
		{
			ChatFolder folder;
			folder.id = "folder-" + std::to_string(index);
			folder.title = folder.id;
			folder.directory = (root / folder.id).generic_string();
			app.folders.push_back(std::move(folder));
		}
		for (int index = 0; index < chat_count; ++index)
		{
			ChatSession chat;
			chat.id = "catalog-chat-" + std::to_string(index);
			chat.title = "Catalog chat " + std::to_string(index);
			chat.provider_id = providers[index % providers.size()];
			chat.model_id = index % 3 == 0 ? "" : "model-" + std::to_string(index % 5);
			chat.folder_id = "folder-" + std::to_string(index % 20);
			chat.created_at = "2026-10-01T10:00:00Z";
			chat.updated_at = "2026-10-25T10:00:00Z";
			chat.last_opened_at = "2026-10-25T10:00:00Z";
			if (index < 8)
			{
				for (int message = 0; message < 200; ++message)
					chat.messages.push_back(Message{message % 2 == 0 ? MessageRole::User : MessageRole::Assistant,
					    "Retained " + std::to_string(message) + ": " + std::string(1024, 'r')});
			}
			else
			{
				chat.messages_loaded = false;
				chat.persisted_message_count = 120;
				chat.persisted_messages_digest = "persisted-" + std::to_string(index);
			}
			app.chats.push_back(std::move(chat));
		}
		app.selected_chat_index = 0;
	}

	double Percentile95(std::vector<double> values)
	{
		std::sort(values.begin(), values.end());
		return values.empty() ? 0.0 : values[std::min(values.size() - 1, (values.size() * 95) / 100)];
	}
}

namespace
{
	std::string g_observed_state_patch;

	/// <summary>Captures built statePatch messages and stops observing even when an assertion throws.</summary>
	struct StatePatchObserver
	{
		StatePatchObserver() { uam::SetStatePatchObserverForTests([](const std::string& message) { g_observed_state_patch = message; }); }
		~StatePatchObserver() { uam::SetStatePatchObserverForTests(nullptr); }
	};

	struct SummaryMutation
	{
		std::string label;
		std::function<std::vector<std::size_t>()> mutate;
		std::function<void(const nlohmann::json& chat)> check = {};
	};
}

UAM_TEST(StatePushPublishesEverySummaryInputChange)
{
	// Poll ticks compare per-chat summary digests instead of summary JSON; each listed input a summary shows
	// must publish exactly the affected chats once, and an unchanged tick must publish nothing.
	FakeStatePushClock clock;
	StatePatchObserver observer;
	TempDir temp("uam-summary-digest-coverage");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, 40);
	for (ChatSession& entry : app.chats.EditAll()) entry.memory_level = uam::memory_levels::kStrict;
	// These two chats follow the global memory default, which a mutation below changes.
	app.chats[1].memory_level = uam::memory_levels::kDefault;
	app.chats[2].memory_level = uam::memory_levels::kDefault;
	uam::PushStateUpdate(nullptr, app);
	// The full update is the digest baseline, so an unchanged first tick publishes nothing.
	clock.Advance(std::chrono::milliseconds(200));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));

	const CustomIcon icon{"png", "00000000-0000-4000-8000-0000000000aa.png"};
	fs::create_directories(temp.root / "icons");
	UAM_ASSERT(uam::io::WriteBinaryFile(temp.root / "icons" / icon.value, FixturePng(4096)));
	const auto chat = [&app](std::size_t index) -> ChatSession& { return app.chats[index]; };
	const auto one = [](std::size_t index) { return std::vector<std::size_t>{index}; };
	const std::vector<SummaryMutation> mutations = {
	    {"title", [&] { chat(12).title = "Renamed"; return one(12); }},
	    {"folder", [&] { chat(13).folder_id = "folder-3"; return one(13); }},
	    {"pinned", [&] { chat(14).pinned = true; return one(14); }},
	    {"model", [&] { chat(15).model_id = "model-new"; return one(15); }},
	    {"provider", [&] { chat(16).provider_id = "gemini-cli"; return one(16); }},
	    {"updated at", [&] { chat(17).updated_at = "2026-10-26T10:00:00Z"; return one(17); }},
	    {"persisted digest", [&] { chat(18).persisted_messages_digest = "persisted-changed"; return one(18); }},
	    {"persisted count", [&] { chat(18).persisted_message_count = 121; return one(18); }},
	    {"approval mode", [&] { chat(19).approval_mode = "plan"; return one(19); }},
	    {"reasoning effort", [&] { chat(20).reasoning_effort = "high"; return one(20); }},
	    {"workspace", [&] { chat(21).workspace_directory = (temp.root / "elsewhere").generic_string(); return one(21); }},
	    {"memory level", [&] { chat(22).memory_level = "off"; return one(22); }},
	    {"pending branch", [&] { chat(23).pending_git_branch_name = "feature/x"; return one(23); }},
	    {"active goal", [&] { chat(24).active_goal_id = "goal-1"; return one(24); }},
	    {"goal", [&] { chat(24).goals.push_back({}); chat(24).goals.back().id = "goal-1"; return one(24); }},
	    {"goal progress", [&] { chat(24).goals.back().tokens_used = 42; return one(24); }},
	    {"stop reason", [&] { chat(25).last_stop_reason = "end_turn"; return one(25); }},
	    {"retained transcript append", [&] { chat(3).messages.push_back(Message{MessageRole::User, "new"}); return one(3); }},
	    {"retained transcript edit", [&] { chat(4).messages[10].content = "edited"; return one(4); }},
	    {"selected transcript append", [&] { chat(0).messages.push_back(Message{MessageRole::User, "next"}); return one(0); }},
	    {"discarded prompt", [&] { chat(5).messages[10].acp_prompt_discarded = true; return one(5); },
	        [](const nlohmann::json& summary) { UAM_ASSERT_EQ(summary["acpSession"]["unsentMessageIndices"], nlohmann::json::array({10})); }},
	    {"unseen update", [&] { chat(26).last_opened_at.clear(); chat(26).attention_revision.clear(); app.chats_with_unseen_updates.insert(chat(26).id); return one(26); }},
	    {"routing wait", [&] { app.execution_routing_waits[chat(27).id] = "host busy"; return one(27); }},
	    {"restored unresolved reservation", [&] { app.execution_routing_restored_unresolved_chat_ids.insert(chat(37).id); return one(37); },
	        [](const nlohmann::json& summary) { UAM_ASSERT(summary["routingUnresolvedReservation"].get<bool>()); }},
	    {"native session", [&] { app.resolved_native_sessions_by_chat_id[chat(28).id] = "native-28"; return one(28); }},
	    {"managed run", [&] { AgentRun run; run.id = "run-29"; run.root_chat_id = chat(29).id; run.status = "running"; app.agent_runs.push_back(run); return one(29); },
	        [](const nlohmann::json& summary)
	        {
	            // Catalog hydration rebuilds the summary; the scan's count must survive it.
	            UAM_ASSERT(summary["acpSession"].contains("modelCatalogId"));
	            UAM_ASSERT_EQ(summary["managedSubagentCount"].get<std::size_t>(), std::size_t{1});
	            UAM_ASSERT_EQ(summary["acpSession"]["backgroundTaskCount"].get<std::size_t>(), std::size_t{1});
	        }},
	    {"folder directory", [&] { app.folders[10].directory = (temp.root / "moved").generic_string(); return std::vector<std::size_t>{10, 30}; }},
	    {"computer use runtime", [&] { app.computer_use_by_chat_id[chat(32).id].state = "running"; return one(32); },
	        [](const nlohmann::json& summary) { UAM_ASSERT_EQ(summary["computerUse"]["state"], "running"); }},
	    {"cli terminal", [&]
	        {
	            auto terminal = std::make_unique<uam::CliTerminalState>();
	            terminal->terminal_id = "terminal-33";
	            terminal->frontend_chat_id = chat(33).id;
	            terminal->attached_chat_id = chat(33).id;
	            terminal->running = true;
	            terminal->lifecycle_state = uam::CliTerminalLifecycleState::Busy;
	            app.cli_terminals.push_back(std::move(terminal));
	            return one(33);
	        },
	        [](const nlohmann::json& summary) { UAM_ASSERT_EQ(summary["cliTerminal"]["terminalId"], "terminal-33"); UAM_ASSERT(summary["cliTerminal"]["running"].get<bool>()); }},
	    {"cli terminal stop", [&] { app.cli_terminals.clear(); return one(33); }},
	    {"queued prompt", [&] { chat(34).acp_queued_prompts.push_back({}); chat(34).acp_queued_prompts.back().text = "later"; return one(34); },
	        [](const nlohmann::json& summary) { UAM_ASSERT_EQ(summary["acpSession"]["queuedPrompts"].size(), std::size_t{1}); }},
	    {"direct prompt", [&] { chat(35).acp_queued_prompts.push_back({}); chat(35).acp_queued_prompts.back().text = "now"; chat(35).acp_queued_prompts.back().direct_admission = true; return one(35); }},
	    {"quota continuation", [&] { chat(36).claude_quota_continuation.state = "waiting"; return one(36); },
	        [](const nlohmann::json& summary) { UAM_ASSERT_EQ(summary["acpSession"]["lifecycleState"], "waiting_quota"); }},
	    {"catalog refresh", [&]
	        {
	            const nlohmann::json models = nlohmann::json::array({{{"id", "fixture/refreshed"}, {"name", "Refreshed"}}});
	            UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli", models, (temp.root / "folder-6").generic_string()));
	            return one(6);
	        },
	        [](const nlohmann::json& summary) { UAM_ASSERT_EQ(summary["acpSession"]["availableModels"].size(), std::size_t{1}); }},
	    {"global memory default", [&]
	        {
	            std::vector<bool> before;
	            for (const ChatSession& entry : app.chats) before.push_back(uam::memory_levels::IsEnabled(uam::memory_policy::Resolve(app.settings, entry)));
	            app.settings.memory_level_default = "off";
	            std::vector<std::size_t> changed;
	            for (std::size_t index = 0; index < app.chats.size(); ++index)
	                if (uam::memory_levels::IsEnabled(uam::memory_policy::Resolve(app.settings, app.chats[index])) != before[index]) changed.push_back(index);
	            UAM_ASSERT_EQ(changed, (std::vector<std::size_t>{1, 2}));
	            return changed;
	        }},
	    {"png icon", [&] { chat(38).custom_icon = icon; return one(38); },
	        [](const nlohmann::json& summary) { UAM_ASSERT(summary["customIcon"].value("dataUrl", "").starts_with("data:image/png;base64,")); }},
	    {"live session start", [&] { app.acp_sessions.push_back(StreamingSession(chat(31), 1, 16)); return one(31); }},
	    {"live turn text", [&] { app.acp_sessions.back()->turn_events.back().text += " more"; return one(31); }},
	    {"live session stop", [&] { app.acp_sessions.clear(); return one(31); }},
	};
	const auto digests = [&app]
	{
		std::vector<std::uint64_t> values;
		for (const uam::StateSerializer::ChatSummaryDigest& entry : uam::StateSerializer::SerializeChatFingerprintDigests(app))
			values.push_back(entry.digest);
		return values;
	};
	const auto publish = [&](const std::string& label) -> nlohmann::json
	{
		clock.Advance(std::chrono::milliseconds(200));
		if (!uam::PushStateUpdateIfChanged(nullptr, app)) throw TestFailure(label + " change did not publish");
		nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
		// Checks read a catalogue the patch carries (a changed one) on the chat, keeping its modelCatalogId.
		if (patch.contains("chats") && patch.contains("modelCatalogs"))
			for (nlohmann::json& summary : patch["chats"])
			{
				nlohmann::json& acp = summary["acpSession"];
				if (acp.contains("modelCatalogId") && patch["modelCatalogs"].contains(acp["modelCatalogId"].get<std::string>()))
					acp.update(patch["modelCatalogs"][acp["modelCatalogId"].get<std::string>()]);
			}
		clock.Advance(std::chrono::milliseconds(200));
		if (uam::PushStateUpdateIfChanged(nullptr, app)) throw TestFailure(label + " published again without a change");
		return patch;
	};
	for (const SummaryMutation& mutation : mutations)
	{
		const std::vector<std::uint64_t> before = digests();
		const std::vector<std::size_t> changed = mutation.mutate();
		const std::vector<std::uint64_t> after = digests();
		UAM_ASSERT_EQ(after.size(), before.size());
		for (std::size_t other = 0; other < after.size(); ++other)
		{
			// Exactly the affected chats' digests move; a digest that ignored the input would hide the change.
			if ((after[other] != before[other]) != (std::ranges::find(changed, other) != changed.end()))
				throw TestFailure(mutation.label + ": digest of chat " + std::to_string(other) + " did not track the change");
		}
		const nlohmann::json patch = publish(mutation.label);
		std::vector<std::string> expected_ids;
		for (const std::size_t index : changed) expected_ids.push_back(app.chats[index].id);
		std::vector<std::string> patched_ids;
		for (const nlohmann::json& summary : patch.value("chats", nlohmann::json::array())) patched_ids.push_back(summary.value("id", ""));
		std::ranges::sort(expected_ids);
		std::ranges::sort(patched_ids);
		if (patched_ids != expected_ids) throw TestFailure(mutation.label + ": patch carried " + std::to_string(patched_ids.size()) + " chats, expected " + std::to_string(expected_ids.size()));
		if (mutation.check)
			for (const nlohmann::json& summary : patch["chats"]) mutation.check(summary);
	}

	ChatSession added;
	added.id = "catalog-chat-added";
	added.title = added.id;
	added.provider_id = "codex-cli";
	added.messages_loaded = false;
	app.chats.push_back(added);
	nlohmann::json patch = publish("added chat");
	UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
	UAM_ASSERT_EQ(patch["chats"][0]["id"], added.id);
	app.chats.pop_back();
	patch = publish("removed chat");
	UAM_ASSERT(!patch.contains("chats"));
	UAM_ASSERT_EQ(patch["removedChatIds"], nlohmann::json::array({added.id}));
}

UAM_TEST(PerformanceLargeCatalogStateFingerprint)
{
	const WithoutStateCacheVerification unverified;
	for (const int chat_count : {1000, 5000})
	{
		TempDir temp("uam-performance-large-catalog");
		uam::AppState app;
		BuildLargeCatalogFixture(app, temp.root, chat_count);
		uam::PushStateUpdate(nullptr, app);
		std::vector<double> fingerprints;
		std::vector<double> ticks;
		for (int iteration = 0; iteration < 21; ++iteration)
		{
			std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
			const nlohmann::json fingerprint = uam::StateSerializer::SerializeFingerprint(app, true);
			const double fingerprint_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
			UAM_ASSERT_EQ(fingerprint["chats"].size(), static_cast<std::size_t>(chat_count));
			// The poll-tick path: fingerprint plus per-chat diff against the pushed baselines.
			started = std::chrono::steady_clock::now();
			UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
			const double tick_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
			if (iteration == 0) continue;
			fingerprints.push_back(fingerprint_ms);
			ticks.push_back(tick_ms);
		}
		std::cout << "[TIMING] large catalog " << chat_count << " chats: fingerprint p50=" << Median(fingerprints)
		          << " ms p95=" << Percentile95(fingerprints) << " ms; unchanged push tick p50=" << Median(ticks)
		          << " ms p95=" << Percentile95(ticks) << " ms\n";
		// The printed figures are the regression signal; the shared interaction budget only catches gross regressions.
		if (Median(ticks) > static_cast<double>(kInteractionBudget.count()))
			throw TestFailure(std::to_string(chat_count) + "-chat unchanged push tick p50 exceeded " + std::to_string(kInteractionBudget.count()) + " ms");
	}
}

namespace
{
	/// <summary>Shape of a long-lived install: mostly unloaded chats, PNG folder icons, live sessions, managed runs and retained transcripts.</summary>
	void BuildIdleInstallFixture(uam::AppState& app, const fs::path& root, int chat_count)
	{
		BuildLargeCatalogFixture(app, root, chat_count);
		fs::create_directories(root / "icons");
		nlohmann::json models = nlohmann::json::array();
		for (int index = 0; index < 256; ++index)
			models.push_back({{"id", "fixture/model-" + std::to_string(index)}, {"name", "Fixture model " + std::to_string(index)}});
		for (std::size_t index = 0; index < app.folders.size(); ++index)
		{
			const CustomIcon icon{"png", "00000000-0000-4000-8000-0000000000" + std::to_string(10 + index) + ".png"};
			UAM_ASSERT(uam::icons::IsValid(icon));
			UAM_ASSERT(uam::io::WriteBinaryFile(root / "icons" / icon.value, FixturePng(100 * 1024)));
			app.folders[index].custom_icon = icon;
			fs::create_directories(app.folders[index].directory);
			for (const char* provider : {"claude-cli", "codex-cli"})
				UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels(provider, models, app.folders[index].directory));
		}
		// Chats 1..3 stream in the background; chat 4 keeps a transcript of about 60 MB of tool output in memory.
		for (int index = 1; index <= 3; ++index)
		{
			app.chats[index].messages.push_back(StreamingTurn(5, 50 * 1024));
			app.acp_sessions.push_back(StreamingSession(app.chats[index], 5, 50 * 1024));
		}
		for (int message = 0; message < 40; ++message) app.chats[4].messages.push_back(StreamingTurn(30, 50 * 1024));
		for (int index = 0; index < 24; ++index)
		{
			AgentRun run;
			run.id = "run-" + std::to_string(index);
			run.root_chat_id = app.chats[20 + index % 6].id;
			run.status = index % 2 == 0 ? "running" : "completed";
			app.agent_runs.push_back(std::move(run));
		}
	}

	template <class Work>
	double MedianMs(int iterations, Work&& work)
	{
		std::vector<double> samples;
		for (int iteration = 0; iteration < iterations; ++iteration)
		{
			const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
			work();
			samples.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
		}
		return Median(samples);
	}
}

namespace
{
	/// <summary>Runs the path-probe memo on the stepped push clock and restores the real clock even when an assertion throws.</summary>
	struct FakePathProbeClock
	{
		FakePathProbeClock() { uam::paths::SetRecentPathProbeClockForTests([] { return g_fake_push_now; }); }
		~FakePathProbeClock() { uam::paths::SetRecentPathProbeClockForTests(nullptr); }
	};
}

// A drive that answers slowly, or not at all, must not hold up the window each time a remembered path expires.
UAM_TEST(RecentPathProbeRefreshesASlowDriveInTheBackground)
{
	using uam::paths::RecentPathProbe;
	constexpr auto kind = uam::paths::RecentPathProbeKind::CatalogWorkspace;
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	const std::string path = "slow-drive-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count());
	const std::string other = path + "-other";

	// Fast probes stay on the calling thread.
	const std::thread::id caller = std::this_thread::get_id();
	UAM_ASSERT_EQ(RecentPathProbe(kind, other, [] { return std::string("other-1"); }), std::string("other-1"));
	clock.Advance(std::chrono::seconds(10));
	UAM_ASSERT_EQ(RecentPathProbe(kind, other, [caller] { return std::string(std::this_thread::get_id() == caller ? "other-2" : "wrong thread"); }), std::string("other-2"));

	// The first answer for a path has to be waited for. It took 200 ms, so the drive is slow.
	UAM_ASSERT_EQ(RecentPathProbe(kind, path, [&clock] { clock.Advance(std::chrono::milliseconds(200)); return std::string("first"); }), std::string("first"));
	clock.Advance(std::chrono::seconds(10));

	// The drive stops answering: every path keeps its last answer, and one refresh per path is waiting.
	std::promise<void> answer;
	const std::shared_future<void> answered = answer.get_future().share();
	const auto refreshes = std::make_shared<std::atomic<int>>(0);
	const auto slow = [answered, refreshes](std::string value) { return [answered, refreshes, value] { ++*refreshes; (void)answered.wait_for(std::chrono::seconds(5)); return value; }; };
	for (int read = 0; read < 3; ++read)
	{
		UAM_ASSERT_EQ(RecentPathProbe(kind, path, slow("second")), std::string("first"));
		UAM_ASSERT_EQ(RecentPathProbe(kind, other, slow("other-3")), std::string("other-2"));
	}
	answer.set_value();
	const auto settled = [&] { return RecentPathProbe(kind, path, slow("late")) == "second" && RecentPathProbe(kind, other, slow("late")) == "other-3"; };
	for (int wait = 0; wait < 500 && !settled(); ++wait) std::this_thread::sleep_for(std::chrono::milliseconds(10));
	UAM_ASSERT(settled());
	UAM_ASSERT_EQ(refreshes->load(), 2);
	// The answers arrived between two pushes, so an idle app must look at its state once more to show them.
	UAM_ASSERT(uam::StateReconciliationDue());
}

// Guarded by assertions that fail without the change: the per-push path memo on both display readers (probe
// counts), and hashing no transcript on an unchanged push and only the changed one otherwise (hashed message counts).
// Not guarded here: hashing the catalogue token from the JSON tree instead of a dump, which only the printed
// timings show, and the 250 ms budget, which the code before these changes also met.
UAM_TEST(PerformanceIdleInstallPushTick)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	StatePatchObserver observer;
	for (const int chat_count : {500, 2000})
	{
		TempDir temp("uam-performance-idle-install");
		uam::AppState app;
		BuildIdleInstallFixture(app, temp.root, chat_count);
		// Expire every memo entry, then require each display reader to probe through the memo exactly once per path.
		// A reader that goes back to probing the disk directly leaves its own count where it was.
		using uam::paths::RecentPathProbeCount;
		using uam::paths::RecentPathProbeKind;
		const auto probes = [] { return RecentPathProbeCount(RecentPathProbeKind::CatalogWorkspace) + RecentPathProbeCount(RecentPathProbeKind::WorkspaceOwnership); };
		clock.Advance(std::chrono::seconds(10));
		std::size_t catalog_probes = RecentPathProbeCount(RecentPathProbeKind::CatalogWorkspace);
		(void)app.provider_model_catalog->GetCatalogSnapshot("claude-cli", app.folders[0].directory, "local");
		UAM_ASSERT_EQ(RecentPathProbeCount(RecentPathProbeKind::CatalogWorkspace).load(), catalog_probes + 1);
		(void)app.provider_model_catalog->GetCatalogSnapshot("codex-cli", app.folders[0].directory, "local");
		UAM_ASSERT_EQ(RecentPathProbeCount(RecentPathProbeKind::CatalogWorkspace).load(), catalog_probes + 1);
		clock.Advance(std::chrono::seconds(10));
		catalog_probes = RecentPathProbeCount(RecentPathProbeKind::CatalogWorkspace);
		UAM_ASSERT(!app.provider_model_catalog->GetCatalogScopes(true).empty());
		UAM_ASSERT(RecentPathProbeCount(RecentPathProbeKind::CatalogWorkspace).load() > catalog_probes);
		clock.Advance(std::chrono::seconds(10));
		const std::size_t ownership_probes = RecentPathProbeCount(RecentPathProbeKind::WorkspaceOwnership);
		uam::PushStateUpdate(nullptr, app);
		UAM_ASSERT(RecentPathProbeCount(RecentPathProbeKind::WorkspaceOwnership).load() - ownership_probes >= app.folders.size());
		UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));

		// Repeated pushes inside the memo window (the stepped clock does not move) must not probe again,
		// and must hash each loaded transcript once.
		const std::size_t probes_before = probes();
		std::size_t hashed_before = uam::StateSerializer::HashedTranscriptMessageCountForTests();
		const std::size_t trusted_before = uam::StateSerializer::TrustedCacheReadCount();
		for (int repeat = 0; repeat < 3; ++repeat) UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
		UAM_ASSERT_EQ(probes(), probes_before);
		// Unchanged transcripts are vouched for by their revision stamps: nothing is hashed, whatever their size.
		UAM_ASSERT_EQ(uam::StateSerializer::HashedTranscriptMessageCountForTests(), hashed_before);
		UAM_ASSERT(uam::StateSerializer::TrustedCacheReadCount() > trusted_before);
		// Let the check that started with the full state finish, so only this change is counted.
		for (clock.Advance(std::chrono::milliseconds(100)); uam::StateReconciliationDue(); clock.Advance(std::chrono::milliseconds(100)))
			UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
		clock.Advance(std::chrono::milliseconds(120));
		app.chats[4].messages.back().content += " first token";
		hashed_before = uam::StateSerializer::HashedTranscriptMessageCountForTests();
		UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
		// Only the message that grew is hashed, and once: the digest continues from the messages before it, and the chat's
		// summary build and catalog hydration reuse the new digest.
		UAM_ASSERT_EQ(uam::StateSerializer::HashedTranscriptMessageCountForTests() - hashed_before, std::size_t{1});

		// Trusting the stamps owes one check when the reconciliation interval ends, and only one. It takes a bounded number
		// of chats per push and goes on 100 ms later until every reused value was compared.
		UAM_ASSERT(!uam::StateReconciliationDue());
		clock.Advance(std::chrono::seconds(3));
		int checks = 0;
		for (; uam::StateReconciliationDue(); ++checks)
		{
			UAM_ASSERT(checks < 60);
			UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
			UAM_ASSERT(!uam::StateReconciliationDue());
			clock.Advance(std::chrono::milliseconds(100));
		}
		UAM_ASSERT(checks > chat_count / 256);
		clock.Advance(std::chrono::seconds(3));
		UAM_ASSERT(!uam::StateReconciliationDue());
		UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));

		const double slices = MedianMs(11, [&] { (void)uam::StateSerializer::SerializeFingerprint(app, true, false); });
		const double digests = MedianMs(11, [&] { (void)uam::StateSerializer::SerializeChatFingerprintDigests(app); });
		// (a) nothing changed.
		const double unchanged = MedianMs(21, [&] { UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app)); });
		// (b) one unloaded chat changed on every tick; each change must be published as exactly that chat.
		int revision = 0;
		const double one_changed = MedianMs(21, [&]
		{
			clock.Advance(std::chrono::milliseconds(120));
			app.chats[chat_count - 1].title = "Renamed " + std::to_string(++revision);
			g_observed_state_patch.clear();
			UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
			const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
			UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
			UAM_ASSERT_EQ(patch["chats"][0]["title"], app.chats[chat_count - 1].title);
		});
		// (c) the chat holding the very large loaded transcript changed (a streamed token on its last message).
		const double large_changed = MedianMs(21, [&]
		{
			clock.Advance(std::chrono::milliseconds(120));
			app.chats[4].messages.back().content += " token";
			g_observed_state_patch.clear();
			UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
			const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
			UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
			UAM_ASSERT_EQ(patch["chats"][0]["id"], app.chats[4].id);
		});
		UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
		std::cout << "[TIMING] idle install " << chat_count << " chats: slices=" << slices << " ms digests=" << digests
		          << " ms; push tick p50 unchanged=" << unchanged << " ms, one chat changed=" << one_changed
		          << " ms, large loaded chat changed=" << large_changed << " ms\n";
		// The printed figures are the regression signal; the shared interaction budget only catches gross regressions.
		if (std::max({unchanged, one_changed, large_changed}) > static_cast<double>(kInteractionBudget.count()))
			throw TestFailure(std::to_string(chat_count) + "-chat idle install push tick p50 exceeded " + std::to_string(kInteractionBudget.count()) + " ms");
	}
}

// Issue #947: what the model catalogues add to state pushes on a 2,000-chat install whose OpenCode catalogue is large
// (400 models in every folder): the full state, an unchanged tick, and steady-state patches for one stopped and one
// live OpenCode chat. The printed figures are the measurement; the budgets only catch gross regressions.
UAM_TEST(PerformanceStatePushModelCatalogueCost)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	StatePatchObserver observer;
	TempDir temp("uam-performance-catalogue-cost");
	uam::AppState app;
	BuildIdleInstallFixture(app, temp.root, 2000);
	nlohmann::json models = nlohmann::json::array();
	for (int index = 0; index < 400; ++index)
		models.push_back({{"id", "vendor-" + std::to_string(index % 40) + "/model-" + std::to_string(index)},
		    {"name", "Fixture model " + std::to_string(index)}, {"description", std::string(100, 'd')}});
	for (const ChatFolder& folder : app.folders)
		UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("opencode-cli", models, folder.directory));
	const std::size_t live = 3, stopped = 1995; // Both OpenCode; chat 3 has the fixture's third streaming session.
	UAM_ASSERT(app.chats[live].provider_id == "opencode-cli" && app.chats[stopped].provider_id == "opencode-cli");
	UAM_ASSERT(app.acp_sessions[2]->chat_id == app.chats[live].id);

	std::size_t full_bytes = 0;
	const double full_ms = MedianMs(5, [&] { full_bytes = uam::StateUpdateForTests(app).size(); });
	uam::PushStateUpdate(nullptr, app);
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	const double unchanged_ms = MedianMs(21, [&] { UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app)); });
	int revision = 0;
	const auto patch_bytes = [&](const std::function<void()>& change, std::size_t& bytes)
	{
		return MedianMs(21, [&]
		{
			clock.Advance(std::chrono::milliseconds(120));
			change();
			g_observed_state_patch.clear();
			UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
			bytes = g_observed_state_patch.size();
		});
	};
	std::size_t stopped_bytes = 0, live_bytes = 0;
	const double stopped_ms = patch_bytes([&] { app.chats[stopped].title = "Renamed " + std::to_string(++revision); }, stopped_bytes);
	const double live_ms = patch_bytes([&] { app.acp_sessions[2]->turn_events.back().text += " token"; }, live_bytes);
	// A stopped chat's patch must not carry its catalogue again.
	if (stopped_bytes >= models.dump().size()) throw TestFailure("a one-chat patch carried " + std::to_string(stopped_bytes) + " bytes, at least one catalogue");
	std::cout << "[SIZE] catalogue push 2000 chats: full state=" << full_bytes << " bytes, stopped chat patch=" << stopped_bytes
	          << " bytes, live chat patch=" << live_bytes << " bytes\n";
	std::cout << "[TIMING] catalogue push 2000 chats: full state=" << full_ms << " ms, unchanged tick p50=" << unchanged_ms
	          << " ms, stopped chat patch p50=" << stopped_ms << " ms, live chat patch p50=" << live_ms << " ms\n";
	if (full_ms > static_cast<double>(kStartupBudget.count())) throw TestFailure("2000-chat full state exceeded " + std::to_string(kStartupBudget.count()) + " ms");
	if (std::max({unchanged_ms, stopped_ms, live_ms}) > static_cast<double>(kInteractionBudget.count()))
		throw TestFailure("2000-chat catalogue push tick p50 exceeded " + std::to_string(kInteractionBudget.count()) + " ms");
}

namespace
{
	/// <summary>
	/// The performance suite's synthetic data root, as `scripts/perf_suite.py fixture` writes it (keep the two in step):
	/// chat_count chats across 20 workspace folders and six providers, twelve messages each and one long_messages-message
	/// chat, with every provider turned off on this computer. No private content.
	/// </summary>
	void WritePerformanceSuiteFixture(const fs::path& root, int chat_count, int long_messages)
	{
		const fs::path chats = AppPaths::UamChatsRootPath(root);
		fs::create_directories(chats);
		const std::array<const char*, 6> providers{"claude-cli", "codex-cli", "gemini-cli", "opencode-cli", "copilot-cli", "antigravity-cli"};
		std::string folders = "folders_format_version=1\n\n";
		for (int index = 0; index < 20; ++index)
		{
			const fs::path workspace = root / "workspaces" / ("folder-" + std::to_string(index));
			fs::create_directories(workspace);
			folders += "[folder]\nid=perf-folder-" + std::to_string(index) + "\ntitle=Workspace " + std::to_string(index) +
			    "\ndirectory=" + workspace.generic_string() + "\ncollapsed=0\nexecution_host_id=local\n\n";
		}
		UAM_ASSERT(uam::io::WriteTextFile(root / "folders.txt", folders + "folders_complete=1\n"));
		nlohmann::json availability = nlohmann::json::array();
		for (const char* provider : providers) availability.push_back({{"providerId", provider}, {"executionHostId", "local"}, {"enabled", false}});
		UAM_ASSERT(uam::io::WriteTextFile(root / "settings.txt", "provider_availability=" + availability.dump() + "\n"));
		std::string body;
		for (int repeat = 0; repeat < 8; ++repeat) body += "Synthetic transcript text for the performance fixture. ";
		for (int index = 0; index < chat_count; ++index)
		{
			char id[32];
			std::snprintf(id, sizeof(id), "perf-chat-%04d", index);
			char updated[32];
			std::snprintf(updated, sizeof(updated), "2026-10-%02d 10:00:00", 1 + index % 28);
			nlohmann::json messages = nlohmann::json::array();
			for (int message = 0; message < (index == 0 ? long_messages : 12); ++message)
				messages.push_back({{"role", message % 2 == 0 ? "user" : "assistant"}, {"content", "Message " + std::to_string(message) + ": " + body}});
			const nlohmann::json chat{{"id", id}, {"title", "Fixture chat " + std::to_string(index)}, {"provider_id", providers[index % providers.size()]},
			    {"folder_id", "perf-folder-" + std::to_string(index % 20)}, {"created_at", "2026-10-01 10:00:00"}, {"updated_at", updated},
			    {"messages", std::move(messages)}};
			UAM_ASSERT(uam::io::WriteTextFile(chats / (std::string(id) + ".json"), chat.dump()));
		}
	}

	/// <summary>
	/// Loads a data root through the calls desktop startup uses for what a state reply reads: settings, folders, the model
	/// catalogue service, the chat summaries and the selection. Startup work that adds nothing to this fixture's reply
	/// (shell actions, resource collections, native import, workspace ownership migration) is left out.
	/// </summary>
	void LoadStartupState(uam::AppState& app, const fs::path& root)
	{
		app.data_root = root;
		UAM_ASSERT(PersistenceCoordinator().LoadSettings(app));
		app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
		app.folders = ChatFolderStore::Load(root);
		app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
		app.provider_model_catalog->Initialize(root, app.provider_profiles, app.settings.provider_extra_flags);
		app.provider_model_catalog->SetExecutionHostContext(app.settings.execution_hosts);
		ChatHistorySyncService().LoadSidebarChats(app);
		ChatDomainService().SelectRememberedOrFirstChat(app);
	}

	/// <summary>Times of the parts of one desktop summary pull, in milliseconds, and the push baseline a first load keeps.</summary>
	struct PullTimes
	{
		double serialize = 0.0;
		double baseline = 0.0;
		double release = 0.0;
		std::unordered_map<std::string, nlohmann::json> baseline_summaries;
		std::unordered_map<std::string, std::uint64_t> baseline_digests;
	};

	/// <summary>
	/// The native work of a desktop summary pull, as UamQueryHandler::HandleGetInitialState does it for Refresh, a page
	/// reload, a resync and the initial load: one exact pass that serializes and dumps the full state, then frees what
	/// it keeps of the reply tree on the same thread. With seed_baseline, the first load also seeds the push baseline
	/// as cef_push's ResetPatchBaselines does: it keeps every chat summary, without the wait counter, rather than freeing
	/// it, and digests every chat again (SerializeChatFingerprintDigests). Production also keeps the other, small slices;
	/// here they are freed with the rest of the reply. The kept baseline is freed by the caller, outside the timings.
	/// </summary>
	std::string DesktopSummaryPull(const uam::AppState& app, bool seed_baseline, PullTimes* times = nullptr)
	{
		PullTimes local;
		PullTimes& out = times != nullptr ? *times : local;
		const auto elapsed = [](std::chrono::steady_clock::time_point since) { return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - since).count(); };
		const uam::StateSerializer::ScopedStampedCacheMode exact(uam::StateSerializer::StampedCacheMode::Exact);
		const uam::StateSerializer::StablePass stable_pass;
		uam::StateSerializer::CaptureCatalogInputs(app);
		std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		std::optional<nlohmann::json> state = uam::StateSerializer::Serialize(app, true);
		std::string body = state->dump();
		out.serialize = elapsed(started);
		if (seed_baseline)
		{
			started = std::chrono::steady_clock::now();
			for (nlohmann::json& chat : (*state)["chats"])
			{
				if (const nlohmann::json::iterator acp = chat.find("acpSession"); acp != chat.end() && acp->is_object()) acp->erase("waitSeconds");
				const std::string chat_id = chat.value("id", "");
				out.baseline_summaries[chat_id] = std::move(chat);
			}
			for (const uam::StateSerializer::ChatSummaryDigest& entry : uam::StateSerializer::SerializeChatFingerprintDigests(app))
				out.baseline_digests[entry.chat->id] = entry.digest;
			out.baseline = elapsed(started);
			UAM_ASSERT_EQ(out.baseline_digests.size(), out.baseline_summaries.size());
		}
		started = std::chrono::steady_clock::now();
		state.reset();
		out.release = elapsed(started);
		return body;
	}
}

// Issue #356: the Refresh and initial-load path. Every desktop summary pull (Refresh, a page reload, a resync after a lost
// patch and the first load) serializes the whole state in one exact pass, without the revision stamps pushes trust, and
// the first load also scans every chat again to seed the push baseline. Measured on the performance suite's synthetic
// 2,000-chat data root, loaded as startup loads it, with its 2,000-message chat open. The printed p50/p95 figures are
// the measurement; the assertions are the regression check for work that must not grow with the chat count: a pull
// builds the catalogue slice once, hashes the open chat's history at most once and no transcript on a repeated pull,
// and resolves each workspace path through the path-probe memo once per kind.
UAM_TEST(PerformanceRefreshFullStateFingerprint)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	TempDir temp("uam-performance-refresh-fingerprint");
	constexpr int kChats = 2000;
	WritePerformanceSuiteFixture(temp.root, kChats, 2000);
	uam::AppState app;
	LoadStartupState(app, temp.root);
	UAM_ASSERT_EQ(app.chats.size(), static_cast<std::size_t>(kChats));
	UAM_ASSERT_EQ(app.folders.size(), std::size_t{20});
	UAM_ASSERT(std::ranges::none_of(app.chats, [](const ChatSession& chat) { return chat.messages_loaded; }));
	// A Refresh usually comes with a chat open: open the 2,000-message chat, as selecting it and reading its history does.
	const int long_chat = ChatDomainService().FindChatIndexById(app, "perf-chat-0000");
	UAM_ASSERT(long_chat >= 0);
	std::optional<ChatSession> opened = ChatRepository::LoadLocalChat(temp.root, "perf-chat-0000", true);
	UAM_ASSERT(opened.has_value() && opened->messages_loaded);
	UAM_ASSERT_EQ(opened->messages.size(), std::size_t{2000});
	app.chats[static_cast<std::size_t>(long_chat)] = std::move(*opened);
	ChatDomainService().SetSelectedChatIndexOrNearest(app, long_chat);
	UAM_ASSERT_EQ(ChatDomainService().SelectedChatId(app), std::string("perf-chat-0000"));

	// Correctness of the reply this measures: every chat, each referencing a catalogue the reply carries, and the same
	// bytes on a repeated pull of unchanged state. The first pull hashes the open chat's history once.
	std::size_t hashed_before = uam::StateSerializer::HashedTranscriptMessageCountForTests();
	const std::string first = DesktopSummaryPull(app, false);
	UAM_ASSERT_EQ(uam::StateSerializer::HashedTranscriptMessageCountForTests() - hashed_before, std::size_t{2000});
	const nlohmann::json reply = nlohmann::json::parse(first);
	UAM_ASSERT_EQ(reply["chats"].size(), static_cast<std::size_t>(kChats));
	for (const nlohmann::json& chat : reply["chats"])
		UAM_ASSERT(reply["modelCatalogs"].contains(chat["acpSession"]["modelCatalogId"].get<std::string>()));
	UAM_ASSERT_EQ(DesktopSummaryPull(app, false), first);

	// The regression check: per-reply work that must not grow with the chat count. Expire every path-probe memo first,
	// so the counts include the disk probes a cold pull pays.
	using uam::paths::RecentPathProbeCount;
	using uam::paths::RecentPathProbeKind;
	const auto probes = [] { return RecentPathProbeCount(RecentPathProbeKind::CatalogWorkspace) + RecentPathProbeCount(RecentPathProbeKind::WorkspaceOwnership); };
	clock.Advance(std::chrono::seconds(10));
	const std::size_t probes_before = probes();
	const std::size_t slices_before = uam::StateSerializer::CatalogSliceBuildCountForTests();
	hashed_before = uam::StateSerializer::HashedTranscriptMessageCountForTests();
	(void)DesktopSummaryPull(app, true);
	UAM_ASSERT_EQ(uam::StateSerializer::CatalogSliceBuildCountForTests() - slices_before, std::size_t{1});
	// Later pulls reuse the open chat's history digest (its cached prefix hashes) and hash no transcript, in the reply
	// or in the baseline seed; unopened chats carry their saved digest.
	UAM_ASSERT_EQ(uam::StateSerializer::HashedTranscriptMessageCountForTests() - hashed_before, std::size_t{0});
	const std::size_t cold_probes = probes() - probes_before;
	std::cout << "[COUNT] refresh full state " << kChats << " chats: path probes on a cold pull=" << cold_probes << " for " << app.folders.size() << " folders\n";
	// The memo counts its misses: a cold pull misses once per folder workspace and kind (catalogue scope and ownership).
	// Fewer means a reader that probes the disk without the memo; more means memo keys that differ per chat or scope.
	if (cold_probes != 2 * app.folders.size())
		throw TestFailure("a cold " + std::to_string(kChats) + "-chat pull made " + std::to_string(cold_probes) + " memo path probes for " +
		    std::to_string(app.folders.size()) + " folders; expected one per folder and kind");

	std::vector<double> refreshes, initial_loads, serializes, baselines, releases, refresh_releases;
	std::size_t bytes = 0;
	for (int iteration = 0; iteration < 21; ++iteration)
	{
		// Each sample is a cold pull: the path-probe memo has expired, as it has for a Refresh a few seconds after the last push.
		clock.Advance(std::chrono::seconds(10));
		PullTimes parts;
		std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
		bytes = DesktopSummaryPull(app, true, &parts).size();
		initial_loads.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
		serializes.push_back(parts.serialize);
		baselines.push_back(parts.baseline);
		releases.push_back(parts.release);
		clock.Advance(std::chrono::seconds(10));
		PullTimes refresh_parts;
		started = std::chrono::steady_clock::now();
		(void)DesktopSummaryPull(app, false, &refresh_parts);
		refresh_releases.push_back(refresh_parts.release);
		refreshes.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
	}
	std::cout << "[SIZE] refresh full state " << kChats << " chats: reply=" << bytes << " bytes\n";
	std::cout << "[TIMING] refresh full state " << kChats << " chats: refresh p50=" << Median(refreshes) << " ms p95=" << Percentile95(refreshes)
	          << " ms; initial load p50=" << Median(initial_loads) << " ms p95=" << Percentile95(initial_loads)
	          << " ms (serialize and dump p50=" << Median(serializes) << " ms, baseline seed p50=" << Median(baselines)
	          << " ms, freeing the rest of the reply p50=" << Median(releases) << " ms; a Refresh frees its whole reply tree in p50="
	          << Median(refresh_releases) << " ms); samples=21\n";
	// The printed figures are the regression signal; the budget only catches gross regressions, such as the 0.5-1.1 s
	// the issue reported for 643 chats.
	if (std::max(Median(refreshes), Median(initial_loads)) > static_cast<double>(kHistoryPageBudget.count()))
		throw TestFailure(std::to_string(kChats) + "-chat Refresh or initial-load pull p50 exceeded " + std::to_string(kHistoryPageBudget.count()) + " ms");
}

UAM_TEST(LiveModelCatalogueProjectionPreservesChoiceAuthorityAndScopeStatus)
{
	for (const char* provider : {"claude-cli", "codex-cli", "gemini-cli", "opencode-cli", "copilot-cli", "antigravity-cli"})
	{
		TempDir temp("uam-live-catalogue-authority");
		uam::AppState app;
		BuildLargeCatalogFixture(app, temp.root, 0);
		fs::create_directories(app.folders[0].directory);
		const nlohmann::json scoped_options = nlohmann::json::array({{{"id", "scope-mode"}, {"name", "Scope mode"}, {"category", "mode"},
		    {"currentValue", "scope"}, {"options", nlohmann::json::array({{{"value", "scope"}, {"name", "Scope"}}})}}});
		UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels(provider,
		    nlohmann::json::array({{{"id", "scope/model"}, {"name", "Scope model"}}}), app.folders[0].directory, scoped_options));
		app.provider_model_catalog->RememberDiscoveryCompatibilityBlocked(provider, "Fixture refresh pending", app.folders[0].directory);
		ChatSession chat;
		chat.id = "live-catalogue-authority";
		chat.provider_id = provider;
		chat.folder_id = app.folders[0].id;
		app.chats.push_back(std::move(chat));
		app.selected_chat_index = 0;
		app.acp_sessions.push_back(StreamingSession(app.chats[0], 0, 0));
		uam::AcpSessionState& session = *app.acp_sessions[0];
		const auto projection = [&]
		{
			nlohmann::json table = nlohmann::json::object();
			const nlohmann::json referenced = uam::StateSerializer::SerializeChatSummary(app, app.chats[0], &table)["acpSession"];
			nlohmann::json inlined = uam::StateSerializer::SerializeChatSummary(app, app.chats[0])["acpSession"];
			const nlohmann::json& choices = table[referenced["modelCatalogId"].get<std::string>()];
			UAM_ASSERT_EQ(choices["availableModels"], inlined["availableModels"]);
			UAM_ASSERT_EQ(choices["configOptions"], inlined["configOptions"]);
			UAM_ASSERT(inlined["modelsLoading"].get<bool>());
			UAM_ASSERT_EQ(inlined["modelRefreshError"], "Fixture refresh pending");
			UAM_ASSERT_EQ(referenced["modelsLoading"], inlined["modelsLoading"]);
			UAM_ASSERT_EQ(referenced["modelRefreshError"], inlined["modelRefreshError"]);
			return inlined;
		};
		const auto has_model = [](const nlohmann::json& acp, std::string_view id)
		{
			return std::ranges::any_of(acp["availableModels"], [id](const nlohmann::json& model) { return model.value("id", "") == id; });
		};
		nlohmann::json acp = projection();
		UAM_ASSERT(has_model(acp, "scope/model"));
		UAM_ASSERT_EQ(acp["configOptions"], scoped_options);

		session.session_ready = true;
		session.available_models.push_back(uam::AcpModelState{"runtime/model", "Runtime model", ""});
		acp = projection();
		UAM_ASSERT_EQ(acp["availableModels"].size(), std::size_t{1});
		UAM_ASSERT(has_model(acp, "runtime/model"));
		UAM_ASSERT(acp["configOptions"].empty()); // A ready session's empty options replace retained options too.

		session.available_models.clear();
		session.available_config_options.push_back(uam::AcpConfigOptionState{"runtime-mode", "Runtime mode", "", "mode", "runtime", {{"runtime", "Runtime", ""}}});
		acp = projection();
		UAM_ASSERT(has_model(acp, "scope/model")); // An empty ready model list still falls back.
		UAM_ASSERT_EQ(acp["configOptions"][0]["id"], "runtime-mode");

		session.session_ready = false;
		session.available_models.push_back(uam::AcpModelState{"runtime/model", "Runtime model", ""});
		acp = projection();
		UAM_ASSERT(has_model(acp, "scope/model") && has_model(acp, "runtime/model"));
		UAM_ASSERT_EQ(acp["configOptions"][0]["currentValue"], "runtime");
	}
}

// Isolate catalogue construction from retained transcripts and tool output. These are native service timings,
// not first-word or rendered-frame timings; every measured sample remains in the printed distribution.
UAM_TEST(PerformanceLiveModelCatalogueConstruction)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	StatePatchObserver observer;
	struct Workload
	{
		const char* name;
		int scoped_models;
		int session_models;
		bool session_ready;
	};
	const Workload workloads[] = {
	    {"empty-fallback", 0, 0, false}, {"large-fallback", 400, 0, false},
	    {"small-ready-empty-scope", 0, 5, true}, {"small-ready-large-scope", 400, 5, true},
	    {"large-ready-large-scope", 400, 400, true}, {"small-unready-large-scope", 400, 5, false}};
	for (const Workload& workload : workloads)
	{
		TempDir temp("uam-performance-live-catalogue");
		uam::AppState app;
		BuildLargeCatalogFixture(app, temp.root, 0);
		fs::create_directories(app.folders[0].directory);
		nlohmann::json models = nlohmann::json::array();
		for (int index = 0; index < workload.scoped_models; ++index)
			models.push_back({{"id", "scope/model-" + std::to_string(index)}, {"name", "Scope model " + std::to_string(index)}, {"description", std::string(100, 's')}});
		if (!models.empty()) UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("opencode-cli", models, app.folders[0].directory));
		ChatSession chat;
		chat.id = "live-catalogue";
		chat.provider_id = "opencode-cli";
		chat.folder_id = app.folders[0].id;
		chat.messages_loaded = false;
		app.chats.push_back(std::move(chat));
		app.selected_chat_index = 0;
		app.acp_sessions.push_back(StreamingSession(app.chats[0], 0, 0));
		uam::AcpSessionState& session = *app.acp_sessions[0];
		session.session_ready = workload.session_ready;
		for (int index = 0; index < workload.session_models; ++index)
			session.available_models.push_back(uam::AcpModelState{"runtime/model-" + std::to_string(index), "Runtime model " + std::to_string(index), std::string(100, 'r')});

		const nlohmann::json inline_summary = uam::StateSerializer::SerializeChatSummary(app, app.chats[0]);
		nlohmann::json table = nlohmann::json::object();
		const nlohmann::json referenced = uam::StateSerializer::SerializeChatSummary(app, app.chats[0], &table);
		const std::string catalog_id = referenced["acpSession"]["modelCatalogId"].get<std::string>();
		UAM_ASSERT_EQ(table[catalog_id]["availableModels"], inline_summary["acpSession"]["availableModels"]);
		UAM_ASSERT_EQ(table[catalog_id]["configOptions"], inline_summary["acpSession"]["configOptions"]);
		if (workload.session_ready && workload.session_models > 0)
			UAM_ASSERT_EQ(table[catalog_id]["availableModels"].size(), static_cast<std::size_t>(workload.session_models));
		else
			UAM_ASSERT_EQ(table[catalog_id]["availableModels"].size(), static_cast<std::size_t>(workload.scoped_models + workload.session_models));

		uam::PushStateUpdate(nullptr, app);
		std::vector<double> summaries, unchanged_ticks, token_ticks;
		for (int iteration = 0; iteration < 51; ++iteration)
		{
			table = nlohmann::json::object();
			auto started = std::chrono::steady_clock::now();
			const nlohmann::json summary = uam::StateSerializer::SerializeChatSummary(app, app.chats[0], &table);
			summaries.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
			UAM_ASSERT(table.contains(summary["acpSession"]["modelCatalogId"].get<std::string>()));
			started = std::chrono::steady_clock::now();
			UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
			unchanged_ticks.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
			clock.Advance(std::chrono::milliseconds(120));
			session.turn_events.back().text += "x";
			started = std::chrono::steady_clock::now();
			UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
			token_ticks.push_back(std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count());
		}
		std::cout << "[TIMING] live catalogue " << workload.name << ": summary p50=" << Median(summaries) << " ms p95=" << Percentile95(summaries)
		          << " ms; unchanged tick p50=" << Median(unchanged_ticks) << " ms p95=" << Percentile95(unchanged_ticks)
		          << " ms; token tick p50=" << Median(token_ticks) << " ms p95=" << Percentile95(token_ticks) << " ms; samples=51\n";
		std::cout << "[SAMPLES] live catalogue " << workload.name << ' '
		          << nlohmann::json{{"summaryMs", summaries}, {"unchangedTickMs", unchanged_ticks}, {"tokenTickMs", token_ticks}}.dump() << '\n';
	}
}

// Chats reference their model catalogue by id. The full state carries each referenced catalogue once; a patch carries
// a catalogue only when it changed or the page may not have it, and an unchanged tick publishes nothing.
UAM_TEST(StatePushSendsEachModelCatalogueOnlyWhenThePageLacksIt)
{
	FakeStatePushClock clock;
	StatePatchObserver observer;
	TempDir temp("uam-state-push-catalogue-references");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, 12);
	app.chats[6].folder_id = app.chats[0].folder_id; // Chats 0 and 6 are Claude chats in the same folder.
	fs::create_directories(app.folders[0].directory);
	nlohmann::json models = nlohmann::json::array({{{"id", "first/model"}, {"name", "First"}}});
	UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli", models, app.folders[0].directory));
	const auto acp = [](const nlohmann::json& chats, const std::string& id) -> const nlohmann::json&
	{
		for (const nlohmann::json& chat : chats)
			if (chat.value("id", "") == id) return chat.at("acpSession");
		throw TestFailure("chat " + id + " is missing");
	};

	const nlohmann::json full = nlohmann::json::parse(uam::StateUpdateForTests(app))["data"];
	for (const nlohmann::json& chat : full["chats"])
	{
		UAM_ASSERT(!chat["acpSession"].contains("availableModels") && !chat["acpSession"].contains("configOptions"));
		UAM_ASSERT(full["modelCatalogs"].contains(chat["acpSession"]["modelCatalogId"].get<std::string>()));
	}
	const std::string first_id = acp(full["chats"], app.chats[0].id)["modelCatalogId"].get<std::string>();
	UAM_ASSERT_EQ(acp(full["chats"], app.chats[6].id)["modelCatalogId"], first_id);
	UAM_ASSERT_EQ(full["modelCatalogs"][first_id]["availableModels"], models);

	uam::PushStateUpdate(nullptr, app);
	g_observed_state_patch.clear();
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(g_observed_state_patch.find("\"chats\"") == std::string::npos);
	const auto publish = [&](const std::function<void()>& change)
	{
		clock.Advance(std::chrono::milliseconds(200));
		change();
		g_observed_state_patch.clear();
		UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
		return nlohmann::json::parse(g_observed_state_patch)["data"];
	};

	// The page already has this catalogue from the full state.
	nlohmann::json patch = publish([&] { app.chats[0].title = "Renamed"; });
	UAM_ASSERT_EQ(acp(patch["chats"], app.chats[0].id)["modelCatalogId"], first_id);
	UAM_ASSERT(!patch.contains("modelCatalogs"));

	// A changed catalogue travels once, with the chats that use it, and is not resent by later patches.
	models.push_back({{"id", "second/model"}, {"name", "Second"}});
	patch = publish([&] { UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli", models, app.folders[0].directory)); });
	const std::string second_id = acp(patch["chats"], app.chats[0].id)["modelCatalogId"].get<std::string>();
	UAM_ASSERT(second_id != first_id);
	UAM_ASSERT_EQ(acp(patch["chats"], app.chats[6].id)["modelCatalogId"], second_id);
	UAM_ASSERT_EQ(patch["modelCatalogs"].size(), std::size_t{1});
	UAM_ASSERT_EQ(patch["modelCatalogs"][second_id]["availableModels"], models);
	patch = publish([&] { app.chats[6].title = "Renamed again"; });
	UAM_ASSERT_EQ(acp(patch["chats"], app.chats[6].id)["modelCatalogId"], second_id);
	UAM_ASSERT(!patch.contains("modelCatalogs"));

	UAM_ASSERT(!patch.contains("modelCatalogsReset"));
	// A desktop page that pulled its state may have reloaded: the next patch tells it to clear its table and resends
	// what it references, and the one after that relies on it again.
	uam::ForgetSentModelCatalogs();
	patch = publish([&] { app.chats[6].title = "After a reload"; });
	UAM_ASSERT(patch.value("modelCatalogsReset", false));
	UAM_ASSERT(patch["modelCatalogs"].contains(second_id));
	patch = publish([&] { app.chats[6].title = "After a reload, again"; });
	UAM_ASSERT(!patch.contains("modelCatalogsReset") && !patch.contains("modelCatalogs"));

	// A live session's catalogue (here the scope's, with launch metadata) is referenced the same way.
	patch = publish([&] { app.acp_sessions.push_back(StreamingSession(app.chats[0], 1, 16)); });
	const nlohmann::json& live = acp(patch["chats"], app.chats[0].id);
	UAM_ASSERT(!live.contains("availableModels") && !live.contains("configOptions"));
	const std::string live_id = live["modelCatalogId"].get<std::string>();
	UAM_ASSERT(live_id == second_id || patch["modelCatalogs"].contains(live_id));
	patch = publish([&] { app.acp_sessions.back()->turn_events.back().text += " token"; });
	UAM_ASSERT_EQ(acp(patch["chats"], app.chats[0].id)["modelCatalogId"], live_id);
	UAM_ASSERT(!patch.contains("modelCatalogs"));
}

// The memory stage visits every chat on every poll, and polls run every 16 ms while a turn streams. Each visit
// used to ask whether the chat was busy before cheaper checks, and that question searched the whole chat list, as
// did every lookup for a queued scan: a 2000-chat install paid chats x chats per poll (34 s polls on a loaded Mac).
UAM_TEST(PerformanceMemoryPollOnLargeInstall)
{
	TempDir temp("uam-performance-memory-poll");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, 2000);
	const double now = uam::GetAppTimeSeconds();
	std::set<std::string> backed_off_providers;
	for (std::size_t index = 0; index < app.chats.size(); ++index)
	{
		ChatSession& chat = app.chats[index];
		chat.memory_level = uam::memory_levels::kBalanced;
		// Half wait out a failed scan's retry, a quarter of all chats paused after repeated identical failures;
		// the other half are queued behind a failing worker's backoff.
		if (index % 2 == 0)
		{
			app.memory_retry_not_before_by_chat_id[chat.id] = now + 3600.0;
			if (index % 4 == 0)
			{
				uam::MemoryWorkerFailureStreak& streak = app.memory_failure_streak_by_chat_id[chat.id];
				streak.signature = "exit code=1";
				streak.count = 3;
				streak.paused = true;
				streak.message_count = static_cast<int>(chat.messages_loaded ? chat.messages.size() : chat.persisted_message_count);
			}
		}
		else
		{
			app.memory_extraction_queue.push_back({chat.id, -1, false});
			if (backed_off_providers.insert(chat.provider_id).second) MemoryService::SetWorkerBackoffForTests(app, chat, now + 3600.0);
		}
	}
	// A turn streaming in a CLI terminal keeps the busy check from answering without looking up the chat.
	auto terminal = std::make_unique<uam::CliTerminalState>();
	terminal->frontend_chat_id = app.chats.front().id;
	terminal->attached_chat_id = app.chats.front().id;
	terminal->running = true;
	terminal->lifecycle_state = uam::CliTerminalLifecycleState::Busy;
	terminal->turn_state = uam::CliTerminalTurnState::Busy;
	app.cli_terminals.push_back(std::move(terminal));
	const std::size_t queued = app.memory_extraction_queue.size();
	// Paused chats' inputs are rebuilt every 30 seconds, not per poll; this measures the per-poll path.
	app.memory_failure_pause_recheck_at = now + 3600.0;
	const double poll = MedianMs(11, [&] { UAM_ASSERT(!MemoryService::ProcessDueMemoryWork(app)); });
	// Nothing was due: every chat stays blocked and the queue keeps its order.
	UAM_ASSERT_EQ(app.memory_extraction_queue.size(), queued);
	UAM_ASSERT_EQ(app.memory_extraction_queue.front().chat_id, app.chats[1].id);
	UAM_ASSERT(app.memory_extraction_tasks.empty());
	UAM_ASSERT_EQ(app.memory_failure_streak_by_chat_id.size(), std::size_t{500});
	std::cout << "[TIMING] memory poll, 2000 chats, " << queued << " queued: p50=" << poll << " ms\n";
	constexpr double kMemoryPollBudgetMs = 25.0;
	if (poll > kMemoryPollBudgetMs)
		throw TestFailure("2000-chat memory poll p50 took " + std::to_string(poll) + " ms; limit " + std::to_string(kMemoryPollBudgetMs) + " ms");
}

// The Computer Use scan starts four times a second and used to copy every chat's controls on the GUI thread first.
UAM_TEST(PerformanceComputerUseScanCopiesOnlySessionChats)
{
	TempDir temp("uam-performance-computer-use-scan");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, 2000);
	app.settings.computer_use_globally_enabled = true;
	ChatSession& session_chat = app.chats[9];
	session_chat.provider_id = "claude-cli";
	session_chat.computer_use_backend = "uam";
	const fs::path control = temp.root / "computer-use" / session_chat.id / "control.json";
	UAM_ASSERT(fs::create_directories(control.parent_path()));
	UAM_ASSERT(uam::io::WriteTextFile(control, "{\"state\":\"armed\"}\n"));
	uam::ComputerUseService service;
	std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	(void)service.PollInBackground(app);
	const double full_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	// No session folders are known before the first scan lists them, so it copies every chat.
	UAM_ASSERT_EQ(service.LastScanChatCountForTests(), app.chats.size());
	double subset_ms = 0.0;
	const double deadline = uam::GetAppTimeSeconds() + 10.0;
	while (service.LastScanChatCountForTests() == app.chats.size() && uam::GetAppTimeSeconds() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		started = std::chrono::steady_clock::now();
		(void)service.PollInBackground(app);
		subset_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	}
	std::cout << "[TIMING] computer use scan start, 2000 chats: first scan=" << full_ms << " ms, later scan=" << subset_ms << " ms\n";
	// Later scans copy only the chat with a session folder, and still adopt its state.
	UAM_ASSERT_EQ(service.LastScanChatCountForTests(), std::size_t{1});
	const double adopt_deadline = uam::GetAppTimeSeconds() + 10.0;
	while (!app.chats[9].computer_use_enabled && uam::GetAppTimeSeconds() < adopt_deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(2));
		(void)service.PollInBackground(app);
	}
	UAM_ASSERT(app.chats[9].computer_use_enabled);
	app.settings.computer_use_globally_enabled = false;
	for (int attempt = 0; attempt < 5000 && service.ScanPendingForTests(); ++attempt)
	{
		(void)service.PollInBackground(app);
		std::this_thread::sleep_for(std::chrono::milliseconds(1));
	}
	UAM_ASSERT(!service.ScanPendingForTests());
}

UAM_TEST(StatePushReconciliationRepairsAWriteThatBypassedTheTranscriptStamp)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	StatePatchObserver observer;
	uam::AppState app;
	for (const char* id : {"selected", "background"})
	{
		ChatSession chat;
		chat.id = id;
		chat.provider_id = "claude-cli";
		chat.messages.push_back(Message{MessageRole::User, "Hello"});
		chat.messages.push_back(Message{MessageRole::Assistant, "First answer"});
		app.chats.push_back(std::move(chat));
	}
	app.selected_chat_index = 0;
	// Start a fresh reconciliation interval: this push verifies, the ones in the next three seconds trust the stamps.
	clock.Advance(std::chrono::seconds(3));
	uam::PushStateUpdate(nullptr, app);

	// The supported way to write: any non-const access restamps the transcript, so the next push publishes it.
	clock.Advance(std::chrono::milliseconds(120));
	app.chats[1].messages.back().content = "Second answer";
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(nlohmann::json::parse(g_observed_state_patch)["data"]["chats"][0]["id"], "background");

	// The one write the stamp cannot see: through a reference kept from before the digest was read.
	Message& kept = app.chats[1].messages.back();
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	kept.content = "Third answer";
	clock.Advance(std::chrono::milliseconds(120));
	const std::size_t divergences_before = uam::StateSerializer::CacheDivergenceCount();
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences_before);

	// It is not lost: the poll loop owes a verifying push when the interval ends, which finds, repairs and publishes it.
	UAM_ASSERT(!uam::StateReconciliationDue());
	clock.Advance(std::chrono::seconds(3));
	UAM_ASSERT(uam::StateReconciliationDue());
	g_observed_state_patch.clear();
	++uam_test::g_expected_state_cache_divergences;
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences_before + 1);
	UAM_ASSERT_EQ(nlohmann::json::parse(g_observed_state_patch)["data"]["chats"][0]["id"], "background");
	UAM_ASSERT(!uam::StateReconciliationDue());
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
}

// The frontend's gap repair relies on this contract: every published patch, including a corrective one, is exactly
// the last revision + 1, a push that publishes nothing consumes no revision, and a getInitialState snapshot at revision
// R already holds every change up to R, even one a trusting push missed.
UAM_TEST(StatePushRevisionsStepByOneAndAnExactSnapshotHoldsWhatATrustingPushMissed)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	StatePatchObserver observer;
	uam::AppState app;
	for (const char* id : {"selected", "background"})
	{
		ChatSession chat;
		chat.id = id;
		chat.provider_id = "claude-cli";
		chat.messages.push_back(Message{MessageRole::User, "Hello"});
		chat.messages.push_back(Message{MessageRole::Assistant, "First answer"});
		app.chats.push_back(std::move(chat));
	}
	app.selected_chat_index = 0;
	clock.Advance(std::chrono::seconds(3));
	uam::PushStateUpdate(nullptr, app);
	std::uint64_t revision = app.state_revision;
	const auto published = [] { return nlohmann::json::parse(g_observed_state_patch)["data"]; };
	const auto background_digest = [](const nlohmann::json& chats)
	{
		for (const nlohmann::json& chat : chats)
			if (chat.value("id", "") == "background") return chat.value("messagesDigest", std::string{});
		return std::string{};
	};

	clock.Advance(std::chrono::milliseconds(120));
	app.chats[1].messages.back().content = "Second answer";
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(published()["stateRevision"].get<std::uint64_t>(), revision + 1);
	UAM_ASSERT_EQ(app.state_revision, revision + 1);
	revision = app.state_revision;

	// A write through a reference kept from before the digest was read is missed by the trusting push.
	Message& kept = app.chats[1].messages.back();
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	kept.content = "Third answer";
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(app.state_revision, revision);

	// getInitialState serializes exactly, so a snapshot at the same revision already holds the missed write.
	const nlohmann::json snapshot = uam::StateSerializer::Serialize(app, true);
	UAM_ASSERT_EQ(snapshot["stateRevision"].get<std::uint64_t>(), revision);

	// The verifying push repairs it with an ordinary patch at revision + 1 that agrees with the snapshot.
	clock.Advance(std::chrono::seconds(3));
	g_observed_state_patch.clear();
	++uam_test::g_expected_state_cache_divergences;
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	const nlohmann::json corrective = published();
	UAM_ASSERT_EQ(corrective["stateRevision"].get<std::uint64_t>(), revision + 1);
	UAM_ASSERT_EQ(app.state_revision, revision + 1);
	UAM_ASSERT(!background_digest(snapshot["chats"]).empty());
	UAM_ASSERT_EQ(background_digest(snapshot["chats"]), background_digest(corrective["chats"]));
}

UAM_TEST(PerformancePushDoesNotScanEveryManagedRunForEveryChat)
{
	const WithoutStateCacheVerification unverified;
	TempDir temp("uam-performance-managed-runs");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, 2000);
	uam::PushStateUpdate(nullptr, app);
	const double without_runs = MedianMs(11, [&] { UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app)); });

	// A long-lived install keeps finished managed runs; each chat's summary needs only its own active count.
	for (int index = 0; index < 50000; ++index)
	{
		AgentRun run;
		run.id = "run-" + std::to_string(index);
		run.root_chat_id = app.chats[1000 + index % 1000].id;
		run.status = index == 0 ? "running" : "completed";
		app.agent_runs.push_back(std::move(run));
	}
	StatePatchObserver observer;
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
	// Only the chat that gained an active run changes, with that run counted.
	const nlohmann::json& changed = patch["chats"];
	UAM_ASSERT(std::ranges::any_of(changed, [&](const nlohmann::json& chat)
	{ return chat["id"] == app.chats[1000].id && chat["acpSession"]["backgroundTaskCount"] == 1; }));
	const double with_runs = MedianMs(11, [&] { UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app)); });
	std::cout << "[TIMING] 2000 chats unchanged push: no managed runs=" << without_runs << " ms, 50000 managed runs=" << with_runs << " ms\n";
	// Scanning every run for every chat adds 100 million comparisons, several hundred milliseconds; the index adds one pass over the runs.
	if (with_runs - without_runs > 50.0)
		throw TestFailure("50000 managed runs added " + std::to_string(with_runs - without_runs) + " ms to an unchanged push; limit 50 ms");
}

UAM_TEST(StatePushStampsAreNotPinnedByOtherReadersAndTheirCostIsVisible)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	StatePatchObserver observer;
	uam::AppState app;
	for (const char* id : {"selected", "background"})
	{
		ChatSession chat;
		chat.id = id;
		chat.provider_id = "claude-cli";
		chat.messages.push_back(Message{MessageRole::User, "Hello"});
		chat.messages.push_back(Message{MessageRole::Assistant, "First answer"});
		app.chats.push_back(std::move(chat));
	}
	app.selected_chat_index = 0;
	clock.Advance(std::chrono::seconds(3));
	uam::PushStateUpdate(nullptr, app);
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));

	// A reader outside a push (a message page, a handler's reply) computes a digest between taking a reference and
	// writing through it. It must not leave that digest behind for the next push to trust.
	Message& kept = app.chats[1].messages.back();
	const std::string before = uam::StateSerializer::MessageDigest(app.chats[1]);
	kept.content = "Second answer";
	UAM_ASSERT(uam::StateSerializer::MessageDigest(app.chats[1]) != before);
	clock.Advance(std::chrono::milliseconds(120));
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(nlohmann::json::parse(g_observed_state_patch)["data"]["chats"][0]["id"], "background");

	// A non-const read restamps without changing anything: the push rehashes what it could have reached (the last message),
	// publishes nothing, and counts it.
	const std::size_t restamped_before = uam::StateSerializer::RestampedUnchangedTranscriptCount();
	const std::size_t hashed_before = uam::StateSerializer::HashedTranscriptMessageCountForTests();
	(void)app.chats[1].messages.back();
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::RestampedUnchangedTranscriptCount(), restamped_before + 1);
	UAM_ASSERT_EQ(uam::StateSerializer::HashedTranscriptMessageCountForTests(), hashed_before + 1);

	// The poll loop wakes for the owed reconciliation instead of sleeping through its idle second.
	// The reconciling push's hashing shows in the hash count.
	UAM_ASSERT_EQ(uam::CapPollDelayForDeferredStatePush(1000), 1000);
	clock.Advance(std::chrono::milliseconds(2140));
	UAM_ASSERT(!uam::StateReconciliationDue());
	UAM_ASSERT_EQ(uam::CapPollDelayForDeferredStatePush(1000), 500);
	clock.Advance(std::chrono::milliseconds(500));
	UAM_ASSERT(uam::StateReconciliationDue());
	UAM_ASSERT_EQ(uam::CapPollDelayForDeferredStatePush(1000), 1);
	const std::size_t verify_hashed_before = uam::StateSerializer::HashedTranscriptMessageCountForTests();
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT(uam::StateSerializer::HashedTranscriptMessageCountForTests() > verify_hashed_before);
	UAM_ASSERT(!uam::StateReconciliationDue());
	UAM_ASSERT_EQ(uam::CapPollDelayForDeferredStatePush(1000), 1000);
}

UAM_TEST(StatePushRebuildsModelCataloguesOnlyWhenTheirInputsChange)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	StatePatchObserver observer;
	TempDir temp("uam-catalogue-generation");
	uam::AppState app;
	BuildIdleInstallFixture(app, temp.root, 60);
	clock.Advance(std::chrono::seconds(3));
	uam::PushStateUpdate(nullptr, app);
	clock.Advance(std::chrono::milliseconds(120));
	// The first push after the baselines were replaced compares the slice once more.
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));

	// Unchanged inputs: the slice (every provider and folder's model list) is not built at all.
	std::size_t builds = uam::StateSerializer::CatalogSliceBuildCountForTests();
	for (int repeat = 0; repeat < 3; ++repeat)
	{
		clock.Advance(std::chrono::milliseconds(120));
		UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	}
	UAM_ASSERT_EQ(uam::StateSerializer::CatalogSliceBuildCountForTests(), builds);

	const auto pushed_catalogs = [&]
	{
		clock.Advance(std::chrono::milliseconds(120));
		g_observed_state_patch.clear();
		UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
		const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
		UAM_ASSERT(patch.contains("providerModelCatalogs"));
		return patch["providerModelCatalogs"];
	};

	// Every write to the service takes its write lock, which advances the generation: the next push publishes it.
	const std::uint64_t generation = app.provider_model_catalog->Generation();
	nlohmann::json models = nlohmann::json::array({{{"id", "fixture/only-model"}, {"name", "Only model"}}});
	UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli", models, app.folders[0].directory));
	UAM_ASSERT(app.provider_model_catalog->Generation() != generation);
	nlohmann::json catalogs = pushed_catalogs();
	UAM_ASSERT(std::ranges::any_of(catalogs, [](const nlohmann::json& catalog)
	{ return catalog["providerId"] == "claude-cli" && catalog["availableModels"].size() == 1 && catalog["availableModels"][0]["id"] == "fixture/only-model"; }));

	app.provider_model_catalog->RememberRefreshFailure("codex-cli", "Fixture refresh failed", app.folders[1].directory);
	catalogs = pushed_catalogs();
	UAM_ASSERT(std::ranges::any_of(catalogs, [](const nlohmann::json& catalog) { return catalog["modelRefreshError"] == "Fixture refresh failed"; }));

	// Inputs outside the service are compared directly: a folder moved to another directory rebuilds the slice.
	const fs::path moved = temp.root / "moved-folder";
	fs::create_directories(moved);
	builds = uam::StateSerializer::CatalogSliceBuildCountForTests();
	app.folders[2].directory = moved.generic_string();
	clock.Advance(std::chrono::milliseconds(120));
	(void)uam::PushStateUpdateIfChanged(nullptr, app);
	UAM_ASSERT_EQ(uam::StateSerializer::CatalogSliceBuildCountForTests(), builds + 1);

	// And a checked CLI version, which decides the launch options shown for each model.
	builds = uam::StateSerializer::CatalogSliceBuildCountForTests();
	uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("claude-cli", "local")];
	version.checked = true;
	version.supported = true;
	version.installed_version = "9.9.9";
	clock.Advance(std::chrono::milliseconds(120));
	(void)uam::PushStateUpdateIfChanged(nullptr, app);
	UAM_ASSERT_EQ(uam::StateSerializer::CatalogSliceBuildCountForTests(), builds + 1);

	// Settled again: no further builds. The three-second reconciliation push compares each catalogue with its source instead.
	builds = uam::StateSerializer::CatalogSliceBuildCountForTests();
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::CatalogSliceBuildCountForTests(), builds);
	clock.Advance(std::chrono::seconds(3));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::CatalogSliceBuildCountForTests(), builds);
}

namespace
{
	/// <summary>A running Gemini turn that is fed the provider's own output lines.</summary>
	struct LiveTurn
	{
		uam::AppState app;
		uam::AcpSessionState* session = nullptr;

		explicit LiveTurn(const fs::path& root)
		{
			app.data_root = root;
			app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
			ChatSession chat;
			chat.id = "live-turn";
			chat.provider_id = "gemini-cli";
			chat.messages.push_back(Message{MessageRole::User, "Read the files"});
			app.chats.push_back(std::move(chat));
			auto owned = std::make_unique<uam::AcpSessionState>();
			owned->chat_id = "live-turn";
			owned->provider_id = "gemini-cli";
			owned->session_id = "live-session";
			owned->running = owned->session_ready = owned->processing = true;
			owned->lifecycle_state = "processing";
			owned->prompt_request_id = 7;
			owned->turn_user_message_index = 0;
			session = owned.get();
			app.acp_sessions.push_back(std::move(owned));
		}

		const ChatSession& Chat() const { return app.chats[0]; }
		const Message& Reply() const { return Chat().messages.back(); }

		void Update(const nlohmann::json& update)
		{
			UAM_ASSERT(uam::acp_detail::AppendAcpStdoutChunk(*session, nlohmann::json{{"jsonrpc", "2.0"}, {"method", "session/update"},
			    {"params", {{"sessionId", "live-session"}, {"update", update}}}}.dump() + "\n"));
			UAM_ASSERT_EQ(uam::acp_detail::ProcessBufferedAcpStdoutForTests(app, *session, app.chats[0], nullptr, 1), std::size_t{1});
		}
		void Text(const std::string& text, bool thought = false)
		{
			Update({{"sessionUpdate", thought ? "agent_thought_chunk" : "agent_message_chunk"}, {"content", {{"type", "text"}, {"text", text}}}});
		}
		void Tool(const std::string& id, const std::string& status, const std::string& output)
		{
			Update({{"sessionUpdate", "tool_call_update"}, {"toolCallId", id}, {"title", "Read file"}, {"kind", "read"}, {"status", status},
			    {"content", nlohmann::json::array({{{"type", "content"}, {"content", {{"type", "text"}, {"text", output}}}}})}});
		}

		/// <summary>The reply shows exactly what a comparison with everything the turn holds would give it.</summary>
		void RequireReplyHoldsTurn() const
		{
			UAM_ASSERT(uam::acp_detail::MessageBlocksEqual(Reply().blocks, uam::acp_detail::MessageBlocksFromTurnEvents(*session)));
			UAM_ASSERT_EQ(Reply().tool_calls.size(), std::as_const(*session).tool_calls.size());
			for (std::size_t index = 0; index < Reply().tool_calls.size(); ++index)
				UAM_ASSERT(Reply().tool_calls[index] == uam::acp_detail::PersistedToolCallFromAcpToolCall(std::as_const(*session).tool_calls[index]));
		}
	};
}

// A streamed word is added to the reply; the tool outputs and text the turn already holds are left alone, however much it has read.
UAM_TEST(StreamedTextLeavesFinishedToolCallsAlone)
{
	TempDir temp("uam-streamed-text");
	LiveTurn turn(temp.root);
	turn.Tool("call-1", "completed", std::string(20 * 1024, 'a'));
	turn.Tool("call-2", "completed", std::string(20 * 1024, 'b'));
	turn.Text("The files say");
	turn.RequireReplyHoldsTurn();

	const auto tools = std::as_const(*turn.session).tool_calls.position();
	const auto events = std::as_const(*turn.session).turn_events.position();
	const auto words = [&turn]
	{
		for (const char* word : {" that", " the", " build", " works"}) turn.Text(word);
	};
	words();
	UAM_ASSERT_EQ(turn.Reply().content, std::string("The files say that the build works"));
	UAM_ASSERT_EQ(turn.Reply().blocks.back().text, turn.Reply().content);
	turn.RequireReplyHoldsTurn();
	UAM_ASSERT_EQ(std::as_const(*turn.session).tool_calls.revision(), tools.revision);
	UAM_ASSERT_EQ(std::as_const(*turn.session).turn_events.UnchangedPrefix(events), std::as_const(*turn.session).turn_events.size() - 1);

	// Looking for a secret someone typed reads the newest text; only finding one writes it.
	struct Forget { ~Forget() { uam::secrets::ResetForTests(); } } forget;
	UAM_ASSERT(uam::secrets::Register("hunter2-typed"));
	words();
	UAM_ASSERT_EQ(std::as_const(*turn.session).tool_calls.revision(), tools.revision);
	turn.Text(" hunter2-");
	turn.Text("typed");
	UAM_ASSERT(turn.Reply().content.ends_with("[redacted secret]"));
	turn.RequireReplyHoldsTurn();

	const auto scrubbed = std::as_const(*turn.session).tool_calls.position();
	// An update of the newest call does not open the finished ones before it, and one that says nothing new opens no message.
	turn.Tool("call-3", "in_progress", "line 1");
	turn.Tool("call-3", "in_progress", "line 1\nline 2");
	UAM_ASSERT_EQ(std::as_const(*turn.session).tool_calls.UnchangedPrefix(scrubbed), std::size_t{1}); // call-2 was settled by the call after it.
	turn.RequireReplyHoldsTurn();
	const std::uint64_t messages = turn.Chat().messages.revision();
	turn.Tool("call-3", "in_progress", "line 1\nline 2");
	UAM_ASSERT_EQ(turn.Chat().messages.revision(), messages);
}

// Calls that arrive before the turn has a reply are all placed once it gets one, not only the newest.
UAM_TEST(ToolCallsBeforeTheReplyAreAllPlacedInIt)
{
	TempDir temp("uam-calls-before-reply");
	for (const bool by_text : {true, false})
	{
		LiveTurn turn(temp.root);
		turn.Tool("call-1", "completed", "first");
		turn.Tool("call-2", "completed", "second");
		turn.Tool("call-3", "completed", "third");
		UAM_ASSERT_EQ(turn.Chat().messages.size(), std::size_t{1});
		if (by_text) turn.Text("Done.");
		else UAM_ASSERT(uam::acp_detail::SyncAcpToolCallsToAssistantMessage(turn.app.chats[0], *turn.session, true));
		turn.RequireReplyHoldsTurn();
		UAM_ASSERT_EQ(turn.Reply().tool_calls.size(), std::size_t{3});
	}
}

// Whatever order text, thoughts and tool calls arrive in, and whoever else writes to the reply in between.
UAM_TEST(StreamedTurnAndSavedReplyStayTheSame)
{
	TempDir temp("uam-streamed-turn");
	LiveTurn turn(temp.root);
	turn.Text("Start.");
	std::uint32_t random = 7;
	const auto next = [&random](std::uint32_t bound) { random = random * 1103515245u + 12345u; return (random >> 16) % bound; };
	for (int step = 0; step < 400; ++step)
	{
		switch (next(8))
		{
			case 0: turn.Tool("call-" + std::to_string(next(12)), next(2) == 0 ? "in_progress" : "completed", "output " + std::to_string(step)); break;
			case 1: turn.Text(" thought " + std::to_string(step), true); break;
			case 2:
				// An event with nothing to show separates text that belongs together.
				if (next(4) == 0) turn.session->turn_events.push_back({.type = "permission_request"});
				break;
			case 3:
				if (next(4) == 0) turn.app.chats[0].messages.back().tool_calls.clear();
				else if (next(4) == 0) turn.app.chats[0].messages.back().blocks.clear();
				turn.Text(" after another writer");
				break;
			default: turn.Text(" word " + std::to_string(step));
		}
		if (std::as_const(turn).Reply().role != MessageRole::Assistant) continue;
		turn.RequireReplyHoldsTurn();
	}
	UAM_ASSERT_EQ(turn.Chat().messages.size(), std::size_t{2});
}

UAM_TEST(StatePushSerializesLiveToolCallsOnlyWhenTheyChange)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	StatePatchObserver observer;
	TempDir temp("uam-live-tool-calls");
	uam::AppState app;
	BuildStreamingPushFixture(app, temp.root);
	clock.Advance(std::chrono::seconds(3));
	uam::PushStateUpdate(nullptr, app);
	clock.Advance(std::chrono::milliseconds(120));
	(void)uam::PushStateUpdateIfChanged(nullptr, app);

	// Streaming text changes the turn events of the three live chats, not their tool calls (40 calls of 50 KB each).
	std::size_t serialized = uam::StateSerializer::LiveToolCallSerializationCountForTests();
	std::size_t entries = uam::StateSerializer::LiveEntrySerializationCountForTests();
	for (int token = 0; token < 5; ++token)
	{
		AppendStreamToken(app, token);
		clock.Advance(std::chrono::milliseconds(120));
		g_observed_state_patch.clear();
		UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
		const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
		UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{3});
		// The first patch after the full state carries every tool call; later ones name the page's copy instead (#947).
		if (token == 0)
		{
			UAM_ASSERT(!patch["chats"][0].contains("reusedFields"));
			UAM_ASSERT_EQ(patch["chats"][0]["acpSession"]["toolCalls"].size(), app.acp_sessions[0]->tool_calls.size());
		}
		else
		{
			UAM_ASSERT(!patch["chats"][0]["acpSession"].contains("toolCalls"));
			UAM_ASSERT_EQ(patch["chats"][0]["reusedFields"]["acpSession.toolCalls"], true);
		}
	}
	UAM_ASSERT_EQ(uam::StateSerializer::LiveToolCallSerializationCountForTests(), serialized);
	// Each token costs each of the three chats its growing last event, not the events and tool calls before it.
	UAM_ASSERT_EQ(uam::StateSerializer::LiveEntrySerializationCountForTests(), entries + 5 * 3);

	// A tool call that changes is serialized again for its session only, and published.
	entries = uam::StateSerializer::LiveEntrySerializationCountForTests();
	app.acp_sessions[1]->tool_calls.back().status = "failed";
	clock.Advance(std::chrono::milliseconds(120));
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
	UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
	UAM_ASSERT_EQ(patch["chats"][0]["id"], app.chats[1].id);
	UAM_ASSERT_EQ(patch["chats"][0]["acpSession"]["toolCalls"].back()["status"], "failed");
	UAM_ASSERT(uam::StateSerializer::LiveToolCallSerializationCountForTests() > serialized);
	UAM_ASSERT(uam::StateSerializer::LiveToolCallSerializationCountForTests() <= serialized + 3);
	// Only the call that changed was looked at; the page keeps the others.
	UAM_ASSERT_EQ(uam::StateSerializer::LiveEntrySerializationCountForTests(), entries + 1);
	UAM_ASSERT_EQ(patch["chats"][0]["acpSession"]["toolCalls"].size(), std::size_t{1});

	// The models, commands and diagnostics a session reported are compared, not serialized; replacing one list serializes that list.
	entries = uam::StateSerializer::LiveEntrySerializationCountForTests();
	app.acp_sessions[1]->available_commands.push_back({.name = "review", .description = "Review the change"});
	clock.Advance(std::chrono::milliseconds(120));
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::LiveEntrySerializationCountForTests(), entries + 1);
	UAM_ASSERT_EQ(nlohmann::json::parse(g_observed_state_patch)["data"]["chats"][0]["acpSession"]["availableCommands"].back()["name"], "review");
}

// The periodic check of what live turns remember reads about a mebibyte per push, and still finds a write that bypassed its stamp.
UAM_TEST(StatePushChecksLongLiveTurnsAPartAtATime)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	StatePatchObserver observer;
	TempDir temp("uam-live-turn-check");
	uam::AppState app;
	BuildStreamingPushFixture(app, temp.root); // 40 calls of 50 KB in three live turns: two checks' worth.
	clock.Advance(std::chrono::seconds(3));
	uam::PushStateUpdate(nullptr, app);
	std::size_t most = 0;
	const auto push = [&]
	{
		clock.Advance(std::chrono::milliseconds(110));
		const std::size_t before = uam::StateSerializer::LiveEntrySerializationCountForTests();
		(void)uam::PushStateUpdateIfChanged(nullptr, app);
		most = std::max(most, uam::StateSerializer::LiveEntrySerializationCountForTests() - before);
	};
	for (int step = 0; step < 60; ++step) push();
	uam::AcpToolCallState& held = app.acp_sessions[0]->tool_calls[2];
	most = 0;
	for (int step = 0; step < 60; ++step) push();
	std::size_t entries = 0;
	for (const auto& session : app.acp_sessions) entries += std::as_const(*session).tool_calls.size() + std::as_const(*session).turn_events.size();
	UAM_ASSERT(most > 0 && most < entries);

	const std::size_t divergences = uam::StateSerializer::CacheDivergenceCount();
	held.status = "failed";
	g_observed_state_patch.clear();
	int pushes = 0;
	for (; pushes < 60 && uam::StateSerializer::CacheDivergenceCount() == divergences; ++pushes) push();
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences + 1);
	UAM_ASSERT_EQ(nlohmann::json::parse(g_observed_state_patch)["data"]["chats"][0]["acpSession"]["toolCalls"][2]["status"], "failed");
	for (int step = 0; step < 60; ++step) push();
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences + 1);
	++uam_test::g_expected_state_cache_divergences;
}

namespace
{
	constexpr const char* kRetainedPatchMetadata[] = {"reusedFields", "reusedFieldsFrom", "retainedFieldsRevision"};

	/// <summary>
	/// What the page does with a patched chat (sanitizers.ts restoreRetainedChatFields): restores what reusedFields
	/// names from its copy, then keeps the restored fields when the patch gives a retainedFieldsRevision.
	/// </summary>
	struct PageChatFieldCopies
	{
		struct Copy
		{
			std::uint64_t revision = 0;
			nlohmann::json chat;
		};
		std::unordered_map<std::string, Copy> by_chat_id;

		static nlohmann::json& Field(nlohmann::json& chat, const std::string& name)
		{
			return name.starts_with("acpSession.") ? chat["acpSession"][name.substr(11)] : chat[name];
		}

		nlohmann::json Restore(nlohmann::json chat)
		{
			const std::string chat_id = chat.at("id").get<std::string>();
			if (chat.contains("reusedFields"))
			{
				const auto known = by_chat_id.find(chat_id);
				if (known == by_chat_id.end() || known->second.revision != chat["reusedFieldsFrom"].get<std::uint64_t>())
					throw TestFailure("patch for " + chat_id + " reuses a copy the page does not hold");
				for (const auto& [name, reuse] : chat["reusedFields"].items())
				{
					const nlohmann::json& previous = Field(known->second.chat, name);
					if (reuse.is_boolean()) Field(chat, name) = previous;
					else
					{
						nlohmann::json restored(previous.begin(), previous.begin() + reuse.get<std::ptrdiff_t>());
						for (const nlohmann::json& entry : Field(chat, name)) restored.push_back(entry);
						Field(chat, name) = std::move(restored);
					}
				}
			}
			const bool keep = chat.contains("retainedFieldsRevision");
			const std::uint64_t revision = keep ? chat["retainedFieldsRevision"].get<std::uint64_t>() : 0;
			for (const char* name : kRetainedPatchMetadata) chat.erase(name);
			if (keep) by_chat_id[chat_id] = Copy{revision, chat};
			else by_chat_id.erase(chat_id);
			return chat;
		}
	};

	/// <summary>Bytes each top-level patch field and each acpSession field takes, summed over the patched chats.</summary>
	std::map<std::string, std::size_t> PatchBytesByField(const nlohmann::json& patch)
	{
		std::map<std::string, std::size_t> bytes;
		for (const auto& [name, value] : patch.items())
			if (name != "chats") bytes[name] += value.dump().size();
		for (const nlohmann::json& chat : patch.value("chats", nlohmann::json::array()))
			for (const auto& [name, value] : chat.items())
			{
				if (name != "acpSession") bytes["chat." + name] += value.dump().size();
				else
					for (const auto& [field, field_value] : value.items()) bytes["acpSession." + field] += field_value.dump().size();
			}
		return bytes;
	}

	void PrintPatchBytesByField(const std::string& label, const std::string& message)
	{
		std::cout << "[SIZE] " << label << ": total=" << message.size() << " bytes";
		std::vector<std::pair<std::size_t, std::string>> largest;
		for (const auto& [name, bytes] : PatchBytesByField(nlohmann::json::parse(message)["data"])) largest.emplace_back(bytes, name);
		std::ranges::sort(largest, std::greater<>());
		for (std::size_t index = 0; index < largest.size() && index < 8; ++index) std::cout << ", " << largest[index].second << "=" << largest[index].first;
		std::cout << '\n';
	}
}

// Issue #947: live chats resent every tool call (each with up to 64 KB of content), turn event, command and usage
// object with each streamed token. Patches now carry only what the page lacks, and the page rebuilds exactly the
// summary a full patch would have carried. Fixture: 63 chats with PNG icons, three streaming chats with 30, 5 and 5
// tool calls of 50 KB, plus 2,000 stopped chats.
UAM_TEST(StatePushLiveSessionPatchCarriesOnlyWhatThePageLacks)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	StatePatchObserver observer;
	TempDir temp("uam-live-field-reuse");
	uam::AppState app;
	BuildStreamingPushFixture(app, temp.root);
	for (int index = 0; index < 2000; ++index)
	{
		ChatSession chat;
		chat.id = "stopped-chat-" + std::to_string(index);
		chat.title = chat.id;
		chat.provider_id = "claude-cli";
		chat.folder_id = "folder-" + std::to_string(index % 8);
		chat.messages_loaded = false;
		app.chats.push_back(std::move(chat));
	}
	for (std::size_t index = 0; index < 3; ++index)
	{
		uam::AcpSessionState& session = *app.acp_sessions[index];
		for (int command = 0; command < 60; ++command)
			session.available_commands.push_back({"command-" + std::to_string(command), std::string(160, 'c'), "argument"});
	}
	PageChatFieldCopies page;
	const auto SessionFor = [&](const nlohmann::json& chat) -> const uam::AcpSessionState*
	{
		for (const auto& session : app.acp_sessions)
			if (session->chat_id == chat["id"].get<std::string>()) return session.get();
		throw TestFailure("no live session for " + chat["id"].get<std::string>());
	};
	const auto check_restored = [&](const nlohmann::json& patch)
	{
		nlohmann::json table = nlohmann::json::object();
		for (const nlohmann::json& chat : patch.value("chats", nlohmann::json::array()))
		{
			nlohmann::json restored = page.Restore(chat);
			const ChatSession* source = nullptr;
			for (const ChatSession& candidate : app.chats)
				if (candidate.id == chat["id"].get<std::string>()) source = &candidate;
			UAM_ASSERT(source != nullptr);
			// The page rebuilds every field a patch used to carry in full.
			nlohmann::json expected = uam::StateSerializer::SerializeChatSummary(app, *source, &table)["acpSession"];
			for (const char* name : {"toolCalls", "turnEvents", "availableCommands", "availableModes", "diagnostics", "planEntries",
			         "nativeModelOptions", "providerUsage", "recentStderr"})
				UAM_ASSERT_EQ(restored["acpSession"].value(name, nlohmann::json()), expected.value(name, nlohmann::json()));
			UAM_ASSERT(restored["customIcon"].value("dataUrl", "").starts_with("data:image/png;base64,"));
		}
	};
	const auto publish = [&](const std::function<void()>& change)
	{
		clock.Advance(std::chrono::milliseconds(120));
		change();
		g_observed_state_patch.clear();
		UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
		const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
		check_restored(patch);
		return patch;
	};

	uam::PushStateUpdate(nullptr, app);
	// After a full state each live chat's fields travel whole once.
	nlohmann::json patch = publish([&] { AppendStreamToken(app, 0); });
	const std::size_t first_bytes = g_observed_state_patch.size();
	PrintPatchBytesByField("live fields 3 streaming of 2063 chats, first token patch", g_observed_state_patch);
	UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{3});
	for (const nlohmann::json& chat : patch["chats"])
	{
		UAM_ASSERT(!chat.contains("reusedFields"));
		UAM_ASSERT(chat.contains("retainedFieldsRevision"));
		UAM_ASSERT_EQ(chat["acpSession"]["toolCalls"].size(), SessionFor(chat)->tool_calls.size());
		UAM_ASSERT(chat["customIcon"].value("dataUrl", "").starts_with("data:image/png;base64,"));
	}

	// A streamed token: the page keeps every tool call, command and earlier turn event; only the growing last
	// turn event travels, after the entries the page keeps.
	std::size_t token_bytes = 0;
	for (int token = 1; token < 6; ++token)
	{
		patch = publish([&] { AppendStreamToken(app, token); });
		token_bytes = std::max(token_bytes, g_observed_state_patch.size());
		UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{3});
		for (const nlohmann::json& chat : patch["chats"])
		{
			const nlohmann::json& acp = chat["acpSession"];
			const uam::AcpSessionState& session = *SessionFor(chat);
			UAM_ASSERT(!acp.contains("toolCalls") && !acp.contains("availableCommands") && !chat.contains("customIcon"));
			UAM_ASSERT_EQ(chat["reusedFields"]["acpSession.toolCalls"], true);
			UAM_ASSERT_EQ(chat["reusedFields"]["acpSession.availableCommands"], true);
			UAM_ASSERT_EQ(chat["reusedFields"]["customIcon"], true);
			UAM_ASSERT_EQ(chat["reusedFields"]["acpSession.turnEvents"].get<std::size_t>(), session.turn_events.size() - 1);
			UAM_ASSERT_EQ(acp["turnEvents"].size(), std::size_t{1});
		}
	}
	PrintPatchBytesByField("live fields 3 streaming of 2063 chats, steady token patch", g_observed_state_patch);
	std::cout << "[SIZE] live fields token patch: before reuse=" << first_bytes << " bytes, with reuse=" << token_bytes << " bytes\n";
	// Regression bound: about 2 MB of tool calls before this change; the token patch is now a few KB.
	if (token_bytes > 16 * 1024) throw TestFailure("a streamed-token patch for three live chats carried " + std::to_string(token_bytes) + " bytes");

	// One finished tool call travels alone, after the tool calls before it.
	patch = publish([&] { app.acp_sessions[1]->tool_calls.back().status = "failed"; });
	UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
	const nlohmann::json& changed = patch["chats"][0]["acpSession"];
	UAM_ASSERT_EQ(patch["chats"][0]["reusedFields"]["acpSession.toolCalls"].get<std::size_t>(), app.acp_sessions[1]->tool_calls.size() - 1);
	UAM_ASSERT_EQ(changed["toolCalls"].size(), std::size_t{1});
	UAM_ASSERT_EQ(changed["toolCalls"][0]["status"], "failed");
	if (g_observed_state_patch.size() > 80 * 1024) throw TestFailure("one changed tool call carried " + std::to_string(g_observed_state_patch.size()) + " bytes");

	// A desktop pull may come from a reloaded page with no copies: the next patch sends each field whole again.
	uam::ForgetSentModelCatalogs();
	page.by_chat_id.clear();
	patch = publish([&] { AppendStreamToken(app, 6); });
	for (const nlohmann::json& chat : patch["chats"])
	{
		UAM_ASSERT(!chat.contains("reusedFields"));
		UAM_ASSERT_EQ(chat["acpSession"]["toolCalls"].size(), SessionFor(chat)->tool_calls.size());
	}

	// A stopped session's empty fields are sent as they are; the PNG icon is still the page's.
	patch = publish([&] { app.acp_sessions.erase(app.acp_sessions.begin() + 2); });
	UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
	UAM_ASSERT_EQ(patch["chats"][0]["reusedFields"], nlohmann::json({{"customIcon", true}}));
	UAM_ASSERT(patch["chats"][0]["acpSession"]["toolCalls"].empty());
	UAM_ASSERT_EQ(page.by_chat_id.at(app.chats[2].id).chat["acpSession"]["toolCalls"], nlohmann::json::array());
}

UAM_TEST(StatePushReconciliationRepairsABypassedToolCallStampAndCatalogueMemo)
{
	const WithoutStateCacheVerification unverified;
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	StatePatchObserver observer;
	TempDir temp("uam-reconcile-tool-calls");
	uam::AppState app;
	BuildStreamingPushFixture(app, temp.root);
	app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
	app.provider_model_catalog->Initialize(app.data_root);
	clock.Advance(std::chrono::seconds(10));
	uam::PushStateUpdate(nullptr, app);
	clock.Advance(std::chrono::milliseconds(120));
	(void)uam::PushStateUpdateIfChanged(nullptr, app);

	// A tool call written through a reference kept from before the push read the stamp.
	uam::AcpToolCallState& kept = app.acp_sessions[1]->tool_calls.back();
	clock.Advance(std::chrono::milliseconds(120));
	(void)uam::PushStateUpdateIfChanged(nullptr, app);
	kept.status = "failed";
	clock.Advance(std::chrono::milliseconds(120));
	std::size_t divergences = uam::StateSerializer::CacheDivergenceCount();
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences);
	clock.Advance(std::chrono::seconds(3));
	UAM_ASSERT(uam::StateReconciliationDue());
	g_observed_state_patch.clear();
	++uam_test::g_expected_state_cache_divergences;
	// One verifying push compares 1 MiB of live text, in the order of a hash table, so this chat may come after the 1.5 MiB
	// of the selected one. The rest follows 100 ms later each time.
	bool repaired = uam::PushStateUpdateIfChanged(nullptr, app);
	for (int slice = 0; !repaired && slice < 2; ++slice)
	{
		clock.Advance(std::chrono::milliseconds(100));
		UAM_ASSERT(uam::StateReconciliationDue());
		repaired = uam::PushStateUpdateIfChanged(nullptr, app);
	}
	UAM_ASSERT(repaired);
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences + 1);
	nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
	UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
	UAM_ASSERT_EQ(patch["chats"][0]["id"], app.chats[1].id);
	UAM_ASSERT_EQ(patch["chats"][0]["acpSession"]["toolCalls"].back()["status"], "failed");

	// A non-const read of the tool calls restamps them: rebuilt, unchanged, counted.
	const std::size_t restamped = uam::StateSerializer::RestampedUnchangedToolCallCount();
	(void)app.acp_sessions[2]->tool_calls.back();
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::RestampedUnchangedToolCallCount(), restamped + 1);

#if !defined(_WIN32)
	// The catalogue memo's one input outside its key is how a workspace path resolves on disk. Retarget a folder's
	// symlink to a directory with a different model list: trusting pushes keep the old list, the verifying push
	// (after the path memo has expired too) rebuilds it, reports the difference and publishes the new one.
	const fs::path first = temp.root / "catalogue-first";
	const fs::path second = temp.root / "catalogue-second";
	const fs::path link = temp.root / "catalogue-link";
	fs::create_directories(first);
	fs::create_directories(second);
	fs::create_directory_symlink(first, link);
	UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli", nlohmann::json::array({{{"id", "fixture/first"}}}), first.generic_string()));
	UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli", nlohmann::json::array({{{"id", "fixture/second"}}}), second.generic_string()));
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.folders[0].directory = link.generic_string();
	clock.Advance(std::chrono::seconds(10));
	(void)uam::PushStateUpdateIfChanged(nullptr, app);
	clock.Advance(std::chrono::milliseconds(120));
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));

	fs::remove(link);
	fs::create_directory_symlink(second, link);
	clock.Advance(std::chrono::milliseconds(120));
	divergences = uam::StateSerializer::CacheDivergenceCount();
	UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences);
	clock.Advance(std::chrono::seconds(10));
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	const std::size_t found = uam::StateSerializer::CacheDivergenceCount() - divergences;
	UAM_ASSERT(found >= 1);
	uam_test::g_expected_state_cache_divergences += found;
	patch = nlohmann::json::parse(g_observed_state_patch)["data"];
	UAM_ASSERT(patch.contains("providerModelCatalogs"));
	UAM_ASSERT(std::ranges::any_of(patch["providerModelCatalogs"], [&](const nlohmann::json& catalog)
	{
		return catalog["providerId"] == "claude-cli" && catalog["workspaceDirectory"] == link.generic_string() &&
		    catalog["availableModels"].size() == 1 && catalog["availableModels"][0]["id"] == "fixture/second";
	}));
#endif
}

// A chat whose host id carries stray whitespace shares its trimmed scope's memo key, so it must read the same
// value: the checked CLI version of that trimmed host. Before the fix it looked its host up untrimmed, so a
// trusting push that met the chat first memoised a catalogue without Gemini's reasoning levels, and the
// verifying push (which builds the catalogue list, with trimmed hosts, first) reported a [desync] every time.
UAM_TEST(StatePushCatalogueMemoReadsTheTrimmedHostOfAChat)
{
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	StatePatchObserver observer;
	TempDir temp("uam-catalogue-trimmed-host");
	uam::AppState app;
	app.data_root = temp.root;
	app.provider_profiles = ProviderProfileStore::BuiltInProfiles();
	app.provider_model_catalog = std::make_unique<uam::ProviderModelCatalogService>();
	app.provider_model_catalog->Initialize(app.data_root);
	ChatFolder folder;
	folder.id = "folder-gemini";
	folder.title = folder.id;
	folder.directory = (temp.root / "workspace").generic_string();
	fs::create_directories(temp.root / "workspace");
	app.folders.push_back(folder);
	UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("gemini-cli", nlohmann::json::array({{{"id", "gemini-3.1-pro-preview"}}}), folder.directory));
	uam::CliProviderVersionState& version = app.runtime_cli_versions_by_provider_id[CliProviderVersionStateKey("gemini-cli", "local")];
	version.provider_id = "gemini-cli";
	version.execution_host = *uam::execution_hosts::Find(app.settings.execution_hosts, "local");
	version.checked = true;
	version.supported = true;
	version.installed_version = "0.64.0";

	// A full push; the verification after it memoises the catalogue list for these inputs.
	clock.Advance(std::chrono::seconds(10));
	uam::PushStateUpdate(nullptr, app);

	// A new chat in that scope changes no catalogue input, so the next (trusting) push reuses the list and
	// builds this scope's fingerprint from the chat; the verification after it rebuilds the list first.
	ChatSession chat;
	chat.id = "gemini-untrimmed-host";
	chat.title = chat.id;
	chat.provider_id = "gemini-cli";
	chat.folder_id = folder.id;
	chat.execution_host_id = "local ";
	chat.updated_at = "2026-10-25T10:00:00Z";
	chat.messages_loaded = false;
	app.chats.push_back(std::move(chat));
	clock.Advance(std::chrono::milliseconds(120));
	const std::size_t divergences = uam::StateSerializer::CacheDivergenceCount();
	const std::size_t trusted = uam::StateSerializer::TrustedCacheReadCount();
	(void)uam::PushStateUpdateIfChanged(nullptr, app);
	// The push trusted the memoised list, so the chat built its scope's value before any list did.
	UAM_ASSERT(uam::StateSerializer::TrustedCacheReadCount() > trusted);
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences);
	// Not vacuous: the checked version does decorate this model, so the two host lookups disagreed before the fix.
	nlohmann::json catalogs = nlohmann::json::object();
	const nlohmann::json summary = uam::StateSerializer::SerializeChatSummary(app, app.chats.back(), &catalogs);
	const nlohmann::json& models = catalogs.at(summary.at("acpSession").at("modelCatalogId").get<std::string>()).at("availableModels");
	UAM_ASSERT(std::ranges::any_of(models, [](const nlohmann::json& model)
	{
		return model.value("id", "") == "gemini-3.1-pro-preview" && model.value("supportedReasoningEfforts", nlohmann::json::array()).size() == 3;
	}));
}

// The list that holds the chats says which of them were opened for writing. Reading leaves every stamp alone.
UAM_TEST(StampedElementsStampOnlyTheElementsHandedOutForWriting)
{
	uam::StampedElements<ChatSession> chats;
	for (int index = 0; index < 4; ++index)
	{
		ChatSession chat;
		chat.id = "chat-" + std::to_string(index);
		chats.push_back(std::move(chat));
	}
	const auto stamps = [&chats]
	{
		std::vector<std::uint64_t> values;
		for (const ChatSession& chat : chats.items()) values.push_back(chat.change_stamp.value());
		return values;
	};
	const std::vector<std::uint64_t> before = stamps();
	UAM_ASSERT_EQ(std::set<std::uint64_t>(before.begin(), before.end()).size(), std::size_t{4});
	UAM_ASSERT(std::ranges::any_of(std::as_const(chats), [](const ChatSession& chat) { return chat.id == "chat-3"; }));
	UAM_ASSERT_EQ(std::as_const(chats)[1].id, std::string("chat-1"));
	UAM_ASSERT(stamps() == before);

	chats[2].title = "Renamed";
	std::vector<std::uint64_t> after = stamps();
	UAM_ASSERT(after[2] > before[2] && after[0] == before[0] && after[1] == before[1] && after[3] == before[3]);
	// Looking for a chat leaves every stamp alone, whatever the list's constness; writing the found one stamps only that one.
	const auto position = std::ranges::find(chats, std::string("chat-1"), &ChatSession::id);
	UAM_ASSERT(position != chats.end() && stamps() == after);
	chats.Edit(*position).title = "Second";
	UAM_ASSERT(stamps()[1] > after[1] && stamps()[0] == after[0]);
	// Putting the list in another order writes no chat, and each keeps its own stamp.
	after = stamps();
	chats.Arrange([](std::vector<ChatSession>& items) { std::ranges::reverse(items); });
	UAM_ASSERT((stamps() == std::vector<std::uint64_t>{after[3], after[2], after[1], after[0]}));
	chats.Arrange([](std::vector<ChatSession>& items) { std::ranges::reverse(items); });
	for (ChatSession& chat : chats.EditAll()) chat.pinned = true;
	UAM_ASSERT(std::ranges::none_of(stamps(), [&after](std::uint64_t stamp) { return std::ranges::find(after, stamp) != after.end(); }));

	// Moving elements carries their stamps, so the ones behind an erased chat keep theirs; a copy is another chat.
	after = stamps();
	chats.erase(chats.begin());
	UAM_ASSERT((stamps() == std::vector<std::uint64_t>{after[1], after[2], after[3]}));
	const ChatSession copy = std::as_const(chats)[0];
	UAM_ASSERT(copy.change_stamp.value() > after[3]);
}

// Deleting or adding a chat checks the branch links of all chats. Only those whose links change count as changed.
UAM_TEST(BranchLinkRepairMarksOnlyTheChatsItChanges)
{
	uam::StampedElements<ChatSession> chats;
	for (const std::pair<const char*, const char*>& link : {std::pair{"root", ""}, {"middle", "root"}, {"leaf", "middle"}, {"other", ""}})
	{
		ChatSession chat;
		chat.id = link.first;
		chat.parent_chat_id = link.second;
		chats.push_back(std::move(chat));
	}
	ChatBranching::Normalize(chats);
	const auto stamp = [&chats](std::size_t index) { return std::as_const(chats)[index].change_stamp.value(); };
	const std::vector<std::uint64_t> before{stamp(0), stamp(1), stamp(2), stamp(3)};
	ChatBranching::Normalize(chats);
	ChatBranching::ReparentChildrenAfterDeletes(chats, {"middle"});
	UAM_ASSERT(stamp(0) == before[0] && stamp(1) == before[1] && stamp(3) == before[3]);
	UAM_ASSERT(stamp(2) > before[2]);
	UAM_ASSERT_EQ(std::as_const(chats)[2].parent_chat_id, std::string("root"));
	UAM_ASSERT_EQ(std::as_const(chats)[2].branch_root_chat_id, std::string("root"));
}

// A long transcript that grows at its end keeps what was derived from the messages before it.
UAM_TEST(RevisionedVectorKnowsWhichLeadingMessagesAreUnchanged)
{
	uam::RevisionedVector<Message> messages;
	for (int index = 0; index < 6; ++index) messages.push_back(Message{MessageRole::User, std::to_string(index)});
	const auto start = messages.position();
	UAM_ASSERT_EQ(messages.UnchangedPrefix(start), std::size_t{6});
	messages.back().content += " token";
	messages.back().content += " token";
	UAM_ASSERT_EQ(messages.UnchangedPrefix(start), std::size_t{5});
	messages.push_back(Message{MessageRole::Assistant, "reply"});
	const auto grown = messages.position();
	UAM_ASSERT_EQ(messages.UnchangedPrefix(start), std::size_t{5});
	messages[2].content = "edited";
	UAM_ASSERT_EQ(messages.UnchangedPrefix(start), std::size_t{2});
	UAM_ASSERT_EQ(messages.UnchangedPrefix(grown), std::size_t{2});
	// More openings than the list remembers one by one: the answer may only become more cautious, and the newest stay exact.
	const auto edited = messages.position();
	for (int index = 0; index < 20; ++index) messages.push_back(Message{MessageRole::Assistant, "burst"});
	const auto burst = messages.position();
	messages.back().content += "!";
	UAM_ASSERT(messages.UnchangedPrefix(edited) <= 7);
	UAM_ASSERT(messages.UnchangedPrefix(start) <= 2);
	UAM_ASSERT_EQ(messages.UnchangedPrefix(burst), messages.size() - 1);

	// A copy is written on its own, so an earlier state of the original says nothing about it.
	uam::RevisionedVector<Message> copy = messages;
	const auto original = messages.position();
	copy[0].content = "copy";
	UAM_ASSERT_EQ(copy.UnchangedPrefix(original), std::size_t{0});
	UAM_ASSERT_EQ(messages.UnchangedPrefix(original), messages.size());
	uam::RevisionedVector<Message> moved = std::move(messages);
	UAM_ASSERT_EQ(moved.UnchangedPrefix(original), moved.size());
	moved.clear();
	UAM_ASSERT_EQ(moved.UnchangedPrefix(original), std::size_t{0});
}

UAM_TEST(ChatDigestTableRecomputesOnlyTheChatsThatMoved)
{
	using Table = uam::ChatDigestTable;
	uam::StampedElements<ChatSession> chats;
	const auto add = [&chats](const std::string& id) -> ChatSession&
	{
		ChatSession chat;
		chat.id = id;
		chat.title = id;
		chats.push_back(std::move(chat));
		return chats.back();
	};
	for (int index = 0; index < 100; ++index) (void)add("chat-" + std::to_string(index));
	Table table;
	Table::TimePoint now{std::chrono::hours(1)};
	std::set<std::string> outside;
	std::vector<std::string> computed;
	const auto compute = [&](const ChatSession& chat, std::size_t) -> Table::Computed
	{
		computed.push_back(chat.id);
		return {std::hash<std::string>{}(chat.id + chat.title), !outside.contains(chat.id)};
	};
	const auto pass = [&](std::chrono::milliseconds elapsed = std::chrono::milliseconds(100))
	{
		now += elapsed;
		computed.clear();
		table.Align(std::as_const(chats).items(), now);
		table.Recompute(std::as_const(chats).items(), compute);
		return computed;
	};
	UAM_ASSERT_EQ(pass().size(), std::size_t{100});
	const std::uint64_t layout = table.Layout();
	// Filling the list opened every chat; a bounded number of them is looked at again until they settle.
	UAM_ASSERT_EQ(pass().size(), Table::kMaxSettlingChats);
	(void)pass(std::chrono::seconds(4));
	(void)pass(std::chrono::seconds(4));
	UAM_ASSERT(pass().empty());
	UAM_ASSERT_EQ(table.ReusedCount(), std::size_t{100});

	// One edit: that chat, again while it settles, then nothing.
	const std::uint64_t before = table.Digests()[40];
	chats[40].title = "Renamed";
	UAM_ASSERT((pass() == std::vector<std::string>{"chat-40"}));
	UAM_ASSERT(table.Digests()[40] != before);
	UAM_ASSERT((pass() == std::vector<std::string>{"chat-40"}));
	(void)pass(std::chrono::seconds(4));
	(void)pass(std::chrono::seconds(4));
	UAM_ASSERT(pass().empty());
	// A message appended through the transcript alone is seen as well.
	ChatSession& appended = chats[41];
	(void)pass();
	appended.messages.push_back(Message{MessageRole::User, "hello"});
	(void)pass();
	UAM_ASSERT(std::ranges::find(computed, "chat-41") != computed.end());
	UAM_ASSERT_EQ(table.Layout(), layout);

	// A chat whose summary read something outside it is never remembered; a marked one is computed once more.
	(void)pass(std::chrono::seconds(4));
	(void)pass(std::chrono::seconds(4));
	outside = {"chat-7"};
	now += std::chrono::milliseconds(100);
	computed.clear();
	table.Align(std::as_const(chats).items(), now);
	table.Mark("chat-7");
	table.Mark("chat-9");
	table.Mark("not-a-chat");
	table.Recompute(std::as_const(chats).items(), compute);
	UAM_ASSERT((computed == std::vector<std::string>{"chat-7", "chat-9"}));
	UAM_ASSERT((pass() == std::vector<std::string>{"chat-7"}));
	outside.clear();

	// Removing, moving and hiding change the layout and keep the digests of the chats that stay.
	const std::uint64_t kept = table.Digests()[60];
	chats.erase(chats.begin() + 10);
	(void)pass();
	UAM_ASSERT(table.Layout() != layout);
	UAM_ASSERT_EQ(table.Digests().size(), std::size_t{99});
	UAM_ASSERT_EQ(table.Digests()[59], kept);
	UAM_ASSERT(computed.size() <= 1);
	const std::uint64_t shorter = table.Layout();
	std::ranges::reverse(chats.EditAll());
	(void)pass();
	UAM_ASSERT(table.Layout() != shorter);
	UAM_ASSERT_EQ(table.Digests()[98 - 59], kept);
	const std::uint64_t reversed = table.Layout();
	chats[0].agent_run_id = "run";
	(void)pass();
	UAM_ASSERT(table.Layout() != reversed);
	UAM_ASSERT_EQ(table.Digests()[0], std::uint64_t{0});

	// A sub-agent chat follows its parent's memory level, so the parent's change reaches it.
	add("child").subagent_parent_chat_id = "chat-50";
	(void)pass();
	(void)pass(std::chrono::seconds(4));
	(void)pass(std::chrono::seconds(4));
	UAM_ASSERT(pass().empty());
	const auto parent = std::ranges::find(std::as_const(chats).items(), "chat-50", &ChatSession::id);
	chats.Edit(*parent).memory_level = "off";
	(void)pass();
	UAM_ASSERT((std::set<std::string>(computed.begin(), computed.end()) == std::set<std::string>{"child", "chat-50"}));

	// A write through a reference kept for longer than chats take to settle is what the check is for: it goes through the
	// list a slice at a time, repairs the digest and names the chat once.
	ChatSession& held = chats[70];
	for (int settle = 0; settle < 3; ++settle) (void)pass(std::chrono::seconds(4));
	held.title = "Written late";
	UAM_ASSERT(pass().empty());
	std::vector<std::string> diverged;
	int slices = 0;
	for (bool finished = false; !finished; ++slices)
	{
		(void)pass();
		finished = table.Verify(std::as_const(chats).items(), 1, 30, compute, [&](const ChatSession& chat) { diverged.push_back(chat.id); });
		UAM_ASSERT(computed.size() <= 30);
	}
	UAM_ASSERT_EQ(slices, 4);
	UAM_ASSERT((diverged == std::vector<std::string>{held.id}));
}

// On a large install a push looks only at the chats that changed, and checks what it reused a slice at a time.
// Opening a chat with a long history that was never read for memories has the window's thread read all of it once.
// Searching for one phrase after another took over a second for this one; a single pass takes a few hundredths.
UAM_TEST(PerformanceMemoryGateReadsALongHistoryInOnePass)
{
	TempDir temp("uam-memory-gate-long");
	uam::AppState app;
	app.data_root = temp.root / "data";
	app.settings.memory_idle_delay_seconds = 3600;
	ChatSession chat = ChatDomainService().CreateNewChat("", "gemini-cli");
	chat.workspace_directory = temp.root.string();
	chat.memory_level = uam::memory_levels::kBalanced;
	std::string text;
	while (text.size() < 16 * 1024) text += "The listing shows the next entries, their sizes and when each was written. ";
	for (int message = 0; message < 1024; ++message)
		chat.messages.push_back(Message{message % 2 == 0 ? MessageRole::User : MessageRole::Assistant, text});
	app.chats.push_back(std::move(chat));

	const std::chrono::steady_clock::time_point started = std::chrono::steady_clock::now();
	(void)MemoryService::ProcessDueMemoryWork(app);
	const double milliseconds = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - started).count();
	std::cout << "[TIMING] memory gate over " << 1024 * text.size() / 1024 / 1024 << " MiB of unread history=" << milliseconds << " ms\n";
	UAM_ASSERT(app.memory_idle_started_at_by_chat_id.contains(app.chats.front().id));
	UAM_ASSERT(milliseconds < 400.0);

	// A poll that is not asked to look for idle chats leaves a due one for the next that is.
	app.settings.memory_idle_delay_seconds = -1;
	(void)MemoryService::ProcessDueMemoryWork(app, false);
	UAM_ASSERT(app.memory_extraction_queue.empty() && app.memory_extraction_tasks.empty());
	(void)MemoryService::ProcessDueMemoryWork(app);
	UAM_ASSERT_EQ(app.memory_extraction_queue.size(), std::size_t{1});
	MemoryService::StopMemoryTasks(app);
}

// A poll that finds nothing to do opens only the chats that have a session, so nothing derived from the others is worked out again.
UAM_TEST(IdlePollLeavesTheOtherChatsUnopened)
{
	TempDir temp("uam-idle-poll");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, 60);
	for (ChatSession& chat : app.chats.EditAll()) chat.memory_level = uam::memory_levels::kOff;
	for (const std::size_t index : {std::size_t{1}, std::size_t{7}})
	{
		auto session = std::make_unique<uam::AcpSessionState>();
		session->chat_id = std::as_const(app.chats)[index].id;
		session->provider_id = std::as_const(app.chats)[index].provider_id;
		session->session_id = "idle-session-" + std::to_string(index);
		session->lifecycle_state = "stopped";
		app.acp_sessions.push_back(std::move(session));
	}
	app.execution_routing_service = std::make_shared<uam::ExecutionRoutingService>();
	uam::ComputerUseService computer_use;
	const auto poll = [&]
	{
		(void)uam::PollAllAcpSessions(app, nullptr);
		(void)uam::UamControlService::ProcessPendingRequests(app);
		(void)uam::AgentRunScheduler::Poll(app);
		(void)uam::FlushPendingChatSaves(app);
		(void)uam::PollAllCliTerminals(nullptr, app, true);
		app.execution_routing_next_poll_s = 0.0;
		(void)uam::PollExecutionRouting(app);
		(void)MemoryService::ProcessDueMemoryWork(app);
		(void)computer_use.PollInBackground(app);
		(void)ShellActionService::ProcessPendingRequests(app);
		ProviderCliCompatibilityService().Poll(app);
		(void)uam::RetryCompatibilityBlockedAcpModelDiscoveries(app);
	};
	for (int settle = 0; settle < 3; ++settle) poll();
	const auto stamps = [&app]
	{
		std::vector<std::uint64_t> values;
		for (const ChatSession& chat : app.chats)
			if (uam::FindAcpSessionForChat(std::as_const(app), chat.id) == nullptr) values.push_back(chat.change_stamp.value());
		return values;
	};
	const std::vector<std::uint64_t> before = stamps();
	UAM_ASSERT_EQ(before.size(), std::size_t{58});
	for (int tick = 0; tick < 5; ++tick) poll();
	UAM_ASSERT(stamps() == before);
}

// A chat is found by id wherever the list has put it since the last time someone asked.
UAM_TEST(ChatLookupFollowsMovedAndRemovedChats)
{
	uam::AppState app;
	const auto add = [&app](const std::string& id, const std::string& updated)
	{
		ChatSession chat;
		chat.id = id;
		chat.updated_at = updated;
		app.chats.push_back(std::move(chat));
	};
	add("first", "2026-01-01T00:00:00Z");
	add("second", "2026-03-01T00:00:00Z");
	add("third", "2026-02-01T00:00:00Z");
	const ChatDomainService chats;
	const auto require_places = [&]
	{
		for (std::size_t index = 0; index < app.chats.size(); ++index)
			UAM_ASSERT_EQ(chats.FindChatIndexById(app, " " + std::as_const(app.chats)[index].id + " "), static_cast<int>(index));
	};
	require_places();
	chats.SortChatsByRecent(app);
	UAM_ASSERT_EQ(std::as_const(app.chats).front().id, std::string("second"));
	require_places();
	app.chats.erase(app.chats.begin());
	UAM_ASSERT_EQ(chats.FindChatIndexById(app, "second"), -1);
	UAM_ASSERT(chats.FindChatById(std::as_const(app), "second") == nullptr);
	require_places();
	add("second", "2026-04-01T00:00:00Z");
	require_places();
	// A chat put in front moves every other one.
	app.chats.insert(app.chats.begin(), ChatSession{});
	app.chats.front().id = "fourth";
	require_places();
	UAM_ASSERT_EQ(chats.FindChatIndexById(app, ""), -1);
	UAM_ASSERT_EQ(chats.FindChatIndexById(app, "   "), -1);
	// Asking to read opens nothing; asking to write opens that chat only.
	const std::uint64_t second = std::as_const(app.chats)[3].change_stamp.value();
	const std::uint64_t third = std::as_const(app.chats)[1].change_stamp.value();
	UAM_ASSERT(chats.FindChatById(std::as_const(app), "second") == &std::as_const(app.chats)[3]);
	UAM_ASSERT_EQ(std::as_const(app.chats)[3].change_stamp.value(), second);
	UAM_ASSERT(chats.FindChatById(app, "second") != nullptr);
	UAM_ASSERT(std::as_const(app.chats)[3].change_stamp.value() != second);
	UAM_ASSERT_EQ(std::as_const(app.chats)[1].change_stamp.value(), third);
}

UAM_TEST(StatePushCostFollowsTheChatsThatChanged)
{
	const WithoutStateCacheVerification unverified;
	constexpr int kChats = 2000;
	FakeStatePushClock clock;
	FakePathProbeClock probe_clock;
	StatePatchObserver observer;
	TempDir temp("uam-push-cost-follows-changes");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, kChats);
	clock.Advance(std::chrono::seconds(10));
	uam::PushStateUpdate(nullptr, app);
	const auto settle = [&]
	{
		for (int step = 0; step < 100; ++step)
		{
			clock.Advance(std::chrono::milliseconds(100));
			UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
		}
		// Off the end of a check, so the next pushes trust what they remember.
		while (uam::CapPollDelayForDeferredStatePush(1000) != 1000)
		{
			clock.Advance(std::chrono::milliseconds(100));
			UAM_ASSERT(!uam::PushStateUpdateIfChanged(nullptr, app));
		}
	};
	settle();
	struct Work { std::size_t summaries, slices, catalogues, hashed; };
	const auto work = [&](bool expect_payload) -> Work
	{
		const Work before{uam::StateSerializer::ScannedChatSummaryCountForTests(), uam::StateSerializer::PushedSliceBuildCountForTests(),
		    uam::StateSerializer::CatalogSliceBuildCountForTests(), uam::StateSerializer::HashedTranscriptMessageCountForTests()};
		UAM_ASSERT_EQ(uam::PushStateUpdateIfChanged(nullptr, app), expect_payload);
		return {uam::StateSerializer::ScannedChatSummaryCountForTests() - before.summaries, uam::StateSerializer::PushedSliceBuildCountForTests() - before.slices,
		    uam::StateSerializer::CatalogSliceBuildCountForTests() - before.catalogues, uam::StateSerializer::HashedTranscriptMessageCountForTests() - before.hashed};
	};
	Work done = work(false);
	UAM_ASSERT_EQ(done.summaries, std::size_t{0});
	UAM_ASSERT_EQ(done.slices, std::size_t{0});
	UAM_ASSERT_EQ(done.catalogues, std::size_t{0});

	clock.Advance(std::chrono::milliseconds(110));
	app.chats[kChats - 1].title = "Renamed";
	done = work(true);
	UAM_ASSERT_EQ(done.summaries, std::size_t{1});
	UAM_ASSERT_EQ(done.slices, std::size_t{0});
	UAM_ASSERT_EQ(done.hashed, std::size_t{0});
	// A streamed token hashes the message it is appended to, not the transcript before it.
	clock.Advance(std::chrono::milliseconds(110));
	app.chats[4].messages.back().content += " token";
	done = work(true);
	UAM_ASSERT(done.summaries <= 2);
	UAM_ASSERT_EQ(done.hashed, std::size_t{1});
	// A renamed folder rebuilds the folders; a theme change rebuilds the settings and what is identified by them.
	clock.Advance(std::chrono::milliseconds(110));
	app.folders[3].title = "Renamed folder";
	done = work(true);
	UAM_ASSERT_EQ(done.slices, std::size_t{1});
	UAM_ASSERT(done.summaries <= 2);
	clock.Advance(std::chrono::milliseconds(110));
	app.settings.show_worktree_path_in_sidebar = !app.settings.show_worktree_path_in_sidebar;
	done = work(true);
	UAM_ASSERT(done.slices <= 2);
	UAM_ASSERT(done.summaries <= 2);

	// The check of 2,000 reused summaries is spread over pushes and still finds a write that bypassed its stamp, once.
	settle();
	ChatSession& held = app.chats[kChats - 5];
	settle();
	held.title = "Written through a kept reference";
	clock.Advance(std::chrono::milliseconds(110));
	UAM_ASSERT_EQ(work(false).summaries, std::size_t{0});
	const std::size_t divergences = uam::StateSerializer::CacheDivergenceCount();
	int pushes = 0;
	std::size_t most = 0;
	for (bool sent = false; !sent;)
	{
		UAM_ASSERT(++pushes < 60);
		clock.Advance(std::chrono::milliseconds(110));
		const std::size_t before = uam::StateSerializer::ScannedChatSummaryCountForTests();
		g_observed_state_patch.clear();
		sent = uam::PushStateUpdateIfChanged(nullptr, app);
		most = std::max(most, uam::StateSerializer::ScannedChatSummaryCountForTests() - before);
	}
	UAM_ASSERT(most > 0 && most <= 300);
	const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
	UAM_ASSERT_EQ(patch["chats"].size(), std::size_t{1});
	UAM_ASSERT_EQ(patch["chats"][0]["title"], std::string("Written through a kept reference"));
	settle();
	UAM_ASSERT_EQ(uam::StateSerializer::CacheDivergenceCount(), divergences + 1);
	++uam_test::g_expected_state_cache_divergences;
}

// What a push leaves out must equal what the page has: a slice that changed and changed back, across a full state, is sent.
UAM_TEST(StatePushSendsASliceThatReturnsToAnEarlierValueAfterAFullState)
{
	FakeStatePushClock clock;
	StatePatchObserver observer;
	TempDir temp("uam-slice-after-full-state");
	uam::AppState app;
	BuildLargeCatalogFixture(app, temp.root, 12);
	uam::PushStateUpdate(nullptr, app);
	clock.Advance(std::chrono::milliseconds(200));
	(void)uam::PushStateUpdateIfChanged(nullptr, app);
	const std::string title = app.folders[2].title;
	const std::string theme = app.settings.ui_theme;
	app.folders[2].title = "While away";
	app.settings.ui_theme = theme == "light" ? "dark" : "light";
	UAM_ASSERT(app.provider_model_catalog->RememberSuccessfulModels("claude-cli", nlohmann::json::array({{{"id", "fixture/away"}}}), app.folders[2].directory));
	uam::PushStateUpdate(nullptr, app);
	app.folders[2].title = title;
	app.settings.ui_theme = theme;
	clock.Advance(std::chrono::milliseconds(200));
	g_observed_state_patch.clear();
	UAM_ASSERT(uam::PushStateUpdateIfChanged(nullptr, app));
	const nlohmann::json patch = nlohmann::json::parse(g_observed_state_patch)["data"];
	UAM_ASSERT_EQ(patch["folders"][2]["title"], title);
	UAM_ASSERT(patch.contains("settings"));
	UAM_ASSERT(!patch.contains("shellActions"));
}

namespace
{
	/// <summary>Bytes of prompt text UAM wrapped around the typed prompt: every request string holding it, minus the prompt itself.</summary>
	std::size_t AddedPromptText(const nlohmann::json& value, std::string_view typed)
	{
		if (value.is_string())
		{
			const std::string& text = value.get_ref<const std::string&>();
			return text.find(typed) == std::string::npos ? 0 : text.size() - typed.size();
		}
		std::size_t added = 0;
		if (value.is_structured())
			for (const nlohmann::json& child : value) added += AddedPromptText(child, typed);
		return added;
	}
}

// Report-only schema exposure through production session setup. Bytes / 4 is only a schema-size
// estimate: provider discovery, caching, tokenization and billing are not measured here.
UAM_TEST(PerformanceSuiteUamRequestOverhead)
{
	const nlohmann::json control_tools = uam::UamControlService::ToolDefinitionsForTests();
	const nlohmann::json computer_tools = uam::computer_use::ToolDefinitionsForTests();
	UAM_ASSERT(!control_tools.empty() && !computer_tools.empty());
	std::cout << "[SIZE] uam-control full catalogue: " << control_tools.dump().size() << " bytes, " << control_tools.size() << " tools\n";
	std::cout << "[SIZE] computer-use full catalogue: " << computer_tools.dump().size() << " bytes, " << computer_tools.size() << " tools\n";
	for (const char* provider : {"claude-cli", "codex-cli", "gemini-cli", "opencode-cli", "copilot-cli", "antigravity-cli"})
	{
		if (!ProviderRuntimeRegistry::IsEnabledRuntimeId(provider)) continue;
		uam::AcpSessionState prompt_session;
		prompt_session.session_id = "perf-suite-session";
		ChatSession prompt_chat;
		prompt_chat.id = "perf-suite-chat";
		prompt_chat.provider_id = provider;
		std::string method;
		const nlohmann::json request = ProviderRuntimeRegistry::ResolveById(provider).OnAcpBuildPrompt(prompt_session, 1, "hello", prompt_chat, method);
		std::cout << "[SIZE] " << provider << " hello prompt text added: " << AddedPromptText(request, "hello") << " bytes\n";
		for (const std::string context : {"local_root", "ssh_root", "read_only_agent", "child_without_delegates", "temporary_side_chat", "goal_reviewer"})
		{
			TempDir temp("uam-performance-tool-exposure");
			uam::AppState app;
			app.data_root = temp.root;
			// A real selected agent with no delegates also lets CLI View exercise the child gate.
			fs::create_directories(temp.root / "agents");
			UAM_ASSERT(uam::io::WriteTextFile(temp.root / "agents" / "worker.md",
			    "---\nversion: 1\nname: worker\ndescription: Fixture worker\nmode: subagent\nworkspaceAccess: write\nskills: []\ndelegates: []\n---\nInspect.\n"));
			ChatSession root = ChatDomainService().CreateNewChat("", provider);
			root.id = "exposure-root";
			root.uam_control_enabled = true;
			root.execution_host_id = context == "ssh_root" ? "fixture-ssh" : "local";
			app.chats.push_back(root);
			if (context == "child_without_delegates")
			{
				ChatSession child = root;
				child.id = "exposure-child";
				child.agent_run_id = "exposure-run";
				child.uam_agent_id = "worker";
				app.chats.push_back(std::move(child));
				AgentRun run;
				run.id = "exposure-run";
				run.root_chat_id = root.id;
				run.transcript_chat_id = app.chats.back().id;
				run.status = "running";
				app.agent_runs.push_back(std::move(run));
			}
			ChatSession& chat = app.chats.back();
			if (context == "temporary_side_chat") chat.temporary_parent_chat_id = "fixture-parent";
			if (context == "read_only_agent") chat.uam_agent_id = "plan";
			auto session = std::make_unique<uam::AcpSessionState>();
			session->chat_id = chat.id;
			session->provider_id = provider;
			session->running = true;
			session->active_uam_agent_id = chat.uam_agent_id;
			session->active_uam_agent_workspace_access = context == "read_only_agent" ? "read" : "write";
			session->goal_review_turn = context == "goal_reviewer";
			app.acp_sessions.push_back(std::move(session));
			std::string error;
			UAM_ASSERT(uam::UamControlService::Initialize(app, &error));
			struct Shutdown
			{
				uam::AppState& app;
				~Shutdown() { uam::UamControlService::Shutdown(app); }
			} shutdown{app};
			nlohmann::json setup{{"params", {{"mcpServers", nlohmann::json::array()}}}};
			UAM_ASSERT(uam::UamControlService::AppendSessionMcpServer(app, *app.acp_sessions.back(), chat, "session/new", setup, &error));
			UAM_ASSERT_EQ(setup["params"]["mcpServers"].size(), std::size_t{1});
			const auto measure = [&](std::string_view view, const nlohmann::json& server)
			{
				const auto tools = uam::UamControlService::ToolDefinitionsForTests(uam::UamControlService::HiddenToolsForTests(server));
				const auto has = [&](std::string_view name) {
					return std::ranges::any_of(tools, [&](const nlohmann::json& tool) { return tool.value("name", "") == name; });
				};
				if (context == "goal_reviewer") UAM_ASSERT(tools.empty());
				if (context == "ssh_root" || context == "read_only_agent" || !UAM_ENABLE_COMPUTER_USE) UAM_ASSERT(!has("computer_use_request"));
				if (context == "read_only_agent") UAM_ASSERT(!has("goal_create") && !has("agent_cancel") && !has("chat_create"));
				// Read-only insight tools stay listed wherever any UAM tool is.
				if (context != "goal_reviewer") UAM_ASSERT(has("usage_report") && has("worktree_status"));
				// Recall reads nothing on an SSH host, so memory_search is offered only locally.
				if (context != "goal_reviewer") UAM_ASSERT(has("memory_search") == (context != "ssh_root"));
				if (context == "child_without_delegates") UAM_ASSERT(!has("agent_list") && !has("agent_delegate") && !has("agent_wait"));
				if (context == "temporary_side_chat") UAM_ASSERT(!has("pr_watch") && !has("pr_unwatch") && !has("schedule") && !has("notify") && !has("secret_request"));
				if (view == "cli") UAM_ASSERT(!has("agent_wait") && !has("html_view_preview") && !has("html_view_publish"));
				std::cout << "[SIZE] " << provider << " " << view << " " << context << " uam-control exposure: " << tools.dump().size() << " bytes, " << tools.size() << " tools\n";
			};
			measure("structured", setup["params"]["mcpServers"].back());
			if (context == "goal_reviewer")
			{
				// Goal-review turns have no terminal counterpart; do not fabricate a zero-schema CLI measurement.
				std::cout << "[SIZE] " << provider << " cli " << context << " status: unsupported (structured-only reviewer)\n";
				continue;
			}
			app.cli_terminals.push_back(std::make_unique<uam::CliTerminalState>());
			nlohmann::json server;
			UAM_ASSERT(uam::UamControlService::PrepareTerminalMcpServer(app, *app.cli_terminals.back(), chat, server, error));
			UAM_ASSERT(server.is_object());
			measure("cli", server);
		}
	}
}
