#include "app/vcs_adapter_registry.h"

#include "common/paths/path_utils.h"
#include "common/platform/platform_incremental_sha256.h"
#include "common/utils/env_utils.h"
#include "common/utils/io_utils.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <optional>
#include <random>
#include <system_error>

#if !defined(_WIN32)
#include <unistd.h>
#endif

namespace uam::vcs_adapter
{
	namespace
	{
		constexpr int kSavedVersion = 1;
		namespace fs = std::filesystem;

		bool HasControlCharacter(std::string_view value)
		{
			return std::ranges::any_of(value, [](char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7f; });
		}

		std::string Lower(std::string value)
		{
			std::ranges::transform(value, value.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
			return value;
		}

		bool IsRegularFile(const fs::path& path)
		{
			std::error_code error;
			return std::filesystem::is_regular_file(path, error) && !error;
		}

		bool SamePath(const fs::path& left, const fs::path& right)
		{
#if defined(_WIN32)
			return Lower(uam::paths::Utf8PathString(left.lexically_normal())) == Lower(uam::paths::Utf8PathString(right.lexically_normal()));
#else
			return left.lexically_normal() == right.lexically_normal();
#endif
		}

		/// Inside by text and again after resolving links, so neither a `..` nor a symbolic link hides a workspace file.
		bool IsInside(const fs::path& root, const fs::path& candidate)
		{
			if (root.empty() || candidate.empty()) return false;
			const fs::path lexical_root = uam::paths::LexicallyNormalPath(root);
			const fs::path lexical_candidate = uam::paths::LexicallyNormalPath(candidate);
			return uam::paths::HasExactPathPrefix(lexical_candidate, lexical_root) || uam::paths::IsSameOrInsideRoot(root, candidate);
		}

		/// Folders shared with other programs; an approval of every file in them would be meaningless.
		std::vector<fs::path> SharedFolders()
		{
			std::vector<fs::path> folders;
#if defined(_WIN32)
			for (const char* name : {"SYSTEMROOT", "WINDIR", "ProgramFiles", "ProgramFiles(x86)", "ProgramW6432", "USERPROFILE", "TEMP", "TMP"})
				if (const std::optional<std::string> value = uam::env::GetNonEmptyString(name)) folders.push_back(uam::paths::PathFromUtf8(*value));
			if (const std::optional<std::string> root = uam::env::GetNonEmptyString("SYSTEMROOT"))
				folders.push_back(uam::paths::PathFromUtf8(*root) / "System32");
#else
			for (const char* folder : {"/", "/bin", "/sbin", "/usr", "/usr/bin", "/usr/sbin", "/usr/local", "/usr/local/bin", "/usr/local/sbin",
			         "/opt", "/opt/homebrew", "/opt/homebrew/bin", "/opt/local/bin", "/tmp", "/private/tmp", "/Applications", "/Users", "/home"})
				folders.emplace_back(folder);
			if (const std::optional<std::string> home = uam::env::GetNonEmptyString("HOME"))
			{
				const fs::path home_path = uam::paths::PathFromUtf8(*home);
				folders.push_back(home_path);
				for (const char* child : {"bin", ".local/bin", "Desktop", "Documents", "Downloads"}) folders.push_back(home_path / child);
			}
			if (const std::optional<std::string> tmp = uam::env::GetNonEmptyString("TMPDIR")) folders.push_back(uam::paths::PathFromUtf8(*tmp));
#endif
			return folders;
		}

		bool IsSharedFolder(const fs::path& folder)
		{
			const fs::path resolved = uam::paths::NormalizeExistingPath(folder);
			for (const fs::path& shared : SharedFolders())
				if (SamePath(folder, shared) || SamePath(resolved, uam::paths::NormalizeExistingPath(shared))) return true;
			return false;
		}

		bool HashFile(const fs::path& path, uam::platform::IncrementalSha256& hash)
		{
			std::ifstream input(path, std::ios::binary);
			if (!input) return false;
			std::array<char, 64 * 1024> buffer{};
			while (input)
			{
				input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
				const std::streamsize count = input.gcount();
				if (count > 0 && !hash.Add(std::string_view(buffer.data(), static_cast<std::size_t>(count)))) return false;
			}
			return input.eof();
		}

		std::string FileSha256(const fs::path& path)
		{
			uam::platform::IncrementalSha256 hash;
			return HashFile(path, hash) ? hash.Finish() : std::string{};
		}

		/// Length-prefixed, so no two different inputs produce the same hashed text.
		void AddField(uam::platform::IncrementalSha256& hash, std::string_view value, bool& ok)
		{
			ok = ok && hash.Add(std::to_string(value.size())) && hash.Add(":") && hash.Add(value);
		}

		std::string NewId()
		{
			std::random_device device;
			std::mt19937_64 generator(device());
			constexpr char kDigits[] = "0123456789abcdef";
			std::string id = "adapter-";
			for (int index = 0; index < 12; ++index) id.push_back(kDigits[generator() & 15]);
			return id;
		}

		std::string FieldValidationError(const AdapterRegistration& adapter)
		{
			const std::string name = uam::strings::Trim(adapter.name);
			if (name.empty()) return "Give the adapter a name.";
			if (name.size() > kMaxNameBytes) return "The adapter name is too long.";
			if (HasControlCharacter(name)) return "The adapter name must be one line.";
			if (adapter.executable.empty()) return "Set the full path of the adapter's program.";
			if (adapter.executable.size() > kMaxPathBytes || HasControlCharacter(adapter.executable)) return "The adapter's program path is not valid.";
			if (adapter.arguments.size() > kMaxArgumentCount) return "An adapter can have at most 32 arguments.";
			for (const std::string& argument : adapter.arguments)
				if (argument.size() > kMaxArgumentBytes || HasControlCharacter(argument)) return "Each adapter argument must be one line without control characters.";
			if (!adapter.approved_fingerprint.empty() && (adapter.approved_fingerprint.size() != 64 || adapter.approved_fingerprint.find_first_not_of("0123456789abcdef") != std::string::npos))
				return "The saved adapter approval is not valid.";
			return "";
		}
	} // namespace

	fs::path AdapterFolder(const AdapterRegistration& adapter)
	{
		for (const std::string& argument : adapter.arguments)
		{
			const fs::path candidate = uam::paths::PathFromUtf8(argument);
			if (candidate.is_absolute() && IsRegularFile(candidate)) return uam::paths::LexicallyNormalPath(candidate).parent_path();
		}
		return uam::paths::LexicallyNormalPath(uam::paths::PathFromUtf8(adapter.executable)).parent_path();
	}

	std::string DisplayCommand(const AdapterRegistration& adapter)
	{
		std::string display;
		const auto append = [&display](std::string_view part)
		{
			if (!display.empty()) display.push_back(' ');
			const bool plain = !part.empty() && std::ranges::all_of(part, [](char c)
			{
				return std::isalnum(static_cast<unsigned char>(c)) || std::string_view("_@%+=:,./-\\").find(c) != std::string_view::npos;
			});
			if (plain)
			{
				display += part;
				return;
			}
			display.push_back('"');
			for (const char c : part)
			{
				if (c == '"' || c == '\\' || c == '$' || c == '`') display.push_back('\\');
				display.push_back(c);
			}
			display.push_back('"');
		};
		append(adapter.executable);
		for (const std::string& argument : adapter.arguments) append(argument);
		return display;
	}

	std::string ValidationError(const AdapterRegistration& adapter, const std::vector<fs::path>& workspaces)
	{
		if (std::string error = FieldValidationError(adapter); !error.empty()) return error;
		const fs::path executable = uam::paths::PathFromUtf8(adapter.executable);
		if (!executable.is_absolute()) return "Use the full path of the adapter's program.";
		if (!IsRegularFile(executable)) return "The adapter's program was not found.";
#if defined(_WIN32)
		const std::string extension = Lower(uam::paths::Utf8PathString(executable.extension()));
		if (extension != ".exe" && extension != ".com") return "The adapter's program must be an .exe file; UAM never runs one through a shell.";
#else
		if (::access(executable.c_str(), X_OK) != 0) return "The adapter's program is not executable.";
#endif
		const fs::path folder = AdapterFolder(adapter);
		std::vector<fs::path> checked{executable, folder};
		for (const std::string& argument : adapter.arguments)
			if (const fs::path path = uam::paths::PathFromUtf8(argument); path.is_absolute()) checked.push_back(path);
		// A repository's content is not trusted, so nothing the adapter runs may come from a workspace.
		for (const fs::path& workspace : workspaces)
			for (const fs::path& path : checked)
				if (IsInside(workspace, path) || IsInside(path, workspace)) return "The adapter lies inside a workspace. Install it in a folder of its own.";
		if (IsSharedFolder(folder)) return "The adapter's folder is shared with other programs. Install it in a folder of its own.";
		return "";
	}

	std::string ComputeFingerprint(const AdapterRegistration& adapter, std::string& error)
	{
		error.clear();
		const fs::path executable = uam::paths::PathFromUtf8(adapter.executable);
		const fs::path folder = AdapterFolder(adapter);
		std::vector<std::pair<std::string, fs::path>> files;
		std::uintmax_t total = 0;
		std::error_code iterate_error;
		for (fs::recursive_directory_iterator it(folder, fs::directory_options::none, iterate_error), end; !iterate_error && it != end; it.increment(iterate_error))
		{
			std::error_code status_error;
			const fs::file_status status = it->symlink_status(status_error);
			if (status_error) break;
			if (fs::is_directory(status)) continue;
			if (files.size() >= kMaxFolderFiles)
			{
				error = "The adapter's folder holds too many files. Install it in a folder of its own.";
				return {};
			}
			files.emplace_back(uam::paths::PortablePathString(it->path().lexically_relative(folder)), it->path());
			if (fs::is_regular_file(status)) total += it->file_size(status_error);
			if (total > kMaxFolderBytes)
			{
				error = "The adapter's folder is too large to check. Install it in a folder of its own.";
				return {};
			}
		}
		if (iterate_error)
		{
			error = "The adapter's folder could not be read.";
			return {};
		}
		std::ranges::sort(files);
		uam::platform::IncrementalSha256 hash;
		bool ok = true;
		AddField(hash, "uam-vcs-adapter-approval-v1", ok);
		AddField(hash, adapter.executable, ok);
		AddField(hash, std::to_string(adapter.arguments.size()), ok);
		for (const std::string& argument : adapter.arguments) AddField(hash, argument, ok);
		const std::string executable_hash = FileSha256(executable);
		if (executable_hash.empty())
		{
			error = "The adapter's program could not be read.";
			return {};
		}
		AddField(hash, executable_hash, ok);
		AddField(hash, uam::paths::Utf8PathString(folder), ok);
		AddField(hash, std::to_string(files.size()), ok);
		for (const auto& [relative, path] : files)
		{
			AddField(hash, relative, ok);
			std::error_code link_error;
			if (fs::is_symlink(path, link_error))
			{
				// A link is covered by where it points, not followed out of the folder.
				AddField(hash, "link:" + uam::paths::Utf8PathString(fs::read_symlink(path, link_error)), ok);
				continue;
			}
			const std::string content = FileSha256(path);
			if (content.empty())
			{
				error = "A file in the adapter's folder could not be read.";
				return {};
			}
			AddField(hash, content, ok);
		}
		std::string result = ok ? hash.Finish() : std::string{};
		if (result.empty()) error = "The adapter's files could not be checked.";
		return result;
	}

	bool IsApproved(const AdapterRegistration& adapter, const std::vector<fs::path>& workspaces)
	{
		if (adapter.approved_fingerprint.empty() || !ValidationError(adapter, workspaces).empty()) return false;
		std::string error;
		return ComputeFingerprint(adapter, error) == adapter.approved_fingerprint;
	}

	std::string Add(Registry& registry, AdapterRegistration adapter, const std::vector<fs::path>& workspaces)
	{
		if (registry.adapters.size() >= kMaxAdapters) return "UAM keeps at most 16 adapters. Remove one first.";
		adapter.name = uam::strings::Trim(adapter.name);
		adapter.executable = uam::strings::Trim(adapter.executable);
		adapter.approved_fingerprint.clear();
		if (std::string error = ValidationError(adapter, workspaces); !error.empty()) return error;
		for (const AdapterRegistration& existing : registry.adapters)
			if (Lower(existing.name) == Lower(adapter.name)) return "An adapter with this name is already registered.";
		do adapter.id = NewId();
		while (Find(registry, adapter.id) != nullptr);
		registry.adapters.push_back(std::move(adapter));
		return "";
	}

	std::string Approve(Registry& registry, std::string_view id, std::string_view shown_fingerprint, const std::vector<fs::path>& workspaces)
	{
		const auto found = std::ranges::find(registry.adapters, id, &AdapterRegistration::id);
		if (found == registry.adapters.end()) return "This adapter is no longer registered.";
		if (std::string error = ValidationError(*found, workspaces); !error.empty()) return error;
		std::string error;
		const std::string current = ComputeFingerprint(*found, error);
		if (current.empty()) return error;
		// The person allows what they were shown; anything that changed since then is reviewed again.
		if (current != shown_fingerprint) return "The adapter's files changed. Review it again before allowing it.";
		found->approved_fingerprint = current;
		return "";
	}

	bool Remove(Registry& registry, std::string_view id)
	{
		return std::erase_if(registry.adapters, [id](const AdapterRegistration& adapter) { return adapter.id == id; }) > 0;
	}

	const AdapterRegistration* Find(const Registry& registry, std::string_view id)
	{
		const auto found = std::ranges::find(registry.adapters, id, &AdapterRegistration::id);
		return found == registry.adapters.end() ? nullptr : &*found;
	}

	nlohmann::json ToJson(const Registry& registry)
	{
		nlohmann::json adapters = nlohmann::json::array();
		for (const AdapterRegistration& adapter : registry.adapters)
			adapters.push_back({{"id", adapter.id}, {"name", adapter.name}, {"executable", adapter.executable}, {"arguments", adapter.arguments},
			    {"approvedFingerprint", adapter.approved_fingerprint}});
		return {{"version", kSavedVersion}, {"adapters", std::move(adapters)}};
	}

	bool FromJson(const nlohmann::json& value, Registry& out, std::string* error)
	{
		const auto fail = [error](std::string message)
		{
			if (error != nullptr) *error = std::move(message);
			return false;
		};
		if (!value.is_object() || !value.contains("version") || !value["version"].is_number_integer() || value["version"].get<int>() != kSavedVersion)
			return fail("The VCS adapter settings file is not in a format this version of UAM can read.");
		const auto adapters = value.find("adapters");
		if (adapters == value.end() || !adapters->is_array() || adapters->size() > kMaxAdapters) return fail("The VCS adapter settings file is damaged.");
		Registry parsed;
		for (const nlohmann::json& entry : *adapters)
		{
			AdapterRegistration adapter;
			const auto text = [&entry](const char* name, std::string& target)
			{
				if (!entry.contains(name) || !entry[name].is_string()) return false;
				target = entry[name].get<std::string>();
				return true;
			};
			if (!entry.is_object() || !text("id", adapter.id) || !text("name", adapter.name) || !text("executable", adapter.executable) ||
			    !text("approvedFingerprint", adapter.approved_fingerprint) || !entry.contains("arguments") || !entry["arguments"].is_array())
				return fail("The VCS adapter settings file is damaged.");
			for (const nlohmann::json& argument : entry["arguments"])
			{
				if (!argument.is_string()) return fail("The VCS adapter settings file is damaged.");
				adapter.arguments.push_back(argument.get<std::string>());
			}
			if (adapter.id.empty() || Find(parsed, adapter.id) != nullptr || !FieldValidationError(adapter).empty())
				return fail("The VCS adapter settings file is damaged.");
			parsed.adapters.push_back(std::move(adapter));
		}
		out = std::move(parsed);
		return true;
	}

	fs::path ConfigPath(const fs::path& data_root)
	{
		return data_root / fs::path(std::string(kConfigFileName));
	}

	bool Load(const fs::path& data_root, Registry& out, std::string* error)
	{
		const fs::path path = ConfigPath(data_root);
		std::error_code exists_error;
		if (!fs::exists(path, exists_error))
		{
			if (exists_error)
			{
				if (error != nullptr) *error = "The VCS adapter settings could not be read.";
				return false;
			}
			out = {};
			return true;
		}
		std::string text;
		if (!uam::io::TryReadTextFile(path, text))
		{
			if (error != nullptr) *error = "The VCS adapter settings could not be read.";
			return false;
		}
		const nlohmann::json parsed = nlohmann::json::parse(text, nullptr, false);
		if (parsed.is_discarded())
		{
			if (error != nullptr) *error = "The VCS adapter settings file is damaged.";
			return false;
		}
		return FromJson(parsed, out, error);
	}

	bool Save(const fs::path& data_root, const Registry& registry, std::string* error)
	{
		std::error_code create_error;
		fs::create_directories(data_root, create_error);
		if (create_error || !uam::io::AtomicWriteFile(ConfigPath(data_root), ToJson(registry).dump(2) + "\n"))
		{
			if (error != nullptr) *error = "The VCS adapter settings could not be saved.";
			return false;
		}
		return true;
	}
} // namespace uam::vcs_adapter
