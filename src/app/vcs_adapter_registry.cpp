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
#include <map>
#include <mutex>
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

		/// Invisible or reordering characters (zero-width, bidirectional overrides and isolates, no-break space) would make
		/// the shown command differ from what runs, so they are refused rather than displayed.
		bool HasMisleadingCharacter(std::string_view value)
		{
			for (std::size_t index = 0; index + 1 < value.size(); ++index)
			{
				const unsigned char first = static_cast<unsigned char>(value[index]);
				const unsigned char second = static_cast<unsigned char>(value[index + 1]);
				if (first == 0xC2 && (second == 0xA0 || second == 0xAD || (second >= 0x80 && second <= 0x9F))) return true; // U+00A0, U+00AD, C1 controls
				if (first == 0xD8 && second == 0x9C) return true; // U+061C
				if (index + 2 >= value.size()) continue;
				const unsigned char third = static_cast<unsigned char>(value[index + 2]);
				if (first == 0xE2 && second == 0x80 && ((third >= 0x8B && third <= 0x8F) || (third >= 0xA8 && third <= 0xAF))) return true; // U+200B-200F, U+2028-202F
				if (first == 0xE2 && second == 0x81 && third >= 0xA0 && third <= 0xAF) return true; // U+2060-206F
				if (first == 0xEF && second == 0xBB && third == 0xBF) return true; // U+FEFF
			}
			return false;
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
			if (HasMisleadingCharacter(name)) return "The adapter name cannot contain invisible or direction-changing characters.";
			if (adapter.executable.empty()) return "Set the full path of the adapter's program.";
			if (adapter.executable.size() > kMaxPathBytes || HasControlCharacter(adapter.executable) || HasMisleadingCharacter(adapter.executable))
				return "The adapter's program path is not valid.";
			if (adapter.arguments.size() > kMaxArgumentCount) return "An adapter can have at most 32 arguments.";
			for (const std::string& argument : adapter.arguments)
			{
				if (argument.size() > kMaxArgumentBytes || HasControlCharacter(argument)) return "Each adapter argument must be one line without control characters.";
				if (HasMisleadingCharacter(argument)) return "Adapter arguments cannot contain invisible or direction-changing characters.";
			}
			if (!adapter.approved_fingerprint.empty() && (adapter.approved_fingerprint.size() != 64 || adapter.approved_fingerprint.find_first_not_of("0123456789abcdef") != std::string::npos))
				return "The saved adapter approval is not valid.";
			return "";
		}
	} // namespace

	std::vector<fs::path> AdapterFolders(const AdapterRegistration& adapter)
	{
		const fs::path program_folder = uam::paths::LexicallyNormalPath(uam::paths::PathFromUtf8(adapter.executable)).parent_path();
		fs::path script_folder;
		if (!adapter.arguments.empty())
		{
			const fs::path script = uam::paths::PathFromUtf8(adapter.arguments.front());
			if (script.is_absolute() && IsRegularFile(script)) script_folder = uam::paths::LexicallyNormalPath(script).parent_path();
		}
		if (script_folder.empty()) return {program_folder};
		// An interpreter in a system folder is covered by its own hash; any other program folder is covered in full.
		if (IsSharedFolder(program_folder) || SamePath(program_folder, script_folder)) return {script_folder};
		return {program_folder, script_folder};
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
		const std::vector<fs::path> folders = AdapterFolders(adapter);
		std::vector<fs::path> files{executable};
		for (const std::string& argument : adapter.arguments)
			if (const fs::path path = uam::paths::PathFromUtf8(argument); path.is_absolute()) files.push_back(path);
		// A repository's content is not trusted, so nothing the adapter runs may come from a workspace. IsInside also
		// compares the targets links resolve to, so a link outside a workspace to a file inside one is refused.
		for (const fs::path& workspace : workspaces)
		{
			for (const fs::path& path : files)
				if (IsInside(workspace, path)) return "The adapter lies inside a workspace. Install it in a folder of its own.";
			for (const fs::path& folder : folders)
				if (IsInside(workspace, folder) || IsInside(folder, workspace)) return "The adapter lies inside a workspace. Install it in a folder of its own.";
		}
		for (const fs::path& folder : folders)
			if (IsSharedFolder(folder)) return "The adapter's folder is shared with other programs. Install it in a folder of its own.";
		return "";
	}

	namespace
	{
		struct CoveredFile
		{
			std::string key;
			fs::path path;
			std::uintmax_t size = 0;
			std::int64_t modified = 0;
		};

		/// Lists every file in the covered folders without reading them. Links, and anything but files and folders, are
		/// refused: a link could let a workspace file run under an approval that never saw it change.
		bool ListCoveredFiles(const std::vector<fs::path>& folders, std::vector<CoveredFile>& files, std::string& error)
		{
			std::uintmax_t total = 0;
			for (const fs::path& folder : folders)
			{
				std::error_code iterate_error;
				for (fs::recursive_directory_iterator it(folder, fs::directory_options::none, iterate_error), end; !iterate_error && it != end; it.increment(iterate_error))
				{
					std::error_code status_error;
					const fs::file_status status = it->symlink_status(status_error);
					if (status_error)
					{
						error = "The adapter's folder could not be read.";
						return false;
					}
					if (fs::is_symlink(status))
					{
						error = "The adapter's folder contains a link. Install the adapter as plain files in a folder of its own.";
						return false;
					}
					if (fs::is_directory(status)) continue;
					if (!fs::is_regular_file(status))
					{
						error = "The adapter's folder contains something other than files and folders.";
						return false;
					}
					if (files.size() >= kMaxFolderFiles)
					{
						error = "The adapter's folder holds too many files. Install it in a folder of its own.";
						return false;
					}
					CoveredFile file;
					file.path = it->path();
					file.key = uam::paths::Utf8PathString(folder) + "\n" + uam::paths::PortablePathString(it->path().lexically_relative(folder));
					file.size = it->file_size(status_error);
					const auto modified = it->last_write_time(status_error);
					if (status_error)
					{
						error = "The adapter's folder could not be read.";
						return false;
					}
					file.modified = static_cast<std::int64_t>(modified.time_since_epoch().count());
					total += file.size;
					if (total > kMaxFolderBytes)
					{
						error = "The adapter's folder is too large to check. Install it in a folder of its own.";
						return false;
					}
					files.push_back(std::move(file));
				}
				if (iterate_error)
				{
					error = "The adapter's folder could not be read.";
					return false;
				}
			}
			std::ranges::sort(files, {}, &CoveredFile::key);
			return true;
		}

		/// What the display cache compares: the command, the program and each covered file's path, size and time.
		std::string StatSignature(const AdapterRegistration& adapter, const std::vector<CoveredFile>& files)
		{
			std::string signature = DisplayCommand(adapter);
			std::error_code error;
			const fs::path executable = uam::paths::PathFromUtf8(adapter.executable);
			signature += "\n" + uam::paths::Utf8PathString(fs::canonical(executable, error)) + "\n" + std::to_string(fs::file_size(executable, error)) + "\n" +
			    std::to_string(static_cast<long long>(fs::last_write_time(executable, error).time_since_epoch().count()));
			for (const CoveredFile& file : files) signature += "\n" + file.key + "\n" + std::to_string(file.size) + "\n" + std::to_string(file.modified);
			return signature;
		}

		std::mutex& CacheMutex()
		{
			static std::mutex mutex;
			return mutex;
		}

		std::map<std::string, std::pair<std::string, std::string>>& Cache()
		{
			static std::map<std::string, std::pair<std::string, std::string>> cache;
			return cache;
		}
	} // namespace

	std::string ComputeFingerprint(const AdapterRegistration& adapter, std::string& error)
	{
		error.clear();
		const fs::path executable = uam::paths::PathFromUtf8(adapter.executable);
		const std::vector<fs::path> folders = AdapterFolders(adapter);
		std::vector<CoveredFile> files;
		if (!ListCoveredFiles(folders, files, error)) return {};
		uam::platform::IncrementalSha256 hash;
		bool ok = true;
		AddField(hash, "uam-vcs-adapter-approval-v2", ok);
		AddField(hash, adapter.executable, ok);
		// A program reached through a link is covered by where the link points and by that file's content.
		std::error_code resolve_error;
		AddField(hash, uam::paths::Utf8PathString(fs::canonical(executable, resolve_error)), ok);
		AddField(hash, std::to_string(adapter.arguments.size()), ok);
		for (const std::string& argument : adapter.arguments) AddField(hash, argument, ok);
		const std::string executable_hash = FileSha256(executable);
		if (executable_hash.empty())
		{
			error = "The adapter's program could not be read.";
			return {};
		}
		AddField(hash, executable_hash, ok);
		AddField(hash, std::to_string(files.size()), ok);
		for (const CoveredFile& file : files)
		{
			AddField(hash, file.key, ok);
			const std::string content = FileSha256(file.path);
			if (content.empty())
			{
				error = "A file in the adapter's folder could not be read.";
				return {};
			}
			AddField(hash, content, ok);
		}
		std::string result = ok ? hash.Finish() : std::string{};
		if (result.empty())
		{
			error = "The adapter's files could not be checked.";
			return {};
		}
		const std::lock_guard lock(CacheMutex());
		Cache()[adapter.id] = {StatSignature(adapter, files), result};
		return result;
	}

	std::string DisplayFingerprint(const AdapterRegistration& adapter, std::string& error)
	{
		error.clear();
		std::vector<CoveredFile> files;
		if (!ListCoveredFiles(AdapterFolders(adapter), files, error)) return {};
		{
			const std::lock_guard lock(CacheMutex());
			const auto found = Cache().find(adapter.id);
			if (found != Cache().end() && found->second.first == StatSignature(adapter, files)) return found->second.second;
		}
		return ComputeFingerprint(adapter, error);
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
