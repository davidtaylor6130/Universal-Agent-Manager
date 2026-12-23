#include "cef/uam_query_handler.h"
#include "cef/uam_query_handler_internal.h"
#include "cef/uam_query_handler_async.h"

#include "app/memory_library_service.h"
#include "app/chat_search_service.h"
#include "app/memory_service.h"
#include "cef/cef_push.h"
#include "common/chat/chat_repository.h"
#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/range_utils.h"
#include "common/utils/string_utils.h"

#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <vector>

// ---------------------------------------------------------------------------
// Memory handlers (entries, search, scan) 
// ---------------------------------------------------------------------------

using namespace uam::query_handler_internal;
using namespace uam::query_handler_async;

namespace
{
	std::vector<std::string> SearchTokens(const std::string& query)
	{
		std::istringstream in(uam::strings::ToLowerAscii(uam::strings::Trim(query)));
		std::vector<std::string> tokens;
		std::string token;
		while (in >> token)
		{
			tokens.push_back(token);
		}
		return tokens;
	}
} // namespace

void UamQueryHandler::HandleSearchChatMessages(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::shared_ptr<std::atomic<std::uint64_t>> generation = m_searchGeneration;
	const std::uint64_t owner = ++*generation;
	const std::vector<std::string> tokens = SearchTokens(payload.value("query", ""));
	const std::filesystem::path data_root = m_app.data_root;
	const std::string request_id = payload.value("requestId", "");
	nlohmann::json result;
	result["chatIds"] = nlohmann::json::array();
	result["hits"] = nlohmann::json::array();
	if (!request_id.empty())
	{
		result["requestId"] = request_id;
	}
	if (tokens.empty())
	{
		cb->Success(result.dump());
		return;
	}

	RunAsyncCefQuery(m_asyncLifetime, cb,
	    [data_root, tokens, request_id, generation, owner]()
	    {
		    std::optional<nlohmann::json> result = uam::SearchSavedChatMessages(data_root, tokens, [generation, owner]() { return generation->load() != owner; });
		    if (!result) return AsyncFailure(409, "Search was superseded by a newer query.");
		    if (!request_id.empty()) (*result)["requestId"] = request_id;
		    return AsyncSuccess(std::move(*result));
	    },
	    [this, data_root, generation, owner](AsyncCefResult& response)
	    {
		    if (generation->load() != owner || m_app.data_root != data_root)
			    response = AsyncFailure(409, "Search was superseded by a newer query.");
	    }, TID_FILE_USER_VISIBLE);
}

void UamQueryHandler::HandleListMemoryEntries(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	MemoryLibraryService::Scope scope;
	std::string error;
	if (!MemoryLibraryService::ResolveScope(m_app, payload.value("scopeType", "global"), payload.value("folderId", ""), scope, &error))
	{
		cb->Failure(400, FailureDetailOrFallback(error, "Failed to resolve memory scope."));
		return;
	}
	const std::string request_id = payload.value("requestId", "");
	const std::size_t remote_workspace_count = scope.remote_scopes.size() + scope.unavailable.size();
	// The combined view asks for this computer's memories first, so they never wait for an SSH host.
	if (payload.value("localOnly", false)) { scope.remote_scopes.clear(); scope.unavailable.clear(); }
	CefRefPtr<CefTaskRunner> runner;
	if (scope.remote_host) runner = SlowQueryRunner(scope.remote_host->id);
	else if (!scope.remote_scopes.empty()) runner = SlowQueryRunner("memory");
	std::stop_token stop_token;
	if (!scope.remote_scopes.empty())
	{
		m_memoryListStop.request_stop();
		m_memoryListStop = std::stop_source{};
		stop_token = m_memoryListStop.get_token();
	}

	RunAsyncCefQuery(runner, m_asyncLifetime, cb,
	                 [scope, request_id, remote_workspace_count, stop_token]()
	                 {
		                 std::string error;
		                 std::vector<MemoryLibraryService::Failure> failures;
		                 const std::vector<MemoryLibraryService::Entry> entries = MemoryLibraryService::ListEntries(scope, &error, &failures, stop_token);
		                 if (stop_token.stop_requested()) return AsyncFailure(409, "A newer memory request replaced this one.");
		                 if (!error.empty())
		                 {
			                 return AsyncFailure(500, error);
		                 }

		                 nlohmann::json scope_json;
		                 scope_json["scopeType"] = scope.scope_type;
		                 scope_json["folderId"] = scope.folder_id;
		                 scope_json["label"] = scope.label;
		                 scope_json["rootPath"] = scope.remote_host ? scope.remote_workspace + "/.UAM" : uam::strings::NonEmptyOrFallback(uam::paths::Utf8PathString(scope.root_path), "Global and project memory roots");
		                 scope_json["rootCount"] = scope.roots.size();

		                 nlohmann::json response;
		                 response["scope"] = std::move(scope_json);
		                 response["remoteWorkspaceCount"] = remote_workspace_count;
		                 response["failures"] = nlohmann::json::array();
		                 for (const MemoryLibraryService::Failure& failure : failures)
			                 response["failures"].push_back({{"scopeType", failure.scope_type}, {"folderId", failure.folder_id}, {"label", failure.label}, {"error", failure.error}});
		                 response["entries"] = nlohmann::json::array();
		                 for (const MemoryLibraryService::Entry& entry : entries)
		                 {
			                 response["entries"].push_back({
			                     {"id", entry.id},
			                     {"title", entry.title},
			                     {"category", entry.category},
			                     {"scope", entry.scope},
			                     {"confidence", entry.confidence},
			                     {"sourceChatId", entry.source_chat_id},
			                     {"lastObserved", entry.last_observed},
			                     {"occurrenceCount", entry.occurrence_count},
			                     {"preview", entry.preview},
			                     {"filePath", uam::paths::Utf8PathString(entry.file_path)},
			                     {"scopeType", entry.scope_type},
			                     {"folderId", entry.folder_id},
			                     {"scopeLabel", entry.scope_label},
			                     {"rootPath", uam::paths::Utf8PathString(entry.root_path)},
			                 });
		                 }
		                 return AsyncSuccess(WithOptionalRequestId(std::move(response), request_id));
	                 });
}

void UamQueryHandler::HandleReadMemoryEntry(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	MemoryLibraryService::Scope scope;
	std::string error;
	if (!MemoryLibraryService::ResolveScope(m_app, payload.value("scopeType", "global"), payload.value("folderId", ""), scope, &error))
	{
		cb->Failure(400, FailureDetailOrFallback(error, "Failed to resolve memory scope."));
		return;
	}
	const std::string entry_id = payload.value("entryId", "");
	if (entry_id.empty())
	{
		cb->Failure(400, "A memory entry ID is required.");
		return;
	}
	const std::string request_id = payload.value("requestId", "");
	// An SSH host that does not answer must not hold up the saved-file reads that share the default lane.
	const bool remote = scope.remote_host || entry_id.starts_with("remote:");
	RunAsyncCefQuery(remote ? SlowQueryRunner(scope.remote_host ? scope.remote_host->id : std::string("memory-entry")) : nullptr, m_asyncLifetime, cb,
	    [scope, entry_id, request_id]()
	    {
		    std::string content;
		    std::string error;
		    if (!MemoryLibraryService::ReadEntryContent(scope, entry_id, content, &error))
			    return AsyncFailure(404, FailureDetailOrFallback(error, "Failed to read memory entry."));
		    nlohmann::json response{{"content", std::move(content)}};
		    return AsyncSuccess(WithOptionalRequestId(std::move(response), request_id));
	    });
}

void UamQueryHandler::HandleCreateMemoryEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	const std::string requested_scope_type = payload.value("scopeType", "global");
	const std::string requested_folder_id = payload.value("folderId", "");
	std::string concrete_scope_type = requested_scope_type;
	std::string concrete_folder_id = requested_folder_id;
	if (uam::strings::Trim(requested_scope_type) == "all")
	{
		concrete_scope_type = payload.value("targetScopeType", "");
		concrete_folder_id = payload.value("targetFolderId", "");
		if (uam::strings::IsBlank(concrete_scope_type))
		{
			cb->Failure(400, "A target memory scope is required.");
			return;
		}
	}

	MemoryLibraryService::Scope scope;
	std::string error;
	if (!MemoryLibraryService::ResolveScope(m_app, concrete_scope_type, concrete_folder_id, scope, &error))
	{
		cb->Failure(400, FailureDetailOrFallback(error, "Failed to resolve memory scope."));
		return;
	}

	MemoryLibraryService::Draft draft;
	draft.category = payload.value("category", "");
	draft.title = payload.value("title", "");
	draft.memory = payload.value("memory", "");
	draft.evidence = payload.value("evidence", "");
	draft.confidence = payload.value("confidence", "medium");
	draft.source_chat_id = payload.value("sourceChatId", "");

	// An SSH scope asks its host, which may not answer for 45 seconds: never on the UI thread (#870).
	const auto create = [scope, draft]()
	{
		MemoryLibraryService::Entry created;
		std::string error;
		if (!MemoryLibraryService::CreateEntry(scope, draft, &created, &error))
			return AsyncFailure(400, FailureDetailOrFallback(error, "Failed to create memory entry."));
		nlohmann::json response;
		response["id"] = created.id;
		response["title"] = created.title;
		response["category"] = created.category;
		response["scope"] = created.scope;
		response["confidence"] = created.confidence;
		response["sourceChatId"] = created.source_chat_id;
		response["lastObserved"] = created.last_observed;
		response["occurrenceCount"] = created.occurrence_count;
		response["preview"] = created.preview;
		response["filePath"] = uam::paths::Utf8PathString(created.file_path);
		response["scopeType"] = created.scope_type;
		response["folderId"] = created.folder_id;
		response["scopeLabel"] = created.scope_label;
		response["rootPath"] = uam::paths::Utf8PathString(created.root_path);
		return AsyncSuccess(std::move(response));
	};
	const auto changed = [this, browser](AsyncCefResult& result)
	{
		if (!result.ok) return;
		MemoryService::RefreshMemoryActivityAsync(m_app);
		uam::PushStateUpdateIfChanged(browser, m_app);
	};
	if (scope.remote_host)
	{
		RunAsyncCefQuery(SlowQueryRunner(scope.remote_host->id), m_asyncLifetime, cb, create, changed);
		return;
	}
	AsyncCefResult result = create();
	CompleteAsyncCefQuery(cb, result, changed);
}

void UamQueryHandler::HandleDeleteMemoryEntry(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	MemoryLibraryService::Scope scope;
	std::string error;
	if (!MemoryLibraryService::ResolveScope(m_app, payload.value("scopeType", "global"), payload.value("folderId", ""), scope, &error))
	{
		cb->Failure(400, FailureDetailOrFallback(error, "Failed to resolve memory scope."));
		return;
	}

	const std::string entry_id = payload.value("entryId", "");
	const auto remove = [scope, entry_id]()
	{
		std::string error;
		if (!MemoryLibraryService::DeleteEntry(scope, entry_id, &error))
			return AsyncFailure(404, FailureDetailOrFallback(error, "Failed to delete memory entry."));
		return AsyncSuccess(nlohmann::json::object());
	};
	const auto changed = [this, browser](AsyncCefResult& result)
	{
		if (!result.ok) return;
		MemoryService::RefreshMemoryActivityAsync(m_app);
		uam::PushStateUpdateIfChanged(browser, m_app);
	};
	// An SSH entry is deleted on its host, which may not answer for 45 seconds (#870), and a local one also leaves every
	// installed setup copy: neither runs on the UI thread.
	const bool remote = scope.remote_host || (scope.scope_type == "all" && entry_id.starts_with("remote:"));
	RunAsyncCefQuery(remote ? SlowQueryRunner(scope.remote_host ? scope.remote_host->id : std::string("memory-entry")) : nullptr, m_asyncLifetime, cb, remove, changed);
}

void UamQueryHandler::HandleOpenMemoryRoot(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	MemoryLibraryService::Scope scope;
	std::string error;
	if (!MemoryLibraryService::ResolveScope(m_app, payload.value("scopeType", "global"), payload.value("folderId", ""), scope, &error))
	{
		cb->Failure(400, FailureDetailOrFallback(error, "Failed to resolve memory scope."));
		return;
	}
	if (scope.remote_host)
	{
		cb->Failure(400, "Use this host's SSH terminal to open its memory files.");
		return;
	}
	if (scope.scope_type == "all")
	{
		cb->Failure(400, "The all-memory view has several folders; reveal a memory entry instead.");
		return;
	}

	if (!MemoryService::EnsureMemoryLayout(scope.root_path))
	{
		cb->Failure(500, "Failed to create memory root.");
		return;
	}

	if (!PlatformServicesFactory::Instance().file_dialog_service.OpenFolderInFileManager(scope.root_path, &error))
	{
		cb->Failure(500, FailureDetailOrFallback(error, "Failed to open memory root."));
		return;
	}

	cb->Success("{}");
}

void UamQueryHandler::HandleRevealMemoryEntry(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	MemoryLibraryService::Scope scope;
	std::string error;
	if (!MemoryLibraryService::ResolveScope(m_app, payload.value("scopeType", "global"), payload.value("folderId", ""), scope, &error))
	{
		cb->Failure(400, FailureDetailOrFallback(error, "Failed to resolve memory scope."));
		return;
	}

	const std::string entry_id = payload.value("entryId", "");
	if (entry_id.empty())
	{
		cb->Failure(400, "Memory entry id is required.");
		return;
	}

	if (scope.remote_host || entry_id.starts_with("remote:"))
	{
		cb->Failure(400, "Use this host's SSH terminal to open its memory files.");
		return;
	}
	// Revealing a local entry does not need to contact unrelated SSH hosts.
	scope.remote_scopes.clear();
	const std::vector<MemoryLibraryService::Entry> entries = MemoryLibraryService::ListEntries(scope, &error);
	if (!error.empty())
	{
		cb->Failure(500, error);
		return;
	}

	for (const MemoryLibraryService::Entry& entry : entries)
	{
		if (entry.id != entry_id)
		{
			continue;
		}

		if (!PlatformServicesFactory::Instance().file_dialog_service.RevealPathInFileManager(entry.file_path, &error))
		{
			cb->Failure(500, FailureDetailOrFallback(error, "Failed to reveal memory file."));
			return;
		}

		cb->Success("{}");
		return;
	}

	cb->Failure(404, "Memory entry not found.");
}


void UamQueryHandler::HandleListMemoryScanCandidates(CefRefPtr<CefBrowser> /*browser*/, const nlohmann::json& /*payload*/, CefRefPtr<Callback> cb)
{
	const std::vector<MemoryService::ManualScanCandidate> candidates = MemoryService::ListManualScanCandidates(m_app);
	nlohmann::json response;
	response["candidates"] = nlohmann::json::array();
	for (const MemoryService::ManualScanCandidate& candidate : candidates)
	{
		response["candidates"].push_back({
		    {"chatId", candidate.chat_id},
		    {"title", candidate.title},
		    {"folderId", candidate.folder_id},
		    {"folderTitle", candidate.folder_title},
		    {"providerId", candidate.provider_id},
		    {"messageCount", candidate.message_count},
		    {"memoryEnabled", candidate.memory_enabled},
		    {"memoryLevel", candidate.memory_level},
		    {"memoryLastProcessedAt", candidate.memory_last_processed_at},
		    {"alreadyFullyProcessed", candidate.already_fully_processed},
		});
	}
	cb->Success(response.dump());
}

void UamQueryHandler::HandleScanCurrentChats(CefRefPtr<CefBrowser> browser, const nlohmann::json& payload, CefRefPtr<Callback> cb)
{
	std::vector<std::string> chat_ids = uam::nlohmann_json::TrimmedStringArrayField(payload, "chatIds");
	if (chat_ids.empty() && uam::nlohmann_json::FindArrayField(payload, "chatIds") == nullptr)
	{
		cb->Failure(400, "chatIds is required.");
		return;
	}

	std::string error;
	int queued_count = 0;
	if (!MemoryService::QueueManualScan(m_app, chat_ids, &queued_count, &error))
	{
		cb->Failure(409, FailureDetailOrFallback(error, "No chats were queued for memory scanning."));
		return;
	}

	uam::PushStateUpdateIfChanged(browser, m_app);
	nlohmann::json response;
	response["queuedCount"] = queued_count;
	cb->Success(response.dump());
}
