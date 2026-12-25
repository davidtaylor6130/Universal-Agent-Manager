#include "common/config/execution_host_config.h"
#include "common/utils/hash_utils.h"
#include "remote/runner_client.h"
#include "app/memory_library_service.h"

#include "app/chat_domain_service.h"
#include "app/memory_service.h"
#include "common/provider/provider_setup_copies.h"
#include "common/memory/memory_categories.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/platform/platform_services.h"
#include "common/utils/io_utils.h"
#include "common/utils/parse_utils.h"
#include "common/utils/sensitive_text.h"
#include "common/utils/string_utils.h"
#include "common/utils/time_utils.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <thread>
#include <utility>

namespace fs = std::filesystem;

namespace
{
	std::string CanonicalRootKey(const fs::path& root)
	{
		return uam::paths::Utf8PathString(uam::paths::NormalizeExistingPath(root));
	}
	std::string WorkspaceLabel(const fs::path& workspace_root, const ChatSession& chat)
	{
		const std::string filename = uam::paths::Utf8PathString(workspace_root.filename());
		const std::string fallback = uam::strings::NonEmptyOrFallback(filename, "Project memory");
		return uam::strings::TrimOrFallback(chat.title, fallback);
	}
	fs::path FolderWorkspaceRoot(const ChatFolder& folder)
	{
		return PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(uam::strings::Trim(folder.directory));
	}
	void SetError(std::string* error_out, std::string_view message)
	{
		if (error_out != nullptr)
		{
			error_out->assign(message);
		}
	}
	void ClearError(std::string* error_out)
	{
		if (error_out != nullptr)
		{
			error_out->clear();
		}
	}
	void AddUniqueMemoryLibraryRoot(std::vector<MemoryLibraryService::Root>& roots,
	                                std::set<std::string>& seen,
	                                std::string scope_type,
	                                std::string folder_id,
	                                std::string label,
	                                const fs::path& root_path)
	{
		if (root_path.empty())
		{
			return;
		}

		const std::string key = CanonicalRootKey(root_path);
		if (!seen.insert(key).second)
		{
			return;
		}

		MemoryLibraryService::Root root;
		root.scope_type = std::move(scope_type);
		root.folder_id = std::move(folder_id);
		root.label = uam::strings::TrimOrFallback(label, "Project memory");
		root.root_path = root_path;
		roots.push_back(std::move(root));
	}
	std::vector<MemoryLibraryService::Root> CollectAllMemoryRoots(const uam::AppState& app)
	{
		std::vector<MemoryLibraryService::Root> roots;
		std::set<std::string> seen;

		if (!app.data_root.empty())
		{
			AddUniqueMemoryLibraryRoot(roots, seen, "global", "", "Global memory", MemoryService::GlobalMemoryRoot(app.data_root));
		}

		for (const ChatFolder& folder : app.folders)
		{
			if (!uam::paths::IsControllerLocalWorkspace(folder))
			{
				continue;
			}
			const fs::path workspace_root = FolderWorkspaceRoot(folder);
			if (workspace_root.empty())
			{
				continue;
			}
			AddUniqueMemoryLibraryRoot(roots, seen, "folder", folder.id, uam::strings::TrimOrFallback(folder.title, "Project memory"), MemoryService::LocalMemoryRoot(workspace_root));
		}

		for (const ChatSession& chat : app.chats)
		{
			const ChatFolder* folder = uam::paths::FindWorkspaceFolderById(app, chat.folder_id);
			if (uam::strings::IsBlank(chat.workspace_directory) &&
			    !uam::paths::HasGitWorktreeDirectory(chat) &&
			    (folder == nullptr || uam::strings::IsBlank(folder->directory)))
			{
				continue;
			}
			const fs::path workspace_root = uam::paths::ResolveControllerWorkspaceRootPath(app, chat);
			if (workspace_root.empty())
			{
				continue;
			}
			AddUniqueMemoryLibraryRoot(roots, seen, "folder", chat.folder_id, WorkspaceLabel(workspace_root, chat), MemoryService::LocalMemoryRoot(workspace_root));
		}

		return roots;
	}
}

bool MemoryLibraryService::ResolveScope(const uam::AppState& app, std::string_view scope_type, std::string_view folder_id, Scope& out_scope, std::string* error_out)
{
	ClearError(error_out);
	out_scope = Scope{};
	out_scope.data_root = app.data_root;
	const std::string normalized_scope = uam::strings::TrimAndLowerAscii(scope_type);
	if (normalized_scope == "all")
	{
		out_scope.scope_type = "all";
		out_scope.folder_id.clear();
		out_scope.label = "All memory";
		out_scope.root_path.clear();
		out_scope.roots = CollectAllMemoryRoots(app);
		for (const ChatFolder& folder : app.folders)
		{
			if (uam::paths::IsControllerLocalWorkspace(folder)) continue;
			Scope remote;
			std::string remote_error;
			if (ResolveScope(app, "folder", folder.id, remote, &remote_error)) out_scope.remote_scopes.push_back(std::move(remote));
			else out_scope.unavailable.push_back({"folder", folder.id, uam::strings::TrimOrFallback(folder.title, "Project memory"), std::move(remote_error)});
		}
		return true;
	}

	if (normalized_scope == "global")
	{
		out_scope.scope_type = "global";
		out_scope.folder_id.clear();
		out_scope.label = "Global memory";
		out_scope.root_path = MemoryService::GlobalMemoryRoot(app.data_root);
		out_scope.roots = {Root{"global", "", out_scope.label, out_scope.root_path}};
		return true;
	}

	if (normalized_scope == "folder" || normalized_scope == "local")
	{
		const std::string normalized_folder_id = uam::strings::Trim(folder_id);
		const ChatFolder* folder = ChatDomainService().FindFolderById(app, normalized_folder_id);
		if (folder == nullptr)
		{
			SetError(error_out, "Folder not found.");
			return false;
		}
		if (!uam::paths::IsControllerLocalWorkspace(*folder))
		{
			const ExecutionHost* host = uam::execution_hosts::Find(app.settings.execution_hosts, folder->execution_host_id);
			if (host == nullptr) { SetError(error_out, "The project's SSH host no longer exists."); return false; }
			out_scope.scope_type = "folder";
			out_scope.folder_id = folder->id;
			out_scope.label = uam::strings::TrimOrFallback(folder->title, "Project memory") + " · " + host->label;
			out_scope.remote_host = *host;
			out_scope.remote_workspace = folder->directory;
			return true;
		}

		const fs::path workspace_root = FolderWorkspaceRoot(*folder);
		if (workspace_root.empty())
		{
			SetError(error_out, "Folder has no workspace directory.");
			return false;
		}

		out_scope.scope_type = "folder";
		out_scope.folder_id = folder->id;
		out_scope.label = uam::strings::TrimOrFallback(folder->title, "Project memory");
		out_scope.root_path = MemoryService::LocalMemoryRoot(workspace_root);
		out_scope.roots = {Root{"folder", folder->id, out_scope.label, out_scope.root_path}};
		return true;
	}

	SetError(error_out, "Unsupported memory scope.");
	return false;
}


namespace
{
	std::unique_ptr<uam::remote::RunnerClient> MemoryClient(const MemoryLibraryService::Scope& scope)
	{
		const ExecutionHost& host = *scope.remote_host;
		return std::make_unique<uam::remote::RunnerClient>(PlatformServicesFactory::Instance().process_service,
		    host);
	}
	std::string RemoteMemoryPrefix(const MemoryLibraryService::Scope& scope)
	{
		return "remote:" + uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(scope.remote_host->id + "\n" + scope.folder_id)) + ":";
	}
	void SetRemoteEntryScope(const MemoryLibraryService::Scope& scope, MemoryLibraryService::Entry& entry)
	{
		entry.scope_type = "folder"; entry.folder_id = scope.folder_id; entry.scope_label = scope.label;
		entry.root_path = uam::paths::PathFromUtf8(scope.remote_workspace + "/.UAM");
		entry.file_path = entry.root_path / uam::paths::PathFromUtf8(entry.id);
	}

	/// <summary>Lists every SSH workspace over one connection per host, a few hosts at a time, so an unreachable host costs only its own workspaces and one wait.</summary>
	void ListRemoteScopes(const std::vector<MemoryLibraryService::Scope>& scopes, std::vector<MemoryLibraryService::Entry>& entries,
	    std::vector<MemoryLibraryService::Failure>& failures, std::stop_token stop_token)
	{
		struct Outcome
		{
			std::vector<MemoryLibraryService::Entry> entries;
			std::string error;
		};
		std::map<std::string, std::vector<std::size_t>> by_host;
		for (std::size_t index = 0; index < scopes.size(); ++index) by_host[scopes[index].remote_host->id].push_back(index);
		std::vector<std::vector<std::size_t>> hosts;
		for (auto& [id, members] : by_host) hosts.push_back(std::move(members));
		std::vector<Outcome> outcomes(scopes.size());
		std::atomic<std::size_t> next{0};
		const auto list_hosts = [&]()
		{
			for (std::size_t host = next++; host < hosts.size(); host = next++)
			{
				std::string connection_error;
				try
				{
					const std::unique_ptr<uam::remote::RunnerClient> client = MemoryClient(scopes[hosts[host].front()]);
					for (const std::size_t index : hosts[host])
					{
						Outcome& outcome = outcomes[index];
						if (connection_error.empty() && !client->IsConnected() && !client->Connect(&connection_error, stop_token) && connection_error.empty())
							connection_error = "The SSH host could not be reached.";
						if (!connection_error.empty()) { outcome.error = connection_error; continue; }
						if (!client->ListMemoryEntries(uam::paths::PathFromUtf8(scopes[index].remote_workspace), outcome.entries, &outcome.error, stop_token) && outcome.error.empty())
							outcome.error = "The workspace's memory could not be read.";
					}
				}
				catch (const std::exception& exception)
				{
					for (const std::size_t index : hosts[host])
						if (outcomes[index].entries.empty()) outcomes[index].error = exception.what();
				}
			}
		};
		constexpr std::size_t kConcurrentHosts = 4;
		{
			std::vector<std::jthread> workers;
			for (std::size_t worker = 1; worker < std::min(hosts.size(), kConcurrentHosts); ++worker) workers.emplace_back(list_hosts);
			list_hosts();
		}
		for (std::size_t index = 0; index < scopes.size(); ++index)
		{
			const MemoryLibraryService::Scope& scope = scopes[index];
			if (!outcomes[index].error.empty())
			{
				failures.push_back({"folder", scope.folder_id, scope.label, uam::strings::ReplaceInvalidUtf8(std::move(outcomes[index].error))});
				continue;
			}
			for (MemoryLibraryService::Entry& entry : outcomes[index].entries)
			{
				SetRemoteEntryScope(scope, entry);
				entry.id = RemoteMemoryPrefix(scope) + entry.id;
				entries.push_back(std::move(entry));
			}
		}
	}
}

std::vector<MemoryLibraryService::Entry> MemoryLibraryService::ListEntries(const Scope& scope, std::string* error_out, std::vector<Failure>* failures_out, std::stop_token stop_token)
{
	ClearError(error_out);
	if (scope.remote_host)
	{
		std::vector<Entry> entries;
		if (!MemoryClient(scope)->ListMemoryEntries(uam::paths::PathFromUtf8(scope.remote_workspace), entries, error_out, stop_token)) return {};
		for (Entry& entry : entries) SetRemoteEntryScope(scope, entry);
		return entries;
	}
	if (scope.scope_type != "all") return MemoryLibraryStore::ListEntries(scope, error_out);
	std::vector<Failure> failures = scope.unavailable;
	std::vector<Entry> entries;
	if (!scope.roots.empty()) entries = MemoryLibraryStore::ListEntries(scope, nullptr, &failures);
	ListRemoteScopes(scope.remote_scopes, entries, failures, stop_token);
	if (failures_out != nullptr) *failures_out = std::move(failures);
	return entries;
}

bool MemoryLibraryService::ReadEntryContent(const Scope& scope, std::string_view entry_id, std::string& content_out, std::string* error_out)
{
	ClearError(error_out);
	content_out.clear();
	if (scope.scope_type == "all" && entry_id.starts_with("remote:"))
	{
		for (const Scope& remote : scope.remote_scopes)
		{
			const std::string prefix = RemoteMemoryPrefix(remote);
			if (entry_id.starts_with(prefix)) return ReadEntryContent(remote, entry_id.substr(prefix.size()), content_out, error_out);
		}
		SetError(error_out, "The memory entry's SSH workspace no longer exists.");
		return false;
	}
	// Only the owning scope is listed: a local entry must not depend on SSH hosts being reachable.
	std::vector<Entry> entries;
	if (scope.remote_host) entries = ListEntries(scope, error_out);
	else if (scope.scope_type == "all")
	{
		std::vector<Failure> other_locations;
		entries = MemoryLibraryStore::ListEntries(scope, nullptr, &other_locations);
	}
	else entries = MemoryLibraryStore::ListEntries(scope, error_out);
	if (error_out != nullptr && !error_out->empty()) return false;
	const auto found = std::ranges::find(entries, entry_id, &Entry::id);
	if (found == entries.end())
	{
		SetError(error_out, "Memory entry is not available in this library scope.");
		return false;
	}
	if (found->file_path.empty())
	{
		SetError(error_out, "Memory entry has no readable file path.");
		return false;
	}

	std::string text;
	if (scope.remote_host)
	{
		if (!MemoryClient(scope)->ReadTextFile(found->file_path, text, error_out)) return false;
	}
	else if (!uam::io::TryReadTextFile(found->file_path, text))
	{
		SetError(error_out, "Memory entry could not be read.");
		return false;
	}
	text = uam::strings::ReplaceInvalidUtf8(std::move(text));
	std::istringstream input(text);
	std::string line;
	bool in_memory = false;
	std::vector<std::string> body_lines;
	while (std::getline(input, line))
	{
		if (!in_memory)
		{
			if (uam::strings::Trim(line) == "## Memory") in_memory = true;
			continue;
		}
		if (uam::strings::StartsWith(uam::strings::Trim(line), "## ")) break;
		body_lines.push_back(line);
	}
	if (!in_memory)
	{
		SetError(error_out, "Memory entry has no Memory section.");
		return false;
	}
	// The writer separates the body from the next heading with blank lines; they are not part of the memory.
	while (!body_lines.empty() && uam::strings::Trim(body_lines.back()).empty()) body_lines.pop_back();
	content_out = uam::strings::Join(body_lines, "\n");
	return true;
}
bool MemoryLibraryService::CreateEntry(const Scope& scope, const Draft& draft, Entry* created, std::string* error_out)
{
	if (!scope.remote_host) return MemoryLibraryStore::CreateEntry(scope, draft, created, error_out);
	Entry entry;
	if (!MemoryClient(scope)->CreateMemoryEntry(uam::paths::PathFromUtf8(scope.remote_workspace), draft, entry, error_out)) return false;
	SetRemoteEntryScope(scope, entry);
	if (created != nullptr) *created = std::move(entry);
	return true;
}
bool MemoryLibraryService::DeleteEntry(const Scope& scope, std::string_view id, std::string* error_out)
{
	if (scope.remote_host) return MemoryClient(scope)->DeleteMemoryEntry(uam::paths::PathFromUtf8(scope.remote_workspace), id, error_out);
	if (scope.scope_type == "all" && id.starts_with("remote:"))
	{
		for (const Scope& remote : scope.remote_scopes)
		{
			const std::string prefix = RemoteMemoryPrefix(remote);
			if (id.starts_with(prefix)) return DeleteEntry(remote, id.substr(prefix.size()), error_out);
		}
		SetError(error_out, "The memory entry's SSH workspace no longer exists."); return false;
	}
	fs::path deleted;
	if (!MemoryLibraryStore::DeleteEntry(scope, id, error_out, &deleted)) return false;
	if (scope.data_root.empty()) return true;
	// Providers read memories from installed setup copies, so the memory leaves those now, not when a copy is next replaced.
	const fs::path global_root = MemoryService::GlobalMemoryRoot(scope.data_root);
	std::vector<Root> roots = scope.roots;
	roots.push_back(Root{scope.scope_type, scope.folder_id, scope.label, scope.root_path});
	for (const Root& root : roots)
	{
		const std::optional<fs::path> relative = root.root_path.empty() ? std::nullopt : uam::paths::RelativePathIfInsideRoot(root.root_path, deleted);
		if (!relative) continue;
		(void)uam::provider_setup_copies::RemoveMemory(scope.data_root, root.root_path == global_root ? "global" : "workspace", root.root_path, uam::paths::PortablePathString(*relative));
		break;
	}
	return true;
}
