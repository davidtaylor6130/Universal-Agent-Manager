#pragma once
#include "common/state/app_state.h"
#include "common/memory/memory_library_store.h"

#include <stop_token>

class MemoryLibraryService : public MemoryLibraryStore
{
public:
	struct Scope : MemoryLibraryStore::Scope
	{
		std::optional<ExecutionHost> remote_host;
		std::string remote_workspace;
		std::vector<Scope> remote_scopes;
		/// Workspaces of the combined view that could not even be asked, such as one whose SSH host was removed.
		std::vector<Failure> unavailable;
		/// The local data folder, whose installed setup copies must lose a deleted memory too.
		std::filesystem::path data_root;
	};
	static bool ResolveScope(const uam::AppState& app, std::string_view scope_type, std::string_view folder_id, Scope& out_scope, std::string* error_out = nullptr);
	/// <summary>Lists one location, or every location for "all". There an unreadable location is reported in failures_out and never hides the others; error_out is then unused.</summary>
	static std::vector<Entry> ListEntries(const Scope& scope, std::string* error_out = nullptr, std::vector<Failure>* failures_out = nullptr, std::stop_token stop_token = {});
	static bool ReadEntryContent(const Scope& scope, std::string_view entry_id, std::string& content_out, std::string* error_out = nullptr);
	static bool CreateEntry(const Scope& scope, const Draft& draft, Entry* created_entry = nullptr, std::string* error_out = nullptr);
	static bool DeleteEntry(const Scope& scope, std::string_view entry_id, std::string* error_out = nullptr);
};
