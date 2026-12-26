#include "app/agent_definition_service.h"

#include "app/provider_agent_import.h"

#include "common/config/central_provider_configuration.h"
#include "common/config/execution_host_config.h"
#include "common/config/provider_chat_defaults.h"
#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"
#include "common/provider/provider_ids.h"
#include "common/provider/provider_setup_copies.h"
#include "common/utils/hash_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/string_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <sstream>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

namespace uam
{
	namespace
	{
		constexpr std::uintmax_t kMaxDefinitionBytes = 256U * 1024U;
		constexpr std::size_t kMaxInstructionsBytes = 192U * 1024U;
		constexpr std::size_t kMaxFrontmatterBytes = 16U * 1024U;
		constexpr std::size_t kMaxDescriptionBytes = provider_agent_import::kMaxImportedDescriptionBytes;
		constexpr std::size_t kMaxListItems = 16;
		constexpr std::size_t kMaxIdBytes = 64;
		constexpr std::size_t kMaxFilesPerScope = 256;
		constexpr std::uintmax_t kMaxDefinitionBytesPerScope = 8U * 1024U * 1024U;
		constexpr std::size_t kMaxVisibleErrors = 64;
		constexpr std::size_t kMaxErrorBytes = 512;

		std::string BoundedError(std::string_view value)
		{
			std::string bounded;
			bounded.reserve(std::min(value.size(), kMaxErrorBytes));
			for (const unsigned char ch : value)
			{
				bounded.push_back(ch < 0x20 || ch == 0x7f ? ' ' : static_cast<char>(ch));
				if (bounded.size() == kMaxErrorBytes) break;
			}
			return uam::strings::Trim(bounded);
		}

		class ErrorCollector
		{
		  public:
			explicit ErrorCollector(std::vector<std::string>* errors) : errors_(errors) {}

			void Add(std::string value)
			{
				if (errors_->size() < kMaxVisibleErrors - 1)
				{
					errors_->push_back(BoundedError(value));
				}
				else
				{
					++omitted_;
				}
			}

			void Finish()
			{
				if (omitted_ > 0)
				{
					errors_->push_back(std::to_string(omitted_) + " additional agent definition diagnostics omitted.");
				}
			}

		  private:
			std::vector<std::string>* errors_;
			std::size_t omitted_ = 0;
		};

		bool ValidId(std::string_view value)
		{
			if (value.empty() || value.size() > kMaxIdBytes || value.front() == '-' || value.back() == '-') return false;
			return std::ranges::all_of(value, [](unsigned char ch) {
				return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
			});
		}

		bool HasDisallowedControl(std::string_view value)
		{
			return std::ranges::any_of(value, [](unsigned char ch) {
				return ch == 0 || (ch < 0x20 && ch != '\n' && ch != '\r' && ch != '\t');
			});
		}

		std::string Unquote(std::string_view value)
		{
			value = uam::strings::TrimAsciiView(value);
			if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
			                          (value.front() == '\'' && value.back() == '\'')))
			{
				return std::string(value.substr(1, value.size() - 2));
			}
			return std::string(value);
		}

		/// Stored OpenCode rules: tool -> ask|deny, consistent with the agent's workspace access, no duplicate keys.
		std::optional<std::string> ParseStoredToolRulesJson(const std::string& text, const std::string& workspace_access)
		{
			bool duplicate = false;
			std::vector<std::set<std::string>> keys;
			const nlohmann::ordered_json parsed = nlohmann::ordered_json::parse(text,
			    [&](int, nlohmann::ordered_json::parse_event_t event, nlohmann::ordered_json& value)
			    {
				    if (event == nlohmann::ordered_json::parse_event_t::object_start) keys.emplace_back();
				    else if (event == nlohmann::ordered_json::parse_event_t::object_end && !keys.empty()) keys.pop_back();
				    else if (event == nlohmann::ordered_json::parse_event_t::key && !keys.empty() && !keys.back().insert(value.get<std::string>()).second) duplicate = true;
				    return true;
			    }, false);
			if (duplicate || parsed.is_discarded() || !provider_agent_import::ValidStoredPolicy(text, workspace_access)) return std::nullopt;
			return parsed.dump();
		}

		/// A command-pattern list stored as a one-line JSON array of strings.
		std::optional<std::vector<std::string>> ParsePatternList(const std::string& raw, bool allow, std::string* error_out)
		{
			const nlohmann::json parsed = nlohmann::json::parse(raw, nullptr, false);
			std::vector<std::string> patterns;
			if (parsed.is_array())
				for (const nlohmann::json& item : parsed)
					if (item.is_string()) patterns.push_back(item.get<std::string>());
			if (!parsed.is_array() || patterns.size() != parsed.size())
			{
				*error_out = std::string(allow ? "allowCommands" : "denyCommands") + ": expected a JSON list of command patterns, such as [\"git status\"].";
				return std::nullopt;
			}
			if (std::string error = agent_command_limits::ListError(patterns, allow); !error.empty())
			{
				*error_out = std::move(error);
				return std::nullopt;
			}
			return patterns;
		}

		std::string PatternListMarkdown(const std::vector<std::string>& patterns)
		{
			return nlohmann::json(patterns).dump();
		}

		/// The frontmatter line for an agent's own outside-read choice (empty when it follows Settings).
		std::string OutsideReadsMarkdown(const std::string& outside_reads)
		{
			return outside_reads.empty() ? std::string{} : "outsideReads: " + outside_reads + "\n";
		}

		/// The frontmatter lines for an agent's command limits (empty when it has none).
		std::string CommandLimitsMarkdown(const agent_command_limits::Limits& limits)
		{
			std::string text;
			if (!limits.allow.empty()) text += "allowCommands: " + PatternListMarkdown(limits.allow) + "\n";
			if (!limits.deny.empty()) text += "denyCommands: " + PatternListMarkdown(limits.deny) + "\n";
			return text;
		}

		std::optional<std::vector<std::string>> ParseIdList(std::string_view raw)
		{
			raw = uam::strings::TrimAsciiView(raw);
			if (raw.size() < 2 || raw.front() != '[' || raw.back() != ']') return std::nullopt;
			raw.remove_prefix(1);
			raw.remove_suffix(1);
			std::vector<std::string> values;
			std::unordered_set<std::string> seen;
			std::size_t start = 0;
			while (start <= raw.size())
			{
				const std::size_t comma = raw.find(',', start);
				const std::size_t end = comma == std::string_view::npos ? raw.size() : comma;
				const std::string value = uam::strings::TrimAndLowerAscii(Unquote(raw.substr(start, end - start)));
				if (!value.empty())
				{
					if (!ValidId(value) || values.size() >= kMaxListItems || !seen.insert(value).second) return std::nullopt;
					values.push_back(value);
				}
				if (comma == std::string_view::npos) break;
				start = comma + 1;
			}
			return values;
		}

		bool PathComponentsAreSafe(const std::filesystem::path& scope_root,
		                           const std::filesystem::path& agent_root)
		{
			const std::filesystem::path scope = uam::paths::AbsolutePathNoThrow(scope_root);
			const std::filesystem::path root = uam::paths::AbsolutePathNoThrow(agent_root);
			if (!uam::paths::IsSameOrInsideRoot(scope, root)) return false;

			const std::filesystem::path relative = root.lexically_relative(scope);
			if (relative.empty() || relative.is_absolute()) return false;
			std::filesystem::path current = scope;
			for (const std::filesystem::path& component : relative)
			{
				if (component == "." || component == "..") return false;
				current /= component;
				if (uam::paths::IsLinkOrReparsePointNoThrow(current)) return false;
			}
			return true;
		}

		std::optional<std::uintmax_t> ValidDefinitionFileSize(const std::filesystem::path& root,
		                                                         const std::filesystem::path& path)
		{
			std::error_code error;
			const std::filesystem::file_status status = std::filesystem::symlink_status(path, error);
			const std::optional<std::filesystem::path> relative = uam::paths::RelativePathIfInsideRoot(root, path);
			if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status) ||
			    uam::paths::IsLinkOrReparsePointNoThrow(path) || !relative.has_value() || !relative->parent_path().empty())
			{
				return std::nullopt;
			}
			return uam::paths::FileSizeNoThrow(path);
		}

		std::optional<AgentDefinition> BuiltInPrimary(std::string_view id, bool legacy_v1 = false)
		{
			if (id == "build") return AgentDefinition{.id = "build", .description = "Implement and verify changes within the chat permission policy.", .mode = legacy_v1 ? "primary" : "both", .workspace_access = "write", .instructions = "Implement the requested change and verify it.", .definition_hash = legacy_v1 ? "builtin-build-v1" : "builtin-build-v2", .markdown_snapshot = legacy_v1 ? "builtin:build:v1" : "builtin:build:v2", .built_in = true};
			if (id == "plan") return AgentDefinition{.id = "plan", .description = "Inspect and plan without modifying the workspace.", .mode = legacy_v1 ? "primary" : "both", .workspace_access = "read", .instructions = "Inspect the task and produce a concrete read-only plan.", .definition_hash = legacy_v1 ? "builtin-plan-v1" : "builtin-plan-v2", .markdown_snapshot = legacy_v1 ? "builtin:plan:v1" : "builtin:plan:v2", .built_in = true};
			return std::nullopt;
		}

		std::optional<AgentDefinition> ParseMarkdown(const std::filesystem::path& path,
		                                              bool workspace_override, std::string text,
		                                              std::string* error_out)
		{
			std::istringstream lines(text);
			std::string line;
			if (!std::getline(lines, line) || uam::strings::Trim(line) != "---")
			{
				*error_out = "Agent definition requires frontmatter.";
				return std::nullopt;
			}
			std::map<std::string, std::string> fields;
			bool closed = false;
			std::size_t frontmatter_bytes = 4;
			while (std::getline(lines, line))
			{
				frontmatter_bytes += line.size() + 1;
				if (frontmatter_bytes > kMaxFrontmatterBytes)
				{
					*error_out = "Agent frontmatter exceeds 16 KiB.";
					return std::nullopt;
				}
				if (uam::strings::Trim(line) == "---")
				{
					closed = true;
					break;
				}
				const std::size_t colon = line.find(':');
				if (colon == std::string::npos)
				{
					*error_out = "Agent frontmatter contains a malformed field.";
					return std::nullopt;
				}
				const std::string key = uam::strings::Trim(line.substr(0, colon));
				if (!std::set<std::string>{"version", "name", "description", "mode", "workspaceAccess", "maxWorkspaceAccess", "skills", "delegates", "openCodePermission", "allowCommands", "denyCommands", "outsideReads"}.contains(key) ||
				    !fields.emplace(key, uam::strings::Trim(line.substr(colon + 1))).second)
				{
					*error_out = "Agent frontmatter contains an unknown or duplicate field: " + key;
					return std::nullopt;
				}
			}
			std::ostringstream body;
			body << lines.rdbuf();
			AgentDefinition result;
			result.id = uam::strings::TrimAndLowerAscii(Unquote(fields.contains("name") ? fields["name"] : uam::paths::Utf8PathString(path.stem())));
			result.description = Unquote(fields["description"]);
			result.mode = uam::strings::TrimAndLowerAscii(Unquote(fields["mode"]));
			result.workspace_access = uam::strings::TrimAndLowerAscii(Unquote(fields["workspaceAccess"]));
			result.instructions = uam::strings::Trim(body.str());
			const auto skills = ParseIdList(fields.contains("skills") ? fields["skills"] : "[]");
			const auto delegates = ParseIdList(fields.contains("delegates") ? fields["delegates"] : "[]");
			if (!closed || Unquote(fields["version"]) != "1" || !ValidId(result.id) ||
			    result.id != uam::strings::TrimAndLowerAscii(uam::paths::Utf8PathString(path.stem())) ||
			    result.id == "build" || result.id == "plan" || result.description.empty() || result.description.size() > kMaxDescriptionBytes ||
			    (result.mode != "primary" && result.mode != "subagent" && result.mode != "both") ||
			    (result.workspace_access != "read" && result.workspace_access != "write") ||
			    !skills.has_value() || !delegates.has_value() || result.instructions.empty() ||
			    result.instructions.size() > kMaxInstructionsBytes)
			{
				*error_out = "Agent definition has an invalid version, name, mode, access, list, description, or instruction body.";
				return std::nullopt;
			}
			// An import from a read-only source records that ceiling; it outlives edits to the agent.
			if (fields.contains("maxWorkspaceAccess"))
			{
				result.max_workspace_access = uam::strings::TrimAndLowerAscii(Unquote(fields["maxWorkspaceAccess"]));
				if (result.max_workspace_access != "read" || result.workspace_access != "read")
				{
					*error_out = "maxWorkspaceAccess: only read is supported, and workspaceAccess must then be read.";
					return std::nullopt;
				}
			}
			if (fields.contains("openCodePermission"))
			{
				const std::optional<std::string> policy = ParseStoredToolRulesJson(fields["openCodePermission"], result.workspace_access);
				if (!policy || !delegates->empty())
				{
					*error_out = "permission rules: must be ask or deny, match the workspace access, and the agent cannot have delegates.";
					return std::nullopt;
				}
				result.open_code_permission_json = *policy;
			}
			for (const bool allow : {true, false})
			{
				const char* key = allow ? "allowCommands" : "denyCommands";
				if (!fields.contains(key)) continue;
				const std::optional<std::vector<std::string>> patterns = ParsePatternList(fields[key], allow, error_out);
				if (!patterns) return std::nullopt;
				(allow ? result.command_limits.allow : result.command_limits.deny) = *patterns;
			}
			if (fields.contains("outsideReads"))
			{
				result.outside_reads = uam::strings::TrimAndLowerAscii(Unquote(fields["outsideReads"]));
				if (result.outside_reads != "review" && result.outside_reads != "ask")
				{
					*error_out = "outsideReads: use review or ask, or leave the field out to follow Settings.";
					return std::nullopt;
				}
			}
			result.skills = *skills;
			result.delegates = *delegates;
			result.definition_hash = "fnv1a64:" + uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(text));
			result.markdown_snapshot = std::move(text);
			result.source_path = path;
			result.workspace_override = workspace_override;
			return result;
		}

		std::optional<AgentDefinition> ParseFile(const std::filesystem::path& root,
		                                         const std::filesystem::path& path,
		                                         bool workspace_override,
		                                         std::uintmax_t* aggregate_bytes_read,
		                                         std::string* error_out)
		{
			const std::optional<std::uintmax_t> size = ValidDefinitionFileSize(root, path);
			if (!size.has_value())
			{
				// Only the file itself is judged here; the agent folder was checked before its files were listed.
				std::error_code link_error;
				*error_out = std::filesystem::is_symlink(std::filesystem::symlink_status(path, link_error)) || uam::paths::IsLinkOrReparsePointNoThrow(path)
				    ? "Agent definition must be an ordinary file, not a link." : "Agent definition is missing or is not an ordinary file.";
				return std::nullopt;
			}
			if (*size == 0 || *size > kMaxDefinitionBytes)
			{
				*error_out = "Agent definition must be between 1 byte and 256 KiB.";
				return std::nullopt;
			}
			if (*aggregate_bytes_read > kMaxDefinitionBytesPerScope ||
			    *size > kMaxDefinitionBytesPerScope - *aggregate_bytes_read)
			{
				*error_out = "Agent definition was not read because the agent directory exceeds the 8 MiB scan limit.";
				return std::nullopt;
			}
			std::string text;
			if (!uam::io::TryReadTextFile(path, text))
			{
				*error_out = "Agent definition could not be read.";
				return std::nullopt;
			}
			const std::optional<std::uintmax_t> size_after_read = ValidDefinitionFileSize(root, path);
			if (!size_after_read.has_value() || *size_after_read != *size || text.size() != *size || HasDisallowedControl(text))
			{
				*error_out = "Agent definition changed type, path, or size while reading, or contains control characters.";
				return std::nullopt;
			}
			*aggregate_bytes_read += *size;

			return ParseMarkdown(path, workspace_override, std::move(text), error_out);
		}

		void LoadDirectory(const std::filesystem::path& scope_root,
		                   const std::filesystem::path& root, bool workspace_override,
		                   std::map<std::string, AgentDefinition>* definitions,
		                   ErrorCollector* errors)
		{
			if (!PathComponentsAreSafe(scope_root, root) || uam::paths::IsLinkOrReparsePointNoThrow(root))
			{
				errors->Add(uam::paths::Utf8PathString(root) + ": agent root is linked, outside its scope, or not a real directory.");
				return;
			}
			if (!uam::paths::PathExistsNoThrow(root)) return;
			if (!uam::paths::IsDirectoryNoThrow(root))
			{
				errors->Add(uam::paths::Utf8PathString(root) + ": agent root is not a real directory.");
				return;
			}
			std::vector<std::filesystem::path> files;
			std::error_code error;
			for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
			{
				if (uam::strings::TrimAndLowerAscii(uam::paths::Utf8PathString(it->path().extension())) != ".md") continue;
				if (files.size() == kMaxFilesPerScope)
				{
					errors->Add(uam::paths::Utf8PathString(root) + ": agent directory exceeds the 256-file limit; the scope was not loaded.");
					return;
				}
				files.push_back(it->path());
			}
			if (error)
			{
				errors->Add(uam::paths::Utf8PathString(root) + ": agent directory could not be listed.");
				return;
			}
			std::ranges::sort(files, {}, [](const auto& path) { return uam::paths::PortablePathString(path.filename()); });
			std::unordered_set<std::string> scope_ids;
			std::uintmax_t aggregate_bytes_read = 0;
			for (const auto& file : files)
			{
				std::string parse_error;
				const std::optional<AgentDefinition> parsed = ParseFile(root, file, workspace_override, &aggregate_bytes_read, &parse_error);
				if (!parsed.has_value())
				{
					const std::string claimed_id = uam::strings::TrimAndLowerAscii(uam::paths::Utf8PathString(file.stem()));
					if (workspace_override && ValidId(claimed_id) && claimed_id != "build" && claimed_id != "plan") definitions->erase(claimed_id);
					errors->Add(uam::paths::Utf8PathString(file) + ": " + parse_error);
					continue;
				}
				if (!scope_ids.insert(parsed->id).second)
				{
					definitions->erase(parsed->id);
					errors->Add(uam::paths::Utf8PathString(file) + ": duplicate agent identity " + parsed->id + ".");
					continue;
				}
				(*definitions)[parsed->id] = *parsed;
			}
		}

		bool HasCycle(const std::string& id, const std::map<std::string, AgentDefinition>& definitions,
		              std::unordered_set<std::string>* visiting, std::unordered_set<std::string>* visited)
		{
			if (visited->contains(id)) return false;
			if (!visiting->insert(id).second) return true;
			for (const std::string& delegate : definitions.at(id).delegates)
			{
				if (definitions.contains(delegate) && HasCycle(delegate, definitions, visiting, visited)) return true;
			}
			visiting->erase(id);
			visited->insert(id);
			return false;
		}

		std::string NativeProviderId(std::string_view value)
		{
			const std::string provider = provider_ids::NormalizeCliProviderAliasOrSelf(value);
			if (provider == provider_ids::kExcludedCliProviderId) return {};
			return provider == provider_ids::kOpenCodeCli || provider == provider_ids::kCopilotCli ||
			               provider == provider_ids::kGeminiCli || provider == provider_ids::kClaudeCli
			           ? provider
			           : std::string{};
		}

		std::string NativeAgentFileId(const std::filesystem::path& path)
		{
			std::string filename = uam::strings::TrimAndLowerAscii(uam::paths::Utf8PathString(path.filename()));
			if (filename.ends_with(".agent.md")) filename.resize(filename.size() - 9);
			else if (filename.ends_with(".md")) filename.resize(filename.size() - 3);
			return filename;
		}

		std::string IdListMarkdown(const std::vector<std::string>& values)
		{
			std::string text = "[";
			for (std::size_t index = 0; index < values.size(); ++index)
			{
				if (index > 0) text += ", ";
				text += values[index];
			}
			return text + "]";
		}
	} // namespace

	AgentDefinitionCatalog AgentDefinitionService::Load(const std::filesystem::path& data_root,
	                                                    const std::filesystem::path& workspace_root)
	{
		std::map<std::string, AgentDefinition> definitions;
		definitions.emplace("build", *BuiltInPrimary("build"));
		definitions.emplace("plan", *BuiltInPrimary("plan"));

		AgentDefinitionCatalog catalog;
		ErrorCollector errors(&catalog.errors);
		LoadDirectory(data_root, data_root / "agents", false, &definitions, &errors);
		if (!workspace_root.empty()) LoadDirectory(workspace_root, workspace_root / ".uam" / "agents", true, &definitions, &errors);

		std::unordered_set<std::string> invalid;
		for (const auto& [id, definition] : definitions)
		{
			for (const std::string& delegate : definition.delegates)
			{
				if (!definitions.contains(delegate) || delegate == id)
				{
					invalid.insert(id);
					errors.Add("Agent " + id + " has an unavailable or self delegate: " + delegate + ".");
				}
			}
		}
		for (bool changed = true; changed;)
		{
			changed = false;
			for (const auto& [id, definition] : definitions)
			{
				if (invalid.contains(id)) continue;
				if (std::ranges::any_of(definition.delegates, [&](const std::string& delegate) { return invalid.contains(delegate); }))
				{
					invalid.insert(id);
					errors.Add("Agent " + id + " depends on an invalid delegate.");
					changed = true;
				}
			}
		}
		std::unordered_set<std::string> visiting;
		std::unordered_set<std::string> visited;
		for (const auto& [id, definition] : definitions)
		{
			(void)definition;
			visiting.clear();
			if (HasCycle(id, definitions, &visiting, &visited))
			{
				invalid.insert(visiting.begin(), visiting.end());
				errors.Add("Agent delegation cycle includes " + id + ".");
			}
		}
		for (bool changed = true; changed;)
		{
			changed = false;
			for (const auto& [id, definition] : definitions)
			{
				if (invalid.contains(id)) continue;
				if (std::ranges::any_of(definition.delegates, [&](const std::string& delegate) { return invalid.contains(delegate); }))
				{
					invalid.insert(id);
					errors.Add("Agent " + id + " depends on an invalid delegate.");
					changed = true;
				}
			}
		}
		for (const std::string& id : invalid) definitions.erase(id);
		for (auto& [id, definition] : definitions)
		{
			(void)id;
			catalog.definitions.push_back(std::move(definition));
		}
		errors.Finish();
		return catalog;
	}

	namespace
	{
		/** Metadata revision is bounded by the same per-scope catalog file limit. */
		std::string AgentScopeRevision(const std::filesystem::path& data_root, const std::filesystem::path& workspace_root)
		{
			nlohmann::json scopes = nlohmann::json::array();
			for (const std::filesystem::path& root : {data_root / "agents", workspace_root.empty() ? std::filesystem::path{} : workspace_root / ".uam" / "agents"})
			{
				if (root.empty()) { scopes.push_back(nullptr); continue; }
				std::error_code error;
				const std::filesystem::file_status status = std::filesystem::symlink_status(root, error);
				if (error || !std::filesystem::is_directory(status))
				{
					scopes.push_back({uam::paths::Utf8PathString(root), static_cast<int>(status.type()), error.value()});
					continue;
				}
				const std::filesystem::file_time_type directory_time = std::filesystem::last_write_time(root, error);
				if (error) return {};
				std::vector<std::filesystem::path> paths;
				for (std::filesystem::directory_iterator entry(root, error), end; !error && entry != end; entry.increment(error))
				{
					if (uam::strings::TrimAndLowerAscii(uam::paths::Utf8PathString(entry->path().extension())) != ".md") continue;
					paths.push_back(entry->path());
					if (paths.size() > kMaxFilesPerScope) break;
				}
				if (error) return {};
				std::ranges::sort(paths);
				nlohmann::json files = nlohmann::json::array();
				for (const std::filesystem::path& path : paths)
				{
					const std::filesystem::file_status file_status = std::filesystem::symlink_status(path, error);
					if (error) return {};
					std::uintmax_t size = 0;
					std::filesystem::file_time_type time{};
					if (std::filesystem::is_regular_file(file_status))
					{
						size = std::filesystem::file_size(path, error);
						if (error) return {};
						time = std::filesystem::last_write_time(path, error);
						if (error) return {};
					}
					files.push_back({uam::paths::Utf8PathString(path.filename()), static_cast<int>(file_status.type()), size, time.time_since_epoch().count()});
				}
				scopes.push_back({uam::paths::Utf8PathString(root), directory_time.time_since_epoch().count(), files});
			}
			return scopes.dump();
		}
	}

	std::string AgentDefinitionService::UnavailableMessage(const AgentDefinitionCatalog& catalog,
	    const std::filesystem::path& data_root, const std::string& agent_id)
	{
		if (std::ranges::find(catalog.definitions, agent_id, &AgentDefinition::id) != catalog.definitions.end())
			return "The agent \"" + agent_id + "\" can only work for another agent. Choose another agent for this chat.";
		// Load reports each file it could not use as "<path>: <reason>".
		const std::string file_name = agent_id + ".md";
		for (const std::string& problem : catalog.errors)
		{
			const std::size_t at = problem.find(file_name + ": ");
			if (at != std::string::npos && at > 0 && (problem[at - 1] == '/' || problem[at - 1] == '\\'))
				return "The agent file cannot be used: " + problem + " Correct the file, or choose another agent for this chat.";
		}
		return "The agent file " + file_name + " is missing. UAM looked in " + uam::paths::Utf8PathString(data_root / "agents") +
		    " and, for a local chat, in the workspace's .uam/agents folder. Restore it, or choose another agent for this chat.";
	}

	bool AgentDefinitionService::CaptureSelectedPrimary(const std::filesystem::path& data_root,
	    const std::filesystem::path& workspace_root, const std::string& agent_id,
	    SelectedPrimaryAgentSnapshot& snapshot, std::string& error)
	{
		const std::string before = AgentScopeRevision(data_root, workspace_root);
		if (before.empty()) { error = "Agent sources could not be inspected."; return false; }
		const AgentDefinitionCatalog catalog = Load(data_root, workspace_root);
		const std::string after = AgentScopeRevision(data_root, workspace_root);
		if (before != after) { error = "Agent sources changed during preparation."; return false; }
		const std::vector<AgentDefinition>::const_iterator selected = std::ranges::find(catalog.definitions, agent_id, &AgentDefinition::id);
		if (selected == catalog.definitions.end() || (selected->mode != "primary" && selected->mode != "both"))
		{ error = UnavailableMessage(catalog, data_root, agent_id); return false; }
		snapshot = {*selected, data_root, workspace_root, after};
		return true;
	}

	bool AgentDefinitionService::SelectedPrimaryIsCurrent(const SelectedPrimaryAgentSnapshot& snapshot)
	{
		if (snapshot.scope_revision.empty() || snapshot.scope_revision != AgentScopeRevision(snapshot.data_root, snapshot.workspace_root)) return false;
		if (!PathComponentsAreSafe(snapshot.data_root, snapshot.data_root / "agents") ||
		    (!snapshot.workspace_root.empty() && !PathComponentsAreSafe(snapshot.workspace_root, snapshot.workspace_root / ".uam" / "agents"))) return false;
		if (snapshot.definition.built_in) return true;
		const std::filesystem::path root = snapshot.definition.workspace_override ? snapshot.workspace_root / ".uam" / "agents" : snapshot.data_root / "agents";
		const std::optional<std::uintmax_t> size = ValidDefinitionFileSize(root, snapshot.definition.source_path);
		if (!size || *size == 0 || *size > kMaxDefinitionBytes) return false;
		std::string text;
		return uam::io::TryReadTextFile(snapshot.definition.source_path, text) && text.size() == *size &&
		    ValidDefinitionFileSize(root, snapshot.definition.source_path) == size &&
		    snapshot.definition.definition_hash == "fnv1a64:" + uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(text));
	}

	ProviderAgentImportPreview AgentDefinitionService::PreviewProviderAgentImport(
	    const std::string& provider_id, const std::filesystem::path& source_path,
	    const std::string& source_entry, const std::string& local_opencode_version)
	{
		ProviderAgentImportPreview preview;
		preview.provider_id = NativeProviderId(provider_id);
		preview.source_entry = source_entry;
		preview.source_path = uam::paths::AbsolutePathNoThrow(
		    PlatformServicesFactory::Instance().path_service.ExpandLeadingTildePath(uam::paths::Utf8PathString(source_path)));
		if (preview.provider_id.empty())
		{
			preview.error = "provider: this provider has no native agent files to import.";
			return preview;
		}
		std::error_code error;
		const auto status = std::filesystem::symlink_status(preview.source_path, error);
		const auto size = uam::paths::FileSizeNoThrow(preview.source_path);
		if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status) ||
		    uam::paths::IsLinkOrReparsePointNoThrow(preview.source_path) || !size.has_value() ||
		    *size == 0 || *size > kMaxDefinitionBytes)
		{
			preview.error = "source: must be a regular, non-linked file no larger than 256 KiB.";
			return preview;
		}
		std::string text;
		if (!uam::io::TryReadTextFile(preview.source_path, text) || text.size() != *size || HasDisallowedControl(text))
		{
			preview.error = "source: could not be read safely or contains control characters.";
			return preview;
		}

		provider_agent_import::ParsedSource parsed;
		std::string file_id;
		if (!source_entry.empty())
		{
			if (preview.provider_id != provider_ids::kOpenCodeCli)
			{
				preview.error = "source: this provider does not keep agents in a JSON config.";
				return preview;
			}
			if (!provider_agent_import::ParseJsonConfigAgent(text, source_entry, preview.source_path, parsed))
			{
				preview.error = parsed.error;
				return preview;
			}
			file_id = source_entry;
		}
		else
		{
			static const std::set<std::string> interpreted{"name", "description", "mode", "kind", "tools", "permission",
			                                               "allowed-tools", "disallowedTools", "disallowed-tools", "permissionMode", "permission-mode"};
			if (!provider_agent_import::ParseMarkdownAgent(text, interpreted, parsed))
			{
				preview.error = parsed.error;
				return preview;
			}
			file_id = NativeAgentFileId(preview.source_path);
		}
		// OpenCode applies config-level rules before an agent's own, so they are part of what the source allows.
		if (preview.provider_id == provider_ids::kOpenCodeCli && !provider_agent_import::AddInheritedConfigRules(preview.source_path,
		        source_entry.empty() ? uam::paths::Utf8PathString(preview.source_path.stem()) : source_entry, parsed))
		{
			preview.error = parsed.error;
			return preview;
		}
		ProviderAgentImportPreview built = provider_agent_import::BuildPreview(preview.provider_id, std::move(parsed), file_id, local_opencode_version);
		built.source_path = preview.source_path;
		built.source_entry = preview.source_entry;
		return built;
	}

	ProviderAgentDiscovery AgentDefinitionService::DiscoverProviderAgents(const std::string& provider_id,
	    const std::filesystem::path& data_root, const std::filesystem::path& workspace_root)
	{
		const std::string provider = provider_ids::NormalizeCliProviderAliasOrSelf(provider_id);
		ProviderAgentDiscovery discovery = provider_agent_import::Discover(NativeProviderId(provider), data_root, workspace_root);
		return discovery;
	}

	bool AgentDefinitionService::ImportProviderAgent(const std::filesystem::path& data_root,
	                                                const std::filesystem::path& workspace_root,
	                                                const ProviderAgentImportRequest& request,
	                                                AgentDefinition* imported_out,
	                                                std::string* error_out)
	{
		const auto fail = [&](const std::string& message)
		{
			if (error_out != nullptr) *error_out = message;
			return false;
		};
		if (imported_out != nullptr) *imported_out = AgentDefinition{};
		// Re-preview the source rather than trusting a previously displayed preview.
		const ProviderAgentImportPreview preview = PreviewProviderAgentImport(request.provider_id, request.source_path,
		    request.source_entry, request.local_opencode_version);
		const std::string id = uam::strings::TrimAndLowerAscii(
		    request.canonical_id.empty() ? preview.suggested_id : request.canonical_id);
		if (!preview.supported) return fail(preview.error);
		if (!preview.ignored_fields.empty() && !request.acknowledge_ignored_fields)
		{
			std::string fields;
			for (const std::string& field : preview.ignored_fields) fields += (fields.empty() ? "" : ", ") + field;
			return fail(fields + ": these provider fields would be omitted; preview and acknowledge them before import.");
		}
		if (!ValidId(id) || id == "build" || id == "plan")
			return fail("id: use lowercase letters, numbers and single hyphens (up to 64); Build and Plan are built in.");
		if (request.workspace_access != "read" && request.workspace_access != "write")
			return fail("workspaceAccess: choose read or write.");
		if (request.workspace_access == "write" && preview.max_workspace_access != "write")
			return fail("workspaceAccess: " + preview.read_only_reason + ", so this agent imports read-only.");
		if (request.skills.size() > kMaxListItems ||
		    !std::ranges::all_of(request.skills, [](const std::string& value) { return ValidId(value); }))
			return fail("skills: up to 16 valid skill IDs.");
		if (std::set<std::string>(request.skills.begin(), request.skills.end()).size() != request.skills.size())
			return fail("skills: each skill can be attached once.");
		if (!request.delegates.empty()) return fail("delegates: imports cannot pre-authorise delegates.");

		const std::string policy = provider_agent_import::BoundPolicyForAccess(preview, request.workspace_access);
		const std::filesystem::path scope = request.workspace_scope ? workspace_root : data_root;
		if (scope.empty()) return fail("The selected agent scope is unavailable.");
		const std::filesystem::path root = request.workspace_scope ? scope / ".uam" / "agents" : scope / "agents";
		std::error_code create_error;
		std::filesystem::create_directories(root, create_error);
		if (create_error || !PathComponentsAreSafe(scope, root) || uam::paths::IsLinkOrReparsePointNoThrow(root))
			return fail("The managed agent directory could not be created safely.");
		const std::filesystem::path target = root / (id + ".md");
		if (uam::paths::IsSameOrInsideRoot(root, preview.source_path))
			return fail("source: this file is already a managed UAM agent.");
		if (uam::paths::PathExistsNoThrow(target) && !request.replace_existing)
			return fail("id: an agent named " + id + " already exists.");
		std::string outside_reads;
		if (uam::paths::PathExistsNoThrow(target))
		{
			std::string previous, previous_policy, policy_error;
			if (!uam::io::TryReadTextFile(target, previous) ||
			    !CapturedOpenCodePermission(id, previous, previous_policy, &policy_error) ||
			    (!previous_policy.empty() && !provider_agent_import::PoliciesEquivalent(previous_policy, policy)))
				return fail("permission: replacement cannot remove or change an existing provider-bound permission policy.");
			// Command limits are a ceiling too: a replacement keeps them exactly or is refused.
			std::string previous_error;
			const std::optional<AgentDefinition> stored = ParseMarkdown(target, request.workspace_scope, previous, &previous_error);
			const bool stored_limits = stored ? !stored->command_limits.Empty()
			                                  : previous.find("\nallowCommands:") != std::string::npos || previous.find("\ndenyCommands:") != std::string::npos;
			if (stored_limits && (!stored || stored->command_limits != preview.command_limits))
				return fail("allowCommands/denyCommands: replacement cannot remove or change the existing agent's command limits.");
			if (stored) outside_reads = stored->outside_reads;
		}

		const std::string markdown = "---\nversion: 1\nname: " + id + "\ndescription: \"" +
		                             preview.description + "\"\nmode: " + preview.mode +
		                             "\nworkspaceAccess: " + request.workspace_access +
		                             (preview.max_workspace_access == "read" ? "\nmaxWorkspaceAccess: read" : "") + "\nskills: " +
		                             IdListMarkdown(request.skills) + "\ndelegates: []\n" +
		                             (policy.empty() ? "" : "openCodePermission: " + policy + "\n") +
		                             CommandLimitsMarkdown(preview.command_limits) + OutsideReadsMarkdown(outside_reads) + "---\n" +
		                             preview.instructions + "\n";
		std::string parse_error;
		const auto imported = ParseMarkdown(target, request.workspace_scope, markdown, &parse_error);
		if (!imported.has_value()) return fail(uam::strings::NonEmptyOrFallback(parse_error, "The imported UAM agent is invalid."));
		if (!uam::io::WriteTextFile(target, markdown)) return fail("The imported UAM agent could not be written atomically.");
		if (imported_out != nullptr) *imported_out = *imported;
		if (error_out != nullptr) error_out->clear();
		return true;
	}

	bool AgentDefinitionService::SaveGlobalAgent(const std::filesystem::path& data_root, const AgentDefinition& agent, std::string* error_out,
	                                             bool replace_permissions, bool must_be_new)
	{
		const auto fail = [&](const std::string& message) { if (error_out != nullptr) *error_out = message; return false; };
		const std::string id = uam::strings::TrimAndLowerAscii(agent.id);
		if (!ValidId(id) || id == "build" || id == "plan") return fail("Use up to 64 lowercase letters, numbers or dashes for the agent name, with no dash at either end. Build and Plan are built in.");
		if (agent.description.find_first_of("\"\r\n") != std::string::npos) return fail("The description must be one line without double quotes.");
		const std::filesystem::path root = data_root / "agents";
		std::error_code create_error;
		std::filesystem::create_directories(root, create_error);
		if (create_error || !PathComponentsAreSafe(data_root, root) || uam::paths::IsLinkOrReparsePointNoThrow(root)) return fail("The agent directory could not be created safely.");
		const std::filesystem::path target = root / (id + ".md");
		std::string previous;
		if (must_be_new && uam::paths::PathExistsNoThrow(target)) return fail("An agent named " + id + " already exists. Choose another name.");
		if (uam::paths::PathExistsNoThrow(target) && !uam::io::TryReadTextFile(target, previous)) return fail("The existing agent could not be read.");
		std::string permission = agent.open_code_permission_json;
		std::string ceiling;
		// An edit that does not show command limits never changes them: the saved file keeps its own.
		agent_command_limits::Limits command_limits = agent.command_limits;
		std::string outside_reads = agent.outside_reads;
		if (!previous.empty())
		{
			std::string ceiling_error;
			if (const auto stored = ParseMarkdown(target, false, previous, &ceiling_error))
			{
				ceiling = stored->max_workspace_access;
				if (!replace_permissions)
				{
					command_limits = stored->command_limits;
					outside_reads = stored->outside_reads;
				}
			}
			// An unreadable stored file keeps its recorded command limits rather than dropping them: refuse the edit.
			else if (previous.find("\nallowCommands:") != std::string::npos || previous.find("\ndenyCommands:") != std::string::npos)
				return fail("This agent's file has command limits that could not be read; fix the file before editing it here.");
			// An unreadable stored file still keeps a recorded read-only limit rather than dropping it.
			else if (previous.find("\nmaxWorkspaceAccess:") != std::string::npos) ceiling = "read";
			if (ceiling == "read" && agent.workspace_access != "read")
				return fail("workspaceAccess: this agent was imported from a read-only source, so it stays read-only.");
			std::string previous_policy, policy_error;
			if (!CapturedOpenCodePermission(id, previous, previous_policy, &policy_error)) return fail(policy_error);
			if (!previous_policy.empty())
			{
				if (!permission.empty() && permission != previous_policy) return fail("Editing cannot change the imported OpenCode permission policy.");
				permission = previous_policy;
			}
		}
		if (!permission.empty())
		{
			if (!agent.delegates.empty()) return fail("delegates: an agent with imported tool rules cannot delegate.");
			if (replace_permissions && !command_limits.Empty()) return fail("This agent keeps the tool rules it was imported with, which run only in OpenCode. Command limits run only in Copilot CLI, so it cannot have both.");
			// Read access may only tighten the imported rules; write access cannot reopen denied edits.
			if (agent.workspace_access == "read") permission = provider_agent_import::TightenPolicyForRead(permission);
			else if (!provider_agent_import::ValidStoredPolicy(permission, agent.workspace_access))
				return fail("workspaceAccess: the imported tool rules deny edits, so this agent stays read-only.");
		}

		const std::string markdown = "---\nversion: 1\nname: " + id + "\ndescription: \"" + agent.description +
		                             "\"\nmode: " + agent.mode + "\nworkspaceAccess: " + agent.workspace_access +
		                             (ceiling == "read" ? "\nmaxWorkspaceAccess: read" : "") +
		                             "\nskills: " + IdListMarkdown(agent.skills) + "\ndelegates: " + IdListMarkdown(agent.delegates) +
		                             "\n" + (permission.empty() ? "" : "openCodePermission: " + permission + "\n") +
		                             CommandLimitsMarkdown(command_limits) + OutsideReadsMarkdown(outside_reads) + "---\n" + uam::strings::Trim(agent.instructions) + "\n";
		std::string validation_error;
		if (!ParseMarkdown(target, false, markdown, &validation_error)) return fail(uam::strings::NonEmptyOrFallback(validation_error, "The agent is invalid."));
		if (!uam::io::WriteTextFile(target, markdown)) return fail("The agent could not be written.");
		std::uintmax_t bytes = 0;
		std::string parse_error;
		if (!ParseFile(root, target, false, &bytes, &parse_error))
		{
			// Never leave an invalid definition behind; restore the previous file or remove the new one.
			if (previous.empty()) std::filesystem::remove(target, create_error);
			else (void)uam::io::WriteTextFile(target, previous);
			return fail(uam::strings::NonEmptyOrFallback(parse_error, "The agent is invalid."));
		}
		if (error_out != nullptr) error_out->clear();
		return true;
	}

	bool AgentDefinitionService::DeleteGlobalAgent(const std::filesystem::path& data_root, const std::string& id, std::string* error_out)
	{
		const std::filesystem::path root = data_root / "agents";
		const std::filesystem::path target = root / (id + ".md");
		std::error_code error;
		if (!ValidId(id) || id == "build" || id == "plan" || !PathComponentsAreSafe(data_root, root) || !std::filesystem::remove(target, error) || error)
		{
			if (error_out != nullptr) *error_out = "The agent could not be deleted.";
			return false;
		}
		return true;
	}

	std::string AgentDefinitionService::ExecutionCapabilityForProvider(const std::string& provider_id)
	{
		const std::string provider = provider_ids::NormalizeCliProviderAliasOrSelf(provider_id);
		if (provider == provider_ids::kOpenCodeCli) return "opencode-native-agent-config";
		if (provider == provider_ids::kCopilotCli) return "copilot-native-agent-plugin";
		return "uam-prompt-injected";
	}

	std::string AgentDefinitionService::LaunchExecutionCapability(const AppSettings& settings, const std::string& provider_id,
	                                                              const std::string& execution_host_id, const std::string& captured_capability)
	{
		const CentralProviderConfiguration& central = settings.central_provider_configuration;
		if (provider_chat_defaults::ForProvider(settings, provider_id, execution_host_id).feature_preference == "provider") return "provider-native";
		if (central.enabled || central_configuration::McpEnabled(central, provider_id, execution_host_id, "shared-setup", central.enabled)) return "uam-central-native-setup";
		return execution_host_id == execution_hosts::kLocalHostId ? captured_capability : "uam-prompt-injected";
	}

	bool AgentDefinitionService::DecodeCapturedPrimary(const std::string& agent_id, const std::string& snapshot,
	                                                   AgentDefinition& definition, std::string* error_out)
	{
		std::string error;
		if (error_out) error_out->clear();
		// Historical captures retain their exact policy and hash; only new selection uses v2.
		for (const bool legacy_v1 : {false, true})
		{
			if (const auto builtin = BuiltInPrimary(agent_id, legacy_v1); builtin && snapshot == builtin->markdown_snapshot)
			{
				definition = *builtin;
				return true;
			}
		}
		const auto captured = ValidId(agent_id) && !snapshot.empty() && snapshot.size() <= kMaxDefinitionBytes && !HasDisallowedControl(snapshot)
		    ? ParseMarkdown(std::filesystem::path(agent_id + ".md"), false, snapshot, &error) : std::nullopt;
		if (!captured || (captured->mode != "primary" && captured->mode != "both"))
		{
			if (error_out) *error_out = "The original captured primary agent definition is unavailable or invalid.";
			return false;
		}
		definition = *captured;
		return true;
	}

	bool AgentDefinitionService::CapturedOpenCodePermission(const std::string& agent_id, const std::string& snapshot,
	                                                        std::string& permission_json, std::string* error_out)
	{
		permission_json.clear();
		if (error_out != nullptr) error_out->clear();
		std::istringstream lines(snapshot);
		std::string line;
		if (!std::getline(lines, line)) return true;
		const bool has_frontmatter = uam::strings::Trim(line) == "---";
		bool bound = !has_frontmatter && Unquote(line.substr(0, line.find(':'))) == "openCodePermission";
		while (std::getline(lines, line))
		{
			if (has_frontmatter && uam::strings::Trim(line) == "---") break;
			const std::string key = Unquote(line.substr(0, line.find(':')));
			if (key == "openCodePermission") bound = true;
		}
		if (!bound) return true;
		std::string error;
		const std::optional<AgentDefinition> definition = has_frontmatter && ValidId(agent_id) && snapshot.size() <= kMaxDefinitionBytes && !HasDisallowedControl(snapshot)
		    ? ParseMarkdown(std::filesystem::path(agent_id + ".md"), false, snapshot, &error) : std::nullopt;
		if (!definition || definition->open_code_permission_json.empty())
		{
			if (error_out != nullptr) *error_out = "The captured OpenCode permission policy is invalid.";
			return false;
		}
		permission_json = definition->open_code_permission_json;
		return true;
	}

	bool AgentDefinitionService::CapturedCommandLimits(const std::string& agent_id, const std::string& snapshot,
	                                                   agent_command_limits::Limits& limits, bool* writable_snapshot)
	{
		limits = {};
		if (writable_snapshot) *writable_snapshot = false;
		if (snapshot.empty()) return true;
		for (const bool legacy_v1 : {false, true})
		{
			if (const auto builtin = BuiltInPrimary(agent_id, legacy_v1); builtin && snapshot == builtin->markdown_snapshot)
			{
				if (writable_snapshot) *writable_snapshot = builtin->workspace_access == "write";
				return true;
			}
		}
		std::string error;
		const std::optional<AgentDefinition> definition = ValidId(agent_id) && snapshot.size() <= kMaxDefinitionBytes && !HasDisallowedControl(snapshot)
		    ? ParseMarkdown(std::filesystem::path(agent_id + ".md"), false, snapshot, &error) : std::nullopt;
		if (!definition)
		{
			// Unreadable: the caller refuses every command rather than guessing the file had no limits.
			limits.deny = {"**"};
			return false;
		}
		limits = definition->command_limits;
		if (writable_snapshot) *writable_snapshot = definition->workspace_access == "write";
		return true;
	}

	std::string AgentDefinitionService::CapturedOutsideReads(const std::string& agent_id, const std::string& snapshot)
	{
		if (snapshot.empty() || !IsCustomAgentId(agent_id)) return {};
		std::string error;
		const std::optional<AgentDefinition> definition = ValidId(agent_id) && snapshot.size() <= kMaxDefinitionBytes && !HasDisallowedControl(snapshot)
		    ? ParseMarkdown(std::filesystem::path(agent_id + ".md"), false, snapshot, &error) : std::nullopt;
		return definition ? definition->outside_reads : "ask";
	}

	std::string AgentDefinitionService::CommandLimitsRouteRefusal(const std::string& provider_id, const std::string& execution_capability,
	                                                              [[maybe_unused]] bool local_writable_chat)
	{
		// Each route must deliver every shell command to UAM as a permission request or disable the shell at launch.
		if (execution_capability == "terminal")
			return "CLI View runs commands in the provider's own terminal without asking UAM, so it cannot keep this agent's command limits.";
		if (execution_capability == "provider-native")
			return "Provider features replace UAM's agent handling and cannot keep this agent's command limits.";
		const std::string provider = provider_ids::NormalizeCliProviderAliasOrSelf(provider_id);
		if (provider == provider_ids::kClaudeCli)
			return "Claude Code can run shell commands without asking UAM, so it cannot keep this agent's command limits.";
		if (provider == provider_ids::kOpenCodeCli)
			return "OpenCode can run shell commands outside UAM's approval path, so it cannot keep this agent's command limits.";
		if (provider == provider_ids::kGeminiCli)
			return "Gemini CLI cannot reliably load the shell restrictions this agent needs, so it cannot keep this agent's command limits.";
		if (provider == provider_ids::kCopilotCli)
		{
#if defined(__APPLE__) && defined(__aarch64__)
			if (local_writable_chat && execution_capability == "copilot-native-agent-plugin")
				return {}; // The native runtime verifies the running version and policy before accepting input.
#endif
			return "Copilot command limits require a writable local Chat on Apple silicon with Copilot CLI 1.0.112.";
		}
		if (provider == provider_ids::kCodexCli)
			return "Codex runs commands inside its sandbox without asking UAM, so it cannot keep this agent's command limits.";
		if (provider == provider_ids::kAntigravityCli)
			return "Antigravity answers its own permission prompts, so it cannot keep this agent's command limits.";
		return "This provider cannot keep this agent's command limits.";
	}

	bool AgentDefinitionService::ValidateCapturedRuntimePolicy(const std::string& agent_id, const std::string& snapshot,
	                                                           const std::string& provider_id, const std::string& execution_capability,
	                                                           std::string* error_out, bool inherited_command_limits, bool local_writable_chat)
	{
		agent_command_limits::Limits own_limits;
		bool writable_snapshot = false;
		(void)CapturedCommandLimits(agent_id, snapshot, own_limits, &writable_snapshot);
		if (inherited_command_limits || !own_limits.Empty())
		{
			if (std::string refusal = CommandLimitsRouteRefusal(provider_id, execution_capability, writable_snapshot && local_writable_chat); !refusal.empty())
			{
				if (error_out != nullptr) *error_out = std::move(refusal);
				return false;
			}
		}
		std::string permission;
		if (!CapturedOpenCodePermission(agent_id, snapshot, permission, error_out)) return false;
		if (permission.empty()) return true;
		if (provider_ids::NormalizeCliProviderAliasOrSelf(provider_id) != provider_ids::kOpenCodeCli ||
		    execution_capability != "opencode-native-agent-config")
		{
			if (error_out != nullptr) *error_out = "This imported permission policy requires local structured OpenCode with its isolated native agent configuration.";
			return false;
		}
		// OpenCode applies inline agent definitions after its native agent files and environment policy.
		const char* inline_config = std::getenv("OPENCODE_CONFIG_CONTENT");
		if (inline_config != nullptr && inline_config[0] != '\0')
		{
			std::size_t length = 0;
			while (length <= kMaxFrontmatterBytes && inline_config[length] != '\0') ++length;
			const nlohmann::json config = length <= kMaxFrontmatterBytes
			    ? nlohmann::json::parse(inline_config, inline_config + length, nullptr, false) : nlohmann::json();
			if (!config.is_object() || config.contains("agent") || config.contains("default_agent") || config.contains("mode"))
			{
				if (error_out != nullptr) *error_out = "The imported permission policy cannot run with the current OPENCODE_CONFIG_CONTENT setting; adjust it before retrying.";
				return false;
			}
		}
		return true;
	}

	bool AgentDefinitionService::IsCustomAgentId(std::string_view agent_id)
	{
		return !agent_id.empty() && agent_id != "build" && agent_id != "plan";
	}

	std::string AgentDefinitionService::OpenCodeNativeSkillRule(const std::string& agent_id, const std::string* definition_snapshot,
	                                                           const std::string& permission_json)
	{
		if (!IsCustomAgentId(agent_id)) return {};
		std::vector<std::string> approved;
		AgentDefinition definition;
		if (definition_snapshot != nullptr && DecodeCapturedPrimary(agent_id, *definition_snapshot, definition) && !definition.built_in)
			approved = definition.skills;
		// Approved names ask, as every other tool does; an agent rule that could refuse skills or everything keeps them denied.
		const nlohmann::json permission = permission_json.empty()
		    ? nlohmann::json::object() : nlohmann::json::parse(permission_json, nullptr, false);
		std::string approved_decision = permission.is_object() ? "ask" : "deny";
		for (const char* key : {"skill", "*"})
			if (permission.is_object() && permission.contains(key) && permission[key] != "ask" && permission[key] != "allow") approved_decision = "deny";
		nlohmann::ordered_json rule{{"*", "deny"}};
		for (const std::string& name : approved) rule[name] = approved_decision;
		return rule.dump();
	}

	bool AgentDefinitionService::PrepareRuntimeAdapter(const std::filesystem::path& data_root,
	                                                   const std::string& chat_id,
	                                                   const std::string& provider_id,
	                                                   const std::string& agent_id,
	                                                   const std::string& instructions,
	                                                   ProviderAgentRuntimeAdapter* adapter_out,
	                                                   std::string* error_out,
	                                                   const std::string* definition_snapshot,
	                                                   bool inherited_command_limits,
	                                                   bool local_writable_chat)
	{
		if (adapter_out == nullptr || data_root.empty() || chat_id.empty() || !ValidId(agent_id) ||
		    instructions.empty() || instructions.size() > kMaxInstructionsBytes || HasDisallowedControl(instructions))
		{
			if (error_out != nullptr) *error_out = "The UAM agent runtime snapshot is invalid.";
			return false;
		}
		ProviderAgentRuntimeAdapter adapter;
		adapter.execution_capability = ExecutionCapabilityForProvider(provider_id);
		std::string captured_permission;
		if (definition_snapshot != nullptr &&
		    (!ValidateCapturedRuntimePolicy(agent_id, *definition_snapshot, provider_id, adapter.execution_capability, error_out,
		                                    inherited_command_limits, local_writable_chat) ||
		     !CapturedOpenCodePermission(agent_id, *definition_snapshot, captured_permission, error_out))) return false;
		if (adapter.execution_capability == "uam-prompt-injected")
		{
			*adapter_out = std::move(adapter);
			return true;
		}

		const std::string provider = provider_ids::NormalizeCliProviderAliasOrSelf(provider_id);
		const std::string key = uam::hashing::Hex64Padded(
		    uam::hashing::Fnv1a64(chat_id + "\n" + provider));
		const std::string native_id = "uam-" + key;
		adapter.directory = data_root / "runtime" / "agent-adapters" / key;
		provider_setup_copies::MarkUsed(adapter.directory);
		// Rewritten from the captured snapshot on every launch, so these are reconstructible launch files:
		// a durable sync here would block prompt admission on the UI thread (#526).
		if (uam::paths::IsLinkOrReparsePointNoThrow(adapter.directory) ||
		    !uam::paths::CreateDirectoriesNoThrow(adapter.directory))
		{
			if (error_out != nullptr) *error_out = "Could not create isolated UAM agent runtime storage.";
			return false;
		}

		if (provider == provider_ids::kOpenCodeCli)
		{
			const std::filesystem::path agents = adapter.directory / "agent";
			nlohmann::ordered_json permission{{"*", "ask"},
			                                {"task", "deny"},
			                                {"uam-computer_computer_observe", "allow"},
			                                {"uam-computer_computer_action", "allow"}};
			if (!captured_permission.empty())
			{
				permission = nlohmann::ordered_json::parse(captured_permission);
				permission["task"] = "deny";
				permission["uam-computer_computer_observe"] = "deny";
				permission["uam-computer_computer_action"] = "deny";
			}
			// A custom agent's skill allowlist also covers OpenCode's own skill tool, which "*": ask would otherwise offer.
			const std::string skill_rule = OpenCodeNativeSkillRule(agent_id, definition_snapshot, captured_permission);
			std::string skill_yaml;
			if (!skill_rule.empty())
			{
				permission["skill"] = nlohmann::ordered_json::parse(skill_rule);
				skill_yaml = "  skill:\n";
				for (const auto& [name, decision] : permission["skill"].items())
					skill_yaml += "    " + nlohmann::json(name).dump() + ": " + decision.get<std::string>() + "\n";
			}
			const nlohmann::ordered_json config{{"$schema", "https://opencode.ai/config.json"},
			                                    {"default_agent", native_id}, {"subagent_depth", 0},
			                                    {"experimental", {{"mcp_timeout", 120000}}}, {"permission", permission}};
			const std::string config_text = captured_permission.empty() ? nlohmann::json(config).dump(2) : config.dump(2);
			if (uam::paths::IsLinkOrReparsePointNoThrow(agents) || !uam::paths::CreateDirectoriesNoThrow(agents) ||
			    !uam::io::WriteCacheFile(adapter.directory / "opencode.json", config_text + "\n") ||
			    !uam::io::WriteCacheFile(agents / (native_id + ".md"),
			                            (captured_permission.empty()
			                                ? "---\ndescription: UAM-managed agent\nmode: primary\npermission:\n  \"*\": ask\n  task: deny\n  uam-computer_computer_observe: allow\n  uam-computer_computer_action: allow\n" + skill_yaml + "---\n"
			                                : "---\ndescription: UAM-managed agent\nmode: primary\npermission: " + permission.dump() + "\n---\n") + instructions + "\n"))
			{
				if (error_out != nullptr) *error_out = "Could not write the isolated OpenCode agent configuration.";
				return false;
			}
			adapter.launch_environment.emplace_back("OPENCODE_CONFIG_DIR", uam::paths::Utf8PathString(adapter.directory));
			adapter.inject_in_prompt = false;
		}
		else
		{
			const std::filesystem::path agents = adapter.directory / "agents";
			if (uam::paths::IsLinkOrReparsePointNoThrow(agents) || !uam::paths::CreateDirectoriesNoThrow(agents) ||
			    !uam::io::WriteCacheFile(adapter.directory / "plugin.json",
			                            nlohmann::json{{"name", "uam-agent-" + key},
			                                           {"description", "UAM-managed runtime agent"},
			                                           {"version", "1.0.0"}, {"agents", "agents/"}}.dump(2) + "\n") ||
			    !uam::io::WriteCacheFile(agents / (native_id + ".agent.md"),
			                            "---\nname: " + native_id + "\ndescription: UAM-managed agent\ninfer: false\n---\n" + instructions + "\n"))
			{
				if (error_out != nullptr) *error_out = "Could not write the isolated Copilot agent plugin.";
				return false;
			}
			adapter.launch_arguments = {"--plugin-dir", uam::paths::Utf8PathString(adapter.directory),
			                            "--agent", native_id,
			                            "--excluded-tools=task,read_agent,list_agents,write_agent"};
			adapter.inject_in_prompt = false;
		}
		*adapter_out = std::move(adapter);
		if (error_out != nullptr) error_out->clear();
		return true;
	}
} // namespace uam
