#pragma once

#include "common/config/execution_host_config.h"
#include "common/provider/provider_ids.h"
#include "common/paths/workspace_file_reader.h"
#include "common/provider/gemini_history_journal.h"
#include "common/provider/gemini_history_paths.h"
#include "common/utils/env_utils.h"
#include "common/utils/hash_utils.h"
#include "common/utils/string_utils.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <optional>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace uam::remote::native_history
{
	inline constexpr std::size_t kMaxSnapshotBytes = 64 * 1024 * 1024;
	inline constexpr std::size_t kChunkBytes = 128 * 1024;
	inline constexpr std::size_t kMaxSnapshots = 2;
	// Shown to the user when a read stops at kMaxSnapshotBytes.
	inline constexpr const char* kSnapshotTooLargeError = "This native history is over the 64 MiB read limit, so it was not loaded and saved history is unchanged.";
	struct Snapshot
	{
		std::string provider;
		std::string session_id;
		std::string agent_id;
		std::string workspace;
		std::string text;
		std::string workspace_yaml;
		std::string fingerprint;
		std::chrono::steady_clock::time_point expires;
		bool ready = false;
	};

	inline const char* Platform()
	{
#if defined(_WIN32)
		return "windows";
#elif defined(__APPLE__)
		return "macos";
#else
		return "linux";
#endif
	}
	inline bool SameWorkspace(std::string_view first, std::string_view second)
	{
		return execution_hosts::RemotePathsMatch(execution_hosts::IsAbsoluteRemotePath("windows", first) && execution_hosts::IsAbsoluteRemotePath("windows", second) ? "windows" : Platform(), first, second);
	}
	inline bool SafeId(std::string_view id)
	{
		return !id.empty() && id.size() <= 128 && id != "." && id != ".." && id.front() != '-' &&
		    std::ranges::all_of(id, [](unsigned char ch) { return strings::IsAsciiAlnum(ch) || ch == '-' || ch == '_'; });
	}
	inline std::string Fingerprint(const Snapshot& snapshot)
	{
		std::uint64_t digest = hashing::kFnv1a64OffsetBasis;
		for (std::string_view field : {std::string_view(snapshot.provider), std::string_view(snapshot.session_id), std::string_view(snapshot.agent_id), std::string_view(snapshot.workspace), std::string_view(snapshot.text), std::string_view(snapshot.workspace_yaml)})
			hashing::UpdateFnv1a64WithSeparator(digest, field);
		return hashing::Hex64Padded(digest);
	}
	// `error` receives the size refusal for reads that fail the whole snapshot; optional reads leave it null.
	inline std::optional<std::string> Read(const std::filesystem::path& root, const std::filesystem::path& path, std::size_t limit, std::string* error = nullptr)
	{
		auto file = workspace_files::Read(root, paths::Utf8PathString(path), true, limit);
		if (file.too_large && error) *error = kSnapshotTooLargeError;
		if (!file.ok || file.text.find('\0') != std::string::npos) return std::nullopt;
		return std::move(file.text);
	}
	inline std::string String(const nlohmann::json& value, const char* key)
	{
		const auto field = value.find(key);
		return field != value.end() && field->is_string() ? field->get<std::string>() : std::string{};
	}
	// Claude Code files a session under its workspace path with every character but ASCII letters and digits replaced by
	// a dash. It counts UTF-16 code units, so an accented letter is one dash and an emoji is two, whatever their UTF-8 size.
	inline std::string ClaudeProjectName(std::string_view workspace)
	{
		std::string name;
		for (std::size_t index = 0; index < workspace.size();)
		{
			const unsigned char lead = static_cast<unsigned char>(workspace[index++]);
			if (strings::IsAsciiAlnum(lead)) { name.push_back(static_cast<char>(lead)); continue; }
			name.push_back('-');
			std::size_t trailing = lead >= 0xF0 && lead < 0xF8 ? 3 : lead >= 0xE0 && lead < 0xF0 ? 2 : lead >= 0xC2 && lead < 0xE0 ? 1 : 0;
			if (trailing == 3) name.push_back('-');
			for (; trailing > 0 && index < workspace.size() && (static_cast<unsigned char>(workspace[index]) & 0xC0) == 0x80; --trailing) ++index;
		}
		return name;
	}
	// Claude records its current folder on every row and keeps the session where it began, even after a later cd.
	// The first conversation row naming a folder therefore proves the workspace; every row must still name this session.
	inline bool ClaudeIdentity(const std::string& text, const std::string& id, const std::string& workspace, std::string& recorded)
	{
		std::istringstream input(text);
		std::string line;
		bool conversation = false;
		while (std::getline(input, line))
		{
			if (strings::IsBlank(line)) continue;
			const auto row = nlohmann::json::parse(line, nullptr, false);
			if (!row.is_object()) return false;
			const std::string session = String(row, "sessionId");
			if (!session.empty() && session != id) return false;
			const std::string type = String(row, "type");
			if (type != "user" && type != "assistant") continue;
			conversation = true;
			const std::string cwd = String(row, "cwd");
			if (!cwd.empty() && recorded.empty())
			{
				if (!SameWorkspace(cwd, workspace)) return false;
				recorded = cwd;
			}
		}
		return conversation && !recorded.empty();
	}
	inline bool CopilotIdentity(const std::string& text, const std::string& id, const std::string& workspace, std::string& recorded)
	{
		std::istringstream input(text);
		std::string line;
		while (std::getline(input, line))
		{
			if (strings::IsBlank(line)) continue;
			const auto row = nlohmann::json::parse(line, nullptr, false);
			if (!row.is_object()) return false;
			if (String(row, "type") != "session.start") continue;
			const auto data = row.find("data");
			if (data == row.end() || !data->is_object() || String(*data, "sessionId") != id) return false;
			const auto context = data->find("context");
			if (context == data->end() || !context->is_object()) return false;
			recorded = String(*context, "cwd");
			return !recorded.empty() && SameWorkspace(recorded, workspace);
		}
		return false;
	}
	// As ClaudeIdentity: a sub-agent that starts in the parent's workspace stays its child after a later cd.
	inline bool ClaudeChildIdentity(const std::string& text, const std::string& parent, const std::string& agent, const std::string& workspace)
	{
		std::istringstream input(text);
		std::string line;
		bool conversation = false, owned_workspace = false;
		while (std::getline(input, line))
		{
			if (strings::IsBlank(line)) continue;
			const auto row = nlohmann::json::parse(line, nullptr, false);
			if (!row.is_object()) return false;
			if ((!String(row, "sessionId").empty() && String(row, "sessionId") != parent) ||
			    (!String(row, "agentId").empty() && String(row, "agentId") != agent)) return false;
			if (String(row, "type") != "user" && String(row, "type") != "assistant") continue;
			if (String(row, "sessionId") != parent || String(row, "agentId") != agent ||
			    !row.contains("isSidechain") || !row["isSidechain"].is_boolean() || !row["isSidechain"].get<bool>()) return false;
			conversation = true;
			const std::string cwd = String(row, "cwd");
			if (!cwd.empty() && !owned_workspace) { if (!SameWorkspace(cwd, workspace)) return false; owned_workspace = true; }
		}
		return conversation && owned_workspace;
	}
	inline bool GeminiChildDocumentIdentity(const nlohmann::json& row, const std::string& parent, const std::string& agent, const std::string& workspace)
	{
		if (!row.is_object() || String(row, "sessionId") != agent || String(row, "kind") != "subagent") return false;
		if (const auto recorded_parent = row.find("parentSessionId"); recorded_parent != row.end() &&
		    (!recorded_parent->is_string() || *recorded_parent != parent)) return false;
		const auto directories = row.find("directories");
		return directories != row.end() && directories->is_array() && std::ranges::any_of(*directories, [&](const auto& value)
		{
			return value.is_string() && SameWorkspace(value.template get<std::string>(), workspace);
		});
	}
	inline bool GeminiChildIdentity(const std::string& text, const std::string& parent, const std::string& agent, const std::string& workspace)
	{
		const auto metadata = gemini::ReadHistoryMetadata(text);
		return metadata && GeminiChildDocumentIdentity(*metadata, parent, agent, workspace);
	}

	// Discovery is shared by bounded SSH snapshots and uncapped local streaming.
	// The visitor owns reading/attestation and cannot widen the selected filename.
	template <typename Visitor>
	inline bool VisitGeminiParentFiles(const std::string& id, const std::string& workspace, Visitor&& visitor, std::stop_token stop_token = {})
	{
		if (!SafeId(id) || !execution_hosts::IsAbsoluteRemotePath(Platform(), workspace) || stop_token.stop_requested()) return false;
		const auto discovery = gemini::DiscoverHistoryProjectsWithDiagnostics(stop_token, 4096);
		if (!discovery.CanReadWorkspace(workspace) || stop_token.stop_requested()) return false;
		for (const auto& project : discovery.projects)
		{
			if (stop_token.stop_requested()) return false;
			if (!SameWorkspace(project.workspace, workspace)) continue;
			std::error_code files_error;
			std::size_t files = 0;
			for (std::filesystem::directory_iterator file(project.root / project.relative / "chats", files_error), files_end; !files_error && file != files_end; file.increment(files_error))
			{
				if (stop_token.stop_requested() || ++files > 4096) return false;
				const auto extension = file->path().extension();
				if ((extension != ".json" && extension != ".jsonl") || !file->is_regular_file(files_error) || file->is_symlink(files_error)) continue;
				auto current_sibling = file->path(); current_sibling += "l";
				if (extension == ".json" && std::filesystem::exists(current_sibling, files_error)) continue;
				const std::string filename = paths::Utf8PathString(file->path().filename());
				const std::string suffix = extension.string();
				if (filename != id + suffix && !(filename.starts_with("session-") && filename.ends_with("-" + id.substr(0, 8) + suffix))) continue;
				if (!visitor(project.root, project.relative / "chats" / file->path().filename())) return false;
			}
			if (files_error) return false;
		}
		return !stop_token.stop_requested();
	}

	inline std::optional<std::filesystem::path> GeminiFileInsideRoot(const std::filesystem::path& root, const std::filesystem::path& relative)
	{
		return gemini::HistoryFileInProject(root, relative);
	}

	inline constexpr std::size_t kMaxGeminiChildren = 200;
	inline constexpr std::size_t kMaxGeminiChildScan = 4096;
	inline constexpr std::size_t kMaxGeminiChildPreviewBytes = 200;
	struct GeminiChild
	{
		std::string agent_id;
		std::string preview;
		std::string started_at;
		std::string updated_at;
		std::size_t messages = 0;
	};
	struct GeminiChildListing
	{
		std::vector<GeminiChild> children;
		std::size_t unreadable = 0;
		bool truncated = false;
	};
	inline bool IsGeminiSessionContextRow(const nlohmann::json& row, std::size_t ordinal)
	{
		if (ordinal != 0 || String(row, "id") != gemini::kSessionContextRowId || String(row, "type") != "user") return false;
		const auto content = row.find("content");
		if (content == row.end() || !content->is_array() || content->size() != 1) return false;
		const auto& part = content->front();
		if (!part.is_object() || part.size() != 1 || !part.contains("text") || !part["text"].is_string()) return false;
		const auto& value = part["text"].get_ref<const std::string&>();
		return value.starts_with(gemini::kSessionContextOpening) && value.ends_with(gemini::kSessionContextClosing);
	}
	inline std::string GeminiRowText(const nlohmann::json& row)
	{
		const auto content = row.find("content");
		if (content == row.end()) return {};
		if (content->is_string()) return content->get<std::string>();
		std::string text;
		if (content->is_array())
			for (const auto& part : *content)
				if (part.is_object() && part.contains("text") && part["text"].is_string())
				{
					if (!text.empty()) text += ' ';
					text += part["text"].get_ref<const std::string&>();
				}
		return text;
	}
	// The preview helps the user choose a row; it never selects or correlates a child.
	inline bool SummarizeGeminiChild(const nlohmann::json& document, GeminiChild& child)
	{
		const auto messages = document.find("messages");
		if (messages == document.end() || !messages->is_array()) return false;
		std::size_t ordinal = 0;
		for (const auto& row : *messages)
		{
			const std::size_t position = ordinal++;
			if (!row.is_object() || IsGeminiSessionContextRow(row, position)) continue;
			const std::string type = String(row, "type");
			if (type != "user" && type != "gemini") continue;
			++child.messages;
			if (type == "user" && child.preview.empty()) child.preview = std::string(strings::Utf8Prefix(strings::Trim(GeminiRowText(row)), kMaxGeminiChildPreviewBytes));
		}
		child.started_at = std::string(strings::Utf8Prefix(String(document, "startTime"), 64));
		child.updated_at = std::string(strings::Utf8Prefix(String(document, "lastUpdated"), 64));
		return child.messages > 0;
	}
	// Gemini CLI files a subagent as chats/<parent id>/<child id>.jsonl and records no parent in
	// its header, so ownership is this directory under the attested parent plus each journal
	// naming itself, kind subagent and this workspace. Titles and times never select a child.
	inline bool ListGeminiChildren(const std::string& parent, const std::string& workspace, GeminiChildListing& result, std::string& error, std::stop_token stop_token = {}, std::uintmax_t parent_max_bytes = 0)
	{
		result = {};
		error = "The exact native history is unavailable or its workspace identity does not match.";
		bool claimed = false;
		const bool visited = VisitGeminiParentFiles(parent, workspace, [&](const auto& root, const auto& parent_file)
		{
			const auto parent_path = GeminiFileInsideRoot(root, parent_file);
			if (!parent_path) return false;
			std::error_code size_error;
			if (parent_max_bytes > 0 && std::filesystem::file_size(*parent_path, size_error) > parent_max_bytes && !size_error) { error = kSnapshotTooLargeError; return false; }
			const auto metadata = gemini::ReadHistoryDocumentFile(*parent_path, parent_max_bytes, false, stop_token);
			if (!metadata || String(*metadata, "sessionId") != parent) return true;
			if (claimed) { error = "More than one native Gemini transcript claims this exact identity."; return false; }
			claimed = true;
			const auto directory_relative = parent_file.parent_path() / parent;
			const auto directory = gemini::HistoryDirectoryInProject(root, directory_relative);
			if (!directory) return true;
			struct Candidate { std::filesystem::path name; std::filesystem::file_time_type changed; std::uintmax_t bytes; };
			std::vector<Candidate> candidates;
			std::error_code scan_error;
			std::size_t scanned = 0;
			for (std::filesystem::directory_iterator file(*directory, scan_error), end; !scan_error && file != end; file.increment(scan_error))
			{
				if (stop_token.stop_requested()) return false;
				if (++scanned > kMaxGeminiChildScan) { result.truncated = true; break; }
				std::error_code entry_error;
				const auto extension = file->path().extension();
				if ((extension != ".json" && extension != ".jsonl") || !file->is_regular_file(entry_error) || file->is_symlink(entry_error)) continue;
				if (!SafeId(paths::Utf8PathString(file->path().stem()))) continue;
				auto current_sibling = file->path(); current_sibling += "l";
				if (extension == ".json" && std::filesystem::exists(current_sibling, entry_error)) continue;
				const auto bytes = file->file_size(entry_error);
				if (entry_error) { ++result.unreadable; continue; }
				candidates.push_back({file->path().filename(), file->last_write_time(entry_error), bytes});
			}
			if (scan_error) return false;
			std::ranges::sort(candidates, [](const Candidate& left, const Candidate& right) { return left.changed != right.changed ? left.changed > right.changed : left.name < right.name; });
			std::size_t total = 0;
			for (const auto& candidate : candidates)
			{
				if (stop_token.stop_requested()) return false;
				if (result.children.size() >= kMaxGeminiChildren) { result.truncated = true; break; }
				if (candidate.bytes > kMaxSnapshotBytes) { ++result.unreadable; continue; }
				if (candidate.bytes > kMaxSnapshotBytes - total) { result.truncated = true; break; }
				total += static_cast<std::size_t>(candidate.bytes);
				GeminiChild child;
				child.agent_id = paths::Utf8PathString(candidate.name.stem());
				const auto child_path = GeminiFileInsideRoot(root, directory_relative / candidate.name);
				auto document = child_path ? gemini::ReadHistoryDocumentFile(*child_path, kMaxSnapshotBytes, true, stop_token) : std::nullopt;
				if (stop_token.stop_requested()) return false;
				if (!document || !GeminiChildDocumentIdentity(*document, parent, child.agent_id, workspace)) { ++result.unreadable; continue; }
				if (SummarizeGeminiChild(*document, child)) result.children.push_back(std::move(child));
			}
			return true;
		}, stop_token);
		if (!visited || !claimed) return false;
		error.clear();
		return true;
	}
	inline constexpr std::size_t kMaxListedSessions = 200;
	inline constexpr std::size_t kMaxSessionScan = 4096;
	// A listing reads at most this much in all, each row it parses is at most kMaxListedRowBytes, and it ends
	// by kSessionListingSeconds, well inside the 60 seconds the desktop waits; what it skipped makes it truncated.
	inline constexpr std::uintmax_t kMaxSessionListingBytes = 4 * kMaxSnapshotBytes;
	inline constexpr std::size_t kMaxListedRowBytes = 1024 * 1024;
	inline constexpr int kSessionListingSeconds = 40;
	struct SessionListing
	{
		std::vector<std::string> session_ids;
		std::vector<std::int64_t> changed_at; // Each session file's last write in epoch seconds; 0 when it is unknown.
		bool truncated = false;
	};
	// Reads one line of at most `limit` bytes; a longer line is consumed to its end and reported as too long.
	inline bool ReadBoundedLine(std::istream& input, std::string& line, std::size_t limit, bool& too_long, std::uintmax_t& consumed)
	{
		line.clear();
		too_long = false;
		std::streambuf* buffer = input.rdbuf();
		bool any = false;
		for (int value = buffer->sbumpc(); value != std::char_traits<char>::eof(); value = buffer->sbumpc())
		{
			any = true;
			++consumed;
			if (value == '\n') return true;
			if (line.size() < limit) line.push_back(static_cast<char>(value));
			else too_long = true;
		}
		return any;
	}
	// Names the root sessions one provider stored for this workspace, newest first. Only file names and the
	// provider's own workspace record select a row; the controller reads each through Load, which attests it.
	// Cancellation returns false; the time or byte bound returns what was found, marked truncated.
	inline bool ListSessions(const std::string& provider, const std::string& workspace, SessionListing& result, std::string& error, std::stop_token stop_token = {},
	    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max())
	{
		result = {};
		error = "This provider's native sessions cannot be listed.";
		if (!execution_hosts::IsAbsoluteRemotePath(Platform(), workspace)) return false;
		struct Found { std::string id; std::filesystem::file_time_type changed; };
		std::vector<Found> found;
		std::unordered_set<std::string> seen;
		std::uintmax_t budget = kMaxSessionListingBytes;
		const auto add = [&](std::string id, const std::filesystem::path& file)
		{
			std::error_code time_error;
			const auto changed = std::filesystem::last_write_time(file, time_error);
			if (SafeId(id) && seen.insert(id).second) found.push_back({std::move(id), time_error ? std::filesystem::file_time_type{} : changed});
		};
		// Spends `bytes` of the listing's read budget; false once the budget or time is used up.
		const auto spend = [&](std::uintmax_t bytes)
		{
			if (bytes > budget || std::chrono::steady_clock::now() >= deadline) { result.truncated = true; return false; }
			budget -= bytes;
			return true;
		};
		// The first conversation row of a journal, read a bounded line at a time.
		const auto first_row = [&](const std::filesystem::path& file, std::size_t max_lines, const auto& accept)
		{
			std::ifstream input(file, std::ios::binary);
			std::string line;
			bool too_long = false;
			for (std::size_t lines = 0; lines < max_lines && !stop_token.stop_requested(); ++lines)
			{
				std::uintmax_t consumed = 0;
				if (!ReadBoundedLine(input, line, kMaxListedRowBytes, too_long, consumed) || !spend(consumed)) return;
				if (too_long) continue;
				const auto row = nlohmann::json::parse(line, nullptr, false);
				if (row.is_object() && accept(row)) return;
			}
		};
		const auto home = env::GetUserHomePath();
		std::size_t scanned = 0;
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		if (provider == uam::provider_ids::kClaudeCli)
		{
			if (!home || !home->is_absolute()) return false;
			const auto directory = env::GetTrimmedPath("CLAUDE_CONFIG_DIR").value_or(*home / ".claude") / "projects" / ClaudeProjectName(workspace);
			std::error_code scan_error;
			for (std::filesystem::directory_iterator file(directory, scan_error), end; !scan_error && file != end && !result.truncated; file.increment(scan_error))
			{
				if (stop_token.stop_requested()) return false;
				if (++scanned > kMaxSessionScan) { result.truncated = true; break; }
				std::error_code entry_error;
				if (file->path().extension() != ".jsonl" || !file->is_regular_file(entry_error) || file->is_symlink(entry_error)) continue;
				const std::string stem = paths::Utf8PathString(file->path().stem());
				// Older Claude Code kept sub-agent sidechains beside the session as agent-<id>.jsonl; they are no roots.
				if (stem.starts_with("agent-") || !SafeId(stem)) continue;
				// A file without a conversation row in this workspace (a summary-only file, say) is not offered.
				first_row(file->path(), std::numeric_limits<std::size_t>::max(), [&](const nlohmann::json& row)
				{
					if (String(row, "type") != "user" && String(row, "type") != "assistant") return false;
					if (String(row, "sessionId") == stem && !String(row, "cwd").empty() && SameWorkspace(String(row, "cwd"), workspace)) add(stem, file->path());
					return true;
				});
			}
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		if (provider == uam::provider_ids::kGeminiCli)
		{
			const auto discovery = gemini::DiscoverHistoryProjectsWithDiagnostics(stop_token, kMaxSessionScan);
			// A workspace no Gemini project claims has no sessions; one claimed twice is not read, as Load refuses it.
			if (discovery.Fatal()) return false;
			for (const auto& project : discovery.projects)
			{
				if (stop_token.stop_requested()) return false;
				if (result.truncated) break;
				if (!SameWorkspace(project.workspace, workspace) || !discovery.CanReadWorkspace(project.workspace)) continue;
				std::error_code files_error;
				for (std::filesystem::directory_iterator file(project.root / project.relative / "chats", files_error), files_end; !files_error && file != files_end && !result.truncated; file.increment(files_error))
				{
					if (stop_token.stop_requested()) return false;
					if (++scanned > kMaxSessionScan) { result.truncated = true; break; }
					std::error_code entry_error;
					const auto extension = file->path().extension();
					if ((extension != ".json" && extension != ".jsonl") || !file->is_regular_file(entry_error) || file->is_symlink(entry_error)) continue;
					auto current_sibling = file->path(); current_sibling += "l";
					if (extension == ".json" && std::filesystem::exists(current_sibling, entry_error)) continue;
					const auto bytes = file->file_size(entry_error);
					if (entry_error || bytes > kMaxSnapshotBytes || !spend(bytes)) continue;
					const auto path = GeminiFileInsideRoot(project.root, project.relative / "chats" / file->path().filename());
					const auto document = path ? gemini::ReadHistoryDocumentFile(*path, kMaxSnapshotBytes, true, stop_token) : std::nullopt;
					// A subagent journal sits in its parent's folder; one found at this level is still never a root.
					// A session with no conversation yet is not offered.
					GeminiChild summary;
					if (document && document->is_object() && String(*document, "kind") != "subagent" && SummarizeGeminiChild(*document, summary)) add(String(*document, "sessionId"), file->path());
				}
			}
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
		if (provider == uam::provider_ids::kCopilotCli)
		{
			if (!home || !home->is_absolute()) return false;
			const auto root = env::GetTrimmedPath("COPILOT_HOME").value_or(*home / ".copilot") / "session-state";
			std::error_code scan_error;
			for (std::filesystem::directory_iterator entry(root, scan_error), end; !scan_error && entry != end && !result.truncated; entry.increment(scan_error))
			{
				if (stop_token.stop_requested()) return false;
				if (++scanned > kMaxSessionScan) { result.truncated = true; break; }
				std::error_code entry_error;
				const std::string id = paths::Utf8PathString(entry->path().filename());
				const auto events = entry->path() / "events.jsonl";
				if (!SafeId(id) || !entry->is_directory(entry_error) || entry->is_symlink(entry_error) ||
				    !std::filesystem::is_regular_file(events, entry_error) || std::filesystem::is_symlink(events, entry_error)) continue;
				// The session.start event leads the journal and names its working directory.
				first_row(events, 16, [&](const nlohmann::json& row)
				{
					if (String(row, "type") != "session.start") return false;
					const auto data = row.find("data");
					if (data != row.end() && data->is_object() && String(*data, "sessionId") == id)
					{
						const auto context = data->find("context");
						if (context != data->end() && context->is_object() && SameWorkspace(String(*context, "cwd"), workspace)) add(id, events);
					}
					return true;
				});
			}
		}
		else
#endif
		{ (void)home; (void)scanned; (void)add; (void)spend; (void)first_row; return false; }
		if (stop_token.stop_requested()) return false;
		std::ranges::sort(found, [](const Found& left, const Found& right) { return left.changed != right.changed ? left.changed > right.changed : left.id < right.id; });
		if (found.size() > kMaxListedSessions) { found.resize(kMaxListedSessions); result.truncated = true; }
		// Every supported compiler can take the age of a file; not all convert a file time to a calendar time.
		const auto file_now = std::filesystem::file_time_type::clock::now();
		const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch());
		for (Found& row : found)
		{
			result.session_ids.push_back(std::move(row.id));
			result.changed_at.push_back(row.changed == std::filesystem::file_time_type{} ? 0 : (now - std::chrono::floor<std::chrono::seconds>(file_now - row.changed)).count());
		}
		error.clear();
		return true;
	}
	inline bool Load(const std::string& provider, const std::string& id, const std::string& workspace, Snapshot& result, std::string& error, const std::string& agent_id = {})
	{
		result = {};
		error = "The exact native history is unavailable or its workspace identity does not match.";
		if (!SafeId(id) || (!agent_id.empty() && (!SafeId(agent_id) || (provider != uam::provider_ids::kClaudeCli && provider != uam::provider_ids::kGeminiCli))) || !execution_hosts::IsAbsoluteRemotePath(Platform(), workspace)) return false;
		const auto home = env::GetUserHomePath();
		if (provider != uam::provider_ids::kGeminiCli && (!home || !home->is_absolute())) return false;
		result.provider = provider; result.session_id = id; result.agent_id = agent_id;
#if UAM_ENABLE_RUNTIME_COPILOT_CLI
		if (provider == uam::provider_ids::kCopilotCli)
		{
			const auto root = env::GetTrimmedPath("COPILOT_HOME").value_or(*home / ".copilot") / "session-state";
			auto text = Read(root, std::filesystem::path(id) / "events.jsonl", kMaxSnapshotBytes, &error);
			if (!text || !CopilotIdentity(*text, id, workspace, result.workspace)) return false;
			result.text = std::move(*text);
			if (const auto yaml = Read(root, std::filesystem::path(id) / "workspace.yaml", 16 * 1024)) result.workspace_yaml = *yaml;
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_CLAUDE_CLI
		if (provider == uam::provider_ids::kClaudeCli)
		{
			const auto root = env::GetTrimmedPath("CLAUDE_CONFIG_DIR").value_or(*home / ".claude") / "projects";
			std::error_code scan_error;
			std::size_t count = 0, total = 0;
			for (std::filesystem::directory_iterator it(root, scan_error), end; !scan_error && it != end; it.increment(scan_error))
			{
				if (++count > 4096) return false;
				if (!it->is_directory(scan_error) || it->is_symlink(scan_error)) continue;
				const auto path = it->path().filename() / (id + ".jsonl");
				if (!paths::PathExistsNoThrow(root / path)) continue;
				auto text = Read(root, path, kMaxSnapshotBytes, &error);
				if (!text) return false;
				if (text->size() > kMaxSnapshotBytes - total) { error = kSnapshotTooLargeError; return false; }
				total += text->size();
				std::string recorded;
				if (!ClaudeIdentity(*text, id, workspace, recorded)) continue;
				if (!agent_id.empty())
				{
					text.reset();
					text = Read(root, it->path().filename() / id / "subagents" / ("agent-" + agent_id + ".jsonl"), kMaxSnapshotBytes, &error);
					if (!text || !ClaudeChildIdentity(*text, id, agent_id, workspace)) return false;
				}
				if (!result.text.empty()) { error = "More than one native Claude transcript claims this exact identity."; return false; }
				result.text = std::move(*text); result.workspace = recorded;
			}
			if (scan_error || result.text.empty()) return false;
		}
		else
#endif
#if UAM_ENABLE_RUNTIME_GEMINI_CLI
		if (provider == uam::provider_ids::kGeminiCli)
		{
			std::size_t total = 0;
			const bool visited = VisitGeminiParentFiles(id, workspace, [&](const auto& root, const auto& parent_file)
			{
				if (!GeminiFileInsideRoot(root, parent_file)) return false;
				auto text = Read(root, parent_file, kMaxSnapshotBytes, &error);
				if (!text) return false;
				if (text->size() > kMaxSnapshotBytes - total) { error = kSnapshotTooLargeError; return false; }
				total += text->size();
				const auto metadata = gemini::ReadHistoryMetadata(*text);
				if (!metadata || !metadata->is_object() || String(*metadata, "sessionId") != id) return true;
				if (!agent_id.empty())
				{
					text.reset();
					auto child = parent_file.parent_path() / id / (agent_id + ".jsonl");
					std::error_code child_error;
					if (!std::filesystem::exists(root / child, child_error)) child = parent_file.parent_path() / id / (agent_id + ".json");
					if (child_error || !GeminiFileInsideRoot(root, child)) return false;
					text = Read(root, child, kMaxSnapshotBytes, &error);
					if (!text || !GeminiChildIdentity(*text, id, agent_id, workspace)) return false;
				}
				if (!result.text.empty()) { error = "More than one native Gemini transcript claims this exact identity."; return false; }
				result.text = std::move(*text); result.workspace = workspace;
				return true;
			});
			if (!visited || result.text.empty()) return false;
		}
		else
#endif
		{ error = "This provider has no native file history reader."; return false; }
		if (result.text.size() + result.workspace_yaml.size() > kMaxSnapshotBytes) { error = kSnapshotTooLargeError; return false; }
		result.fingerprint = Fingerprint(result);
		result.ready = true;
		error.clear();
		return true;
	}
}
