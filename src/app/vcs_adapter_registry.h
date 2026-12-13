#pragma once

#include <nlohmann/json.hpp>

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

/// External VCS adapters the person registered in Settings (#522, protocol v1 in docs/reference/vcs-adapter-protocol.md).
/// The registry is read only from UAM's own data folder and written only by the desktop Settings bridge, never from a
/// repository, chat or agent. An approval covers the exact command line, the executable's SHA-256 and every file in
/// the adapter's own folder; any change to them needs the person to allow the adapter again. Nothing here launches.
namespace uam::vcs_adapter
{
	inline constexpr std::string_view kConfigFileName = "vcs-adapters.json";
	inline constexpr std::size_t kMaxAdapters = 16;
	inline constexpr std::size_t kMaxNameBytes = 160; // 40 characters of up to four UTF-8 bytes each.
	inline constexpr std::size_t kMaxPathBytes = 4096;
	inline constexpr std::size_t kMaxArgumentCount = 32;
	inline constexpr std::size_t kMaxArgumentBytes = 4096;
	/// An adapter lives in a folder of its own; a folder larger than this is treated as shared with other programs.
	inline constexpr std::size_t kMaxFolderFiles = 2000;
	inline constexpr std::uintmax_t kMaxFolderBytes = 256ULL * 1024ULL * 1024ULL;

	struct AdapterRegistration
	{
		std::string id;
		std::string name;
		/// Absolute path of the program UAM starts; never resolved through PATH.
		std::string executable;
		std::vector<std::string> arguments;
		/// The fingerprint the person allowed after seeing the command; empty until then.
		std::string approved_fingerprint;
		bool operator==(const AdapterRegistration&) const = default;
	};

	struct Registry
	{
		std::vector<AdapterRegistration> adapters;
		bool operator==(const Registry&) const = default;
	};

	/// <summary>The folders an approval covers, every file in each: the program's own folder, and for an interpreter
	/// command such as `python3 /opt/folder-adapter/adapter.py` (an absolute existing file as the first argument) that
	/// script's folder too. An interpreter in a shared system folder is covered by its own hash, not its folder.</summary>
	std::vector<std::filesystem::path> AdapterFolders(const AdapterRegistration& adapter);
	/// <summary>The command for people to read before allowing it. Quoting is for display only.</summary>
	std::string DisplayCommand(const AdapterRegistration& adapter);
	/// <summary>One plain line why the adapter cannot be registered or launched, or empty. Refuses an executable,
	/// script or adapter folder inside any of `workspaces`, and a shared system or home folder.</summary>
	std::string ValidationError(const AdapterRegistration& adapter, const std::vector<std::filesystem::path>& workspaces);
	/// <summary>SHA-256 over the command line, the executable's content and every file in the adapter folder (path
	/// and content). Empty with one plain line in `error` when a file cannot be read, a covered folder holds a link or
	/// anything but files and folders, or the folders are too large. Reads every byte; call it off the UI thread.</summary>
	std::string ComputeFingerprint(const AdapterRegistration& adapter, std::string& error);
	/// <summary>For showing state only: the last full fingerprint while no covered file's path, size or modification time
	/// changed, otherwise a full ComputeFingerprint. Approval and launch use ComputeFingerprint.</summary>
	std::string DisplayFingerprint(const AdapterRegistration& adapter, std::string& error);
	/// <summary>True when the adapter is valid and its current fingerprint is the one the person allowed.</summary>
	bool IsApproved(const AdapterRegistration& adapter, const std::vector<std::filesystem::path>& workspaces);

	/// <summary>Adds a new adapter with a fresh id and no approval. Returns one plain line on refusal.</summary>
	std::string Add(Registry& registry, AdapterRegistration adapter, const std::vector<std::filesystem::path>& workspaces);
	/// <summary>Records the approval when `shown_fingerprint` is still the adapter's current fingerprint. Hashes once.</summary>
	std::string Approve(Registry& registry, std::string_view id, std::string_view shown_fingerprint, const std::vector<std::filesystem::path>& workspaces);
	bool Remove(Registry& registry, std::string_view id);
	const AdapterRegistration* Find(const Registry& registry, std::string_view id);

	nlohmann::json ToJson(const Registry& registry);
	bool FromJson(const nlohmann::json& value, Registry& out, std::string* error);
	std::filesystem::path ConfigPath(const std::filesystem::path& data_root);
	/// <summary>A missing file is an empty registry.</summary>
	bool Load(const std::filesystem::path& data_root, Registry& out, std::string* error);
	bool Save(const std::filesystem::path& data_root, const Registry& registry, std::string* error);
} // namespace uam::vcs_adapter
