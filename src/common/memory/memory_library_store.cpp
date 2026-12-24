#include "common/memory/extraction_receipts.h"
#include "common/memory/memory_storage_guard.h"
#include "common/memory/memory_library_store.h"
#include "common/memory/memory_entry_format.h"

#include "common/memory/memory_categories.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#if defined(_WIN32)
#include <windows.h>
#endif
#include "common/utils/io_utils.h"
#include "common/utils/parse_utils.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <utility>

namespace fs = std::filesystem;

namespace
{
	constexpr std::size_t kPreviewMaxChars = 320;

	enum class MemoryEntrySection
	{
		Header,
		Memory,
		Evidence,
	};

	bool EnsureMemoryLayout(const fs::path& root)
	{
		std::error_code error;
		if (!uam::paths::CreateDirectoriesNoThrow(root, &error)) return false;
#if defined(_WIN32)
		if (root.filename() == ".UAM")
		{
			const DWORD attributes = GetFileAttributesW(root.c_str());
			if (attributes == INVALID_FILE_ATTRIBUTES || !SetFileAttributesW(root.c_str(), attributes | FILE_ATTRIBUTE_HIDDEN)) return false;
		}
#endif
		for (const std::string& category : uam::memory::SupportedCategories())
			if (!uam::paths::CreateDirectoriesNoThrow(root / category, &error)) return false;
		return true;
	}

	std::string CanonicalRootKey(const fs::path& root)
	{
		return uam::paths::Utf8PathString(uam::paths::NormalizeExistingPath(root));
	}

	std::string HexEncode(std::string_view value)
	{
		static constexpr char kDigits[] = "0123456789abcdef";
		std::string out;
		out.reserve(value.size() * 2);
		for (const unsigned char ch : value)
		{
			out.push_back(kDigits[(ch >> 4) & 0x0f]);
			out.push_back(kDigits[ch & 0x0f]);
		}
		return out;
	}

	bool HexDecode(std::string_view value, std::string& out)
	{
		out.clear();
		if (value.size() % 2 != 0)
		{
			return false;
		}

		std::string decoded;
		decoded.reserve(value.size() / 2);
		for (std::size_t i = 0; i < value.size(); i += 2)
		{
			const int high = uam::strings::HexDigitValue(static_cast<unsigned char>(value[i]));
			const int low = uam::strings::HexDigitValue(static_cast<unsigned char>(value[i + 1]));
			if (high < 0 || low < 0)
			{
				return false;
			}
			decoded.push_back(static_cast<char>((high << 4) | low));
		}
		out = std::move(decoded);
		return true;
	}

	std::string BuildAggregateEntryId(const fs::path& root, std::string_view relative_id)
	{
		std::string id = "all/";
		id += HexEncode(CanonicalRootKey(root));
		id.push_back('/');
		id.append(relative_id);
		return id;
	}

	bool ParseAggregateEntryId(std::string_view entry_id, std::string& root_key, std::string& relative_id)
	{
		constexpr const char* kPrefix = "all/";
		const std::string trimmed = uam::strings::Trim(entry_id);
		if (!uam::strings::StartsWith(trimmed, kPrefix))
		{
			return false;
		}

		const std::size_t encoded_start = std::char_traits<char>::length(kPrefix);
		const std::size_t separator = trimmed.find('/', encoded_start);
		if (separator == std::string::npos || separator == encoded_start || separator + 1 >= trimmed.size())
		{
			return false;
		}

		const std::string_view trimmed_view(trimmed);
		if (!HexDecode(trimmed_view.substr(encoded_start, separator - encoded_start), root_key))
		{
			return false;
		}
		relative_id = trimmed.substr(separator + 1);
		return !root_key.empty() && !relative_id.empty();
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



	std::string ReadHeaderValue(const std::map<std::string, std::string>& headers, const std::string& key, const std::string& fallback = "")
	{
		const auto found = headers.find(key);
		return found == headers.end() ? fallback : found->second;
	}

	bool ParseEntryFile(const fs::path& path, MemoryLibraryStore::Entry& out_entry)
	{
		out_entry = MemoryLibraryStore::Entry{};

		std::string text;
		if (!uam::io::TryReadTextFile(path, text))
		{
			return false;
		}
		text = uam::strings::ReplaceInvalidUtf8(std::move(text));

		std::istringstream in(text);
		std::string line;
		std::map<std::string, std::string> headers;
		MemoryEntrySection section = MemoryEntrySection::Header;
		std::vector<std::string> memory_lines;

		while (std::getline(in, line))
		{
			const std::string trimmed = uam::strings::Trim(line);
			if (out_entry.title.empty() && uam::strings::StartsWith(line, "# "))
			{
				out_entry.title = uam::strings::Trim(line.substr(2));
				continue;
			}

			if (trimmed == "## Memory")
			{
				section = MemoryEntrySection::Memory;
				continue;
			}

			if (trimmed == "## Evidence")
			{
				section = MemoryEntrySection::Evidence;
				continue;
			}

			if (section == MemoryEntrySection::Header)
			{
				const std::size_t colon = line.find(':');
				if (colon != std::string::npos)
				{
					headers[uam::strings::Trim(line.substr(0, colon))] = uam::strings::Trim(line.substr(colon + 1));
				}
				continue;
			}

			if (section == MemoryEntrySection::Memory)
			{
				memory_lines.push_back(line);
			}
		}

		if (out_entry.title.empty())
		{
			return false;
		}

		out_entry.category = ReadHeaderValue(headers, "Category");
		out_entry.scope = uam::strings::ToLowerAscii(ReadHeaderValue(headers, "Scope", "local"));
		out_entry.confidence = ReadHeaderValue(headers, "Confidence", "medium");
		out_entry.source_chat_id = ReadHeaderValue(headers, "Source chat");
		out_entry.last_observed = ReadHeaderValue(headers, "Last observed");
		out_entry.occurrence_count = std::max(1, uam::parse::IntOr(ReadHeaderValue(headers, "Occurrence count"), 1));
		out_entry.preview = uam::strings::SafeLine(uam::strings::Join(memory_lines, "\n"), kPreviewMaxChars);
		out_entry.file_path = path;
		return uam::memory::IsSupportedCategory(out_entry.category);
	}

	std::string PersistedScopeFor(const MemoryLibraryStore::Scope& scope)
	{
		return scope.scope_type == "global" ? "global" : "local";
	}

	std::string EntryIdForPath(const fs::path& root_path, const fs::path& entry_path)
	{
		if (const std::optional<fs::path> relative = uam::paths::RelativePathIfInsideRoot(root_path, entry_path))
		{
			return uam::paths::PortablePathString(*relative);
		}
		return uam::paths::Utf8PathString(entry_path.filename());
	}

	void PopulateEntryScope(MemoryLibraryStore::Entry& entry, const MemoryLibraryStore::Root& root, bool aggregate)
	{
		entry.id = EntryIdForPath(root.root_path, entry.file_path);
		if (aggregate)
		{
			entry.id = BuildAggregateEntryId(root.root_path, entry.id);
		}
		entry.scope_type = root.scope_type;
		entry.folder_id = root.folder_id;
		entry.scope_label = root.label;
		entry.root_path = root.root_path;
	}

	void PopulateEntryScope(MemoryLibraryStore::Entry& entry, const MemoryLibraryStore::Scope& scope)
	{
		PopulateEntryScope(entry, MemoryLibraryStore::Root{scope.scope_type, scope.folder_id, scope.label, scope.root_path}, false);
	}

	MemoryLibraryStore::Scope ScopeFromRoot(const MemoryLibraryStore::Root& root)
	{
		MemoryLibraryStore::Scope scope;
		scope.scope_type = root.scope_type;
		scope.folder_id = root.folder_id;
		scope.label = root.label;
		scope.root_path = root.root_path;
		scope.roots = {root};
		return scope;
	}

	std::vector<MemoryLibraryStore::Root> EffectiveRootsForScope(const MemoryLibraryStore::Scope& scope)
	{
		std::vector<MemoryLibraryStore::Root> roots = scope.roots;
		if (roots.empty() && !scope.root_path.empty())
		{
			roots.push_back(MemoryLibraryStore::Root{scope.scope_type, scope.folder_id, scope.label, scope.root_path});
		}
		return roots;
	}

	bool AppendEntriesFromRoot(const MemoryLibraryStore::Root& root, bool aggregate, std::vector<MemoryLibraryStore::Entry>& entries, std::string* error_out)
	{
		if (root.root_path.empty())
		{
			return true;
		}

		for (const std::string& category : uam::memory::SupportedCategories())
		{
			const fs::path category_path = root.root_path / category;
			if (!uam::paths::IsDirectoryNoThrow(category_path))
			{
				continue;
			}

			std::error_code ec;
			for (fs::directory_iterator it(category_path, ec), end; !ec && it != end; it.increment(ec))
			{
				const fs::directory_entry& item = *it;
				if (!uam::paths::IsRegularFileWithExtensionNoThrow(item, ".md"))
				{
					continue;
				}
				if (!uam::paths::ValidUtf8PathString(item.path().filename()))
				{
					continue; // Its id is its file name, so it could not be read or deleted from the list.
				}

				MemoryLibraryStore::Entry entry;
				if (ParseEntryFile(item.path(), entry))
				{
					PopulateEntryScope(entry, root, aggregate);
					entries.push_back(std::move(entry));
				}
			}
			if (ec)
			{
				SetError(error_out, "Failed to enumerate memory files.");
				return false;
			}
		}
		return true;
	}

	bool MemoryEntryOrderLess(const MemoryLibraryStore::Entry& lhs, const MemoryLibraryStore::Entry& rhs)
	{
		if (lhs.scope_label != rhs.scope_label)
		{
			return lhs.scope_label < rhs.scope_label;
		}
		if (lhs.category != rhs.category)
		{
			return lhs.category < rhs.category;
		}
		if (lhs.title != rhs.title)
		{
			return lhs.title < rhs.title;
		}
		return lhs.file_path.filename() < rhs.file_path.filename();
	}

	bool DeleteAggregateEntry(const MemoryLibraryStore::Scope& scope, std::string_view entry_id, std::string* error_out, fs::path* deleted_file_out)
	{
		std::string root_key;
		std::string relative_id;
		if (!ParseAggregateEntryId(entry_id, root_key, relative_id))
		{
			SetError(error_out, "Invalid aggregate memory entry id.");
			return false;
		}

		for (const MemoryLibraryStore::Root& root : scope.roots)
		{
			if (CanonicalRootKey(root.root_path) != root_key)
			{
				continue;
			}

			return MemoryLibraryStore::DeleteEntry(ScopeFromRoot(root), relative_id, error_out, deleted_file_out);
		}

		SetError(error_out, "Aggregate memory root is no longer known.");
		return false;
	}

	bool ResolveDeletableEntryPath(const MemoryLibraryStore::Scope& scope, std::string_view entry_id, fs::path& entry_path, std::string* error_out)
	{
		if (scope.root_path.empty())
		{
			SetError(error_out, "Memory root is unavailable.");
			return false;
		}

		const std::string trimmed_id = uam::strings::Trim(entry_id);
		if (trimmed_id.empty())
		{
			SetError(error_out, "Memory entry id is required.");
			return false;
		}

		entry_path = scope.root_path / uam::paths::PathFromUtf8(trimmed_id);
		if (!uam::paths::IsSameOrInsideRoot(scope.root_path, entry_path))
		{
			SetError(error_out, "Memory entry path is outside the memory root.");
			return false;
		}

		if (!uam::paths::PathExistsNoThrow(entry_path))
		{
			SetError(error_out, "Memory entry not found: " + trimmed_id);
			return false;
		}

		if (entry_path.extension() != ".md")
		{
			SetError(error_out, "Only markdown memory files can be deleted.");
			return false;
		}

		return true;
	}
} // namespace


std::vector<MemoryLibraryStore::Entry> MemoryLibraryStore::ListEntries(const Scope& scope, std::string* error_out, std::vector<Failure>* failures_out)
{
	ClearError(error_out);
	std::vector<Entry> entries;
	const std::vector<Root> roots = EffectiveRootsForScope(scope);
	if (roots.empty())
	{
		SetError(error_out, "Memory root is unavailable.");
		return entries;
	}

	const bool aggregate = scope.scope_type == "all";
	for (const Root& root : roots)
	{
		std::string root_error;
		if (AppendEntriesFromRoot(root, aggregate, entries, &root_error)) continue;
		if (failures_out == nullptr)
		{
			SetError(error_out, root_error);
			return {};
		}
		failures_out->push_back({root.scope_type, root.folder_id, root.label, root_error});
	}

	std::ranges::sort(entries, MemoryEntryOrderLess);
	return entries;
}

bool MemoryLibraryStore::CreateEntry(const Scope& scope, const Draft& input, Entry* created_entry, std::string* error_out)
{
	std::lock_guard<std::mutex> lock(uam::memory::StorageMutex());
	ClearError(error_out);
	if (created_entry != nullptr)
	{
		*created_entry = Entry{};
	}

	if (scope.scope_type == "all")
	{
		SetError(error_out, "All memory scope requires a concrete target.");
		return false;
	}

	if (scope.root_path.empty())
	{
		SetError(error_out, "Memory root is unavailable.");
		return false;
	}

	Draft draft;
	if (!uam::memory::SanitizeEntryDraft(input, draft, error_out))
	{
		return false;
	}

	if (!EnsureMemoryLayout(scope.root_path))
	{
		SetError(error_out, "Failed to create memory directory layout.");
		return false;
	}

	const fs::path category_path = scope.root_path / draft.category;
	// Only entries the Library can list: a same-title file it cannot show is never overwritten from here.
	const auto listable = [](const fs::path& path) { Entry entry; return ParseEntryFile(path, entry); };
	fs::path target = uam::memory::FindEntryFile(uam::memory::IndexEntryTitles(category_path, listable), draft.title);
	int occurrence_count = 1;
	std::vector<std::string> extraction_keys;
	if (!target.empty())
	{
		const std::string existing = uam::io::ReadTextFile(target);
		extraction_keys = uam::memory::ExistingExtractionKeys(existing);
		if (!draft.extraction_key.empty() && std::ranges::find(extraction_keys, draft.extraction_key) != extraction_keys.end())
		{
			if (created_entry != nullptr)
			{
				if (!ParseEntryFile(target, *created_entry))
				{
					SetError(error_out, "The saved memory entry for this title could not be read.");
					return false;
				}
				PopulateEntryScope(*created_entry, scope);
			}
			return true;
		}
		const std::optional<int> next = uam::memory::NextOccurrenceCount(existing);
		if (!next)
		{
			SetError(error_out, "Memory occurrence count is too large.");
			return false;
		}
		occurrence_count = *next;
	}
	else
	{
		target = uam::memory::NewEntryPath(category_path, draft.title, [](const fs::path& path) { return uam::paths::PathExistsNoThrow(path); });
	}
	uam::memory::AppendExtractionKey(extraction_keys, draft.extraction_key);
	if (!uam::io::WriteTextFile(target, uam::memory::BuildEntryMarkdown(draft, PersistedScopeFor(scope), occurrence_count, extraction_keys)))
	{
		SetError(error_out, "Failed to write memory file.");
		return false;
	}

	if (created_entry != nullptr)
	{
		Entry created;
		if (!ParseEntryFile(target, created))
		{
			SetError(error_out, "Memory file was written but could not be reloaded.");
			return false;
		}
		PopulateEntryScope(created, scope);
		*created_entry = std::move(created);
	}
	return true;
}

bool MemoryLibraryStore::DeleteEntry(const Scope& scope, std::string_view entry_id, std::string* error_out, fs::path* deleted_file_out)
{
	ClearError(error_out);
	if (scope.scope_type == "all")
	{
		return DeleteAggregateEntry(scope, entry_id, error_out, deleted_file_out);
	}
	std::lock_guard<std::mutex> lock(uam::memory::StorageMutex());

	fs::path entry_path;
	if (!ResolveDeletableEntryPath(scope, entry_id, entry_path, error_out))
	{
		return false;
	}

	std::error_code ec;
	if (!uam::paths::RemoveFileNoThrow(entry_path, &ec))
	{
		SetError(error_out, ec ? "Failed to delete memory file." : "Memory file no longer exists.");
		return false;
	}
	if (deleted_file_out != nullptr) *deleted_file_out = entry_path;
	return true;
}
