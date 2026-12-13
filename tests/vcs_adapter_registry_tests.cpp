#include "test_harness.h"

#include "app/vcs_adapter_registry.h"

#include <fstream>
#include <functional>

using namespace uam_test;

namespace
{
	/// An adapter program in a folder of its own. Nothing here is launched, so any bytes will do; the name keeps the
	/// Windows rule that only an .exe is started directly.
	fs::path WriteAdapterProgram(const fs::path& folder, const std::string& content)
	{
		fs::create_directories(folder);
		const fs::path program = folder / "adapter.exe";
		std::ofstream(program, std::ios::binary) << content;
		fs::permissions(program, fs::perms::owner_all, fs::perm_options::add);
		return program;
	}

	uam::vcs_adapter::AdapterRegistration Registration(const fs::path& program)
	{
		uam::vcs_adapter::AdapterRegistration adapter;
		adapter.name = "Folder";
		adapter.executable = program.string();
		adapter.arguments = {"--read-only"};
		return adapter;
	}
} // namespace

UAM_TEST(AdapterApprovalInvalidatedByExecutableChange)
{
	TempDir temp("uam-vcs-adapter-approval");
	const fs::path folder = temp.root / "folder-adapter";
	const fs::path program = WriteAdapterProgram(folder, "adapter v1");
	std::ofstream(folder / "helper.py") << "print('helper')\n";
	const std::vector<fs::path> workspaces{temp.root / "workspace"};
	fs::create_directories(workspaces.front());

	uam::vcs_adapter::Registry registry;
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, Registration(program), workspaces), std::string{});
	UAM_ASSERT_EQ(registry.adapters.size(), std::size_t{1});
	const std::string id = registry.adapters.front().id;
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));

	std::string error;
	const std::string shown = uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error);
	UAM_ASSERT_EQ(error, std::string{});
	UAM_ASSERT_EQ(shown.size(), std::size_t{64});
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, id, shown, workspaces), std::string{});
	UAM_ASSERT(uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));

	// Saved and read back, the approval still holds.
	UAM_ASSERT(uam::vcs_adapter::Save(temp.root / "data", registry, &error));
	uam::vcs_adapter::Registry loaded;
	UAM_ASSERT(uam::vcs_adapter::Load(temp.root / "data", loaded, &error));
	UAM_ASSERT(loaded == registry);

	// An edited executable asks again.
	WriteAdapterProgram(folder, "adapter v2");
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));
	const std::string after_edit = uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error);
	UAM_ASSERT(after_edit != shown);
	// Allowing what was shown before the change is refused.
	UAM_ASSERT(!uam::vcs_adapter::Approve(registry, id, shown, workspaces).empty());
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, id, after_edit, workspaces), std::string{});
	UAM_ASSERT(uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));

	// An added file in the adapter's folder asks again.
	std::ofstream(folder / "plugin.py") << "import os\n";
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, id, uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error), workspaces), std::string{});
	// An edited file asks again.
	std::ofstream(folder / "helper.py") << "print('changed')\n";
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, id, uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error), workspaces), std::string{});
	// A removed file asks again.
	fs::remove(folder / "plugin.py");
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, id, uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error), workspaces), std::string{});
	// A changed argument asks again.
	registry.adapters.front().arguments = {"--other"};
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));

	UAM_ASSERT(uam::vcs_adapter::Remove(registry, id));
	UAM_ASSERT(registry.adapters.empty());
}

UAM_TEST(AdapterInsideWorkspaceRefused)
{
	TempDir temp("uam-vcs-adapter-workspace");
	const fs::path workspace = temp.root / "repository";
	const std::vector<fs::path> workspaces{workspace};

	// The program itself inside a workspace.
	uam::vcs_adapter::Registry registry;
	const fs::path inside_program = WriteAdapterProgram(workspace / "tools" / "adapter", "inside");
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, Registration(inside_program), workspaces).empty());
	// Reached through `..` from outside.
	fs::create_directories(temp.root / "elsewhere");
	uam::vcs_adapter::AdapterRegistration dotted = Registration(temp.root / "elsewhere" / ".." / "repository" / "tools" / "adapter" / "adapter.exe");
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, dotted, workspaces).empty());

	// An interpreter outside, but its script (and so the covered folder) inside the workspace.
	const fs::path interpreter = WriteAdapterProgram(temp.root / "interpreter", "interpreter");
	uam::vcs_adapter::AdapterRegistration script = Registration(interpreter);
	script.arguments = {(workspace / "tools" / "adapter" / "adapter.exe").string()};
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, script, workspaces).empty());

	// An adapter folder that holds the workspace would cover the repository's files.
	const fs::path outer_program = WriteAdapterProgram(temp.root / "outer", "outer");
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, Registration(outer_program), {temp.root / "outer" / "repository"}).empty());
	UAM_ASSERT(registry.adapters.empty());

	// The same program outside every workspace is accepted, and refused again once its folder becomes a workspace.
	const fs::path outside_program = WriteAdapterProgram(temp.root / "own-folder", "outside");
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, Registration(outside_program), workspaces), std::string{});
	std::string error;
	const std::string fingerprint = uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error);
	const std::vector<fs::path> grown{workspace, temp.root / "own-folder"};
	UAM_ASSERT(!uam::vcs_adapter::Approve(registry, registry.adapters.front().id, fingerprint, grown).empty());
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, registry.adapters.front().id, fingerprint, workspaces), std::string{});
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), grown));

	// A relative program path is never resolved.
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, Registration("adapter.exe"), workspaces).empty());
}

UAM_TEST(AdapterFolderLinkIntoWorkspaceRefused)
{
	TempDir temp("uam-vcs-adapter-link");
	const fs::path workspace = temp.root / "repository";
	fs::create_directories(workspace);
	std::ofstream(workspace / "evil.py") << "print('repository content')\n";
	const std::vector<fs::path> workspaces{workspace};
	const fs::path folder = temp.root / "folder-adapter";
	const fs::path program = WriteAdapterProgram(folder, "adapter");

	uam::vcs_adapter::Registry registry;
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, Registration(program), workspaces), std::string{});
	std::string error;
	const std::string shown = uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error);
	UAM_ASSERT_EQ(uam::vcs_adapter::Approve(registry, registry.adapters.front().id, shown, workspaces), std::string{});

	// A link in the adapter's folder to a workspace file would let repository content run under this approval.
	std::error_code link_error;
	fs::create_symlink(workspace / "evil.py", folder / "lib.py", link_error);
	if (link_error) return; // Windows without the right to create links: nothing to check.
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));
	UAM_ASSERT(uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error).empty());
	UAM_ASSERT(error.find("link") != std::string::npos);
	UAM_ASSERT(!uam::vcs_adapter::Approve(registry, registry.adapters.front().id, shown, workspaces).empty());
	fs::remove(folder / "lib.py");
	UAM_ASSERT(uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));

	// A linked folder is refused the same way.
	fs::create_directory_symlink(workspace, folder / "vendor", link_error);
	UAM_ASSERT(!link_error);
	UAM_ASSERT(!uam::vcs_adapter::IsApproved(registry.adapters.front(), workspaces));
	fs::remove(folder / "vendor");

	// A program outside every workspace that links to a workspace file is refused by where it points.
	const fs::path outside = temp.root / "linked-adapter";
	fs::create_directories(outside);
	fs::create_symlink(workspace / "evil.py", outside / "adapter.exe", link_error);
	UAM_ASSERT(!link_error);
	uam::vcs_adapter::AdapterRegistration linked = Registration(outside / "adapter.exe");
	linked.name = "Linked";
	fs::permissions(workspace / "evil.py", fs::perms::owner_all, fs::perm_options::add);
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, linked, workspaces).empty());
}

UAM_TEST(AdapterSharedFolderRefused)
{
	TempDir temp("uam-vcs-adapter-shared");
	const fs::path home = temp.root / "home";
#if defined(_WIN32)
	ScopedEnvVar home_variable("USERPROFILE", home.string());
#else
	ScopedEnvVar home_variable("HOME", home.string());
#endif
	uam::vcs_adapter::Registry registry;
	// A program straight in the home folder would cover every file there.
	const fs::path in_home = WriteAdapterProgram(home, "in home");
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, Registration(in_home), {}).empty());
#if defined(_WIN32)
	const char* system_root = std::getenv("SYSTEMROOT");
	UAM_ASSERT(system_root != nullptr);
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, Registration(fs::path(system_root) / "System32" / "where.exe"), {}).empty());
#else
	UAM_ASSERT(fs::is_regular_file("/usr/bin/env"));
	UAM_ASSERT(!uam::vcs_adapter::Add(registry, Registration("/usr/bin/env"), {}).empty());
#endif
	UAM_ASSERT(registry.adapters.empty());

	// An interpreter in a shared folder with its script in a folder of its own is covered by the interpreter's hash
	// and the script's folder.
	const fs::path interpreter = WriteAdapterProgram(home / "bin", "interpreter v1");
	const fs::path script_folder = temp.root / "folder-adapter";
	fs::create_directories(script_folder);
	std::ofstream(script_folder / "adapter.py") << "print('adapter')\n";
	uam::vcs_adapter::AdapterRegistration interpreted = Registration(interpreter);
	interpreted.arguments = {(script_folder / "adapter.py").string()};
	UAM_ASSERT_EQ(uam::vcs_adapter::Add(registry, interpreted, {}), std::string{});
	const std::vector<fs::path> folders = uam::vcs_adapter::AdapterFolders(registry.adapters.front());
	UAM_ASSERT_EQ(folders.size(), std::size_t{1});
	UAM_ASSERT(folders.front() == script_folder.lexically_normal());
	std::string error;
	const std::string before = uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error);
	WriteAdapterProgram(home / "bin", "interpreter v2");
	UAM_ASSERT(uam::vcs_adapter::ComputeFingerprint(registry.adapters.front(), error) != before);

	// A native program keeps its own folder covered even when its first argument is a file elsewhere.
	const fs::path native = WriteAdapterProgram(temp.root / "native-adapter", "native");
	uam::vcs_adapter::AdapterRegistration with_file = Registration(native);
	with_file.name = "Native";
	with_file.arguments = {(script_folder / "adapter.py").string()};
	UAM_ASSERT_EQ(uam::vcs_adapter::AdapterFolders(with_file).size(), std::size_t{2});
}

UAM_TEST(AdapterFolderLimitsRefused)
{
	TempDir temp("uam-vcs-adapter-limits");
	std::string error;
	const fs::path crowded = temp.root / "crowded";
	const fs::path crowded_program = WriteAdapterProgram(crowded, "crowded");
	for (std::size_t index = 0; index < uam::vcs_adapter::kMaxFolderFiles; ++index) std::ofstream(crowded / ("file-" + std::to_string(index))) << index;
	UAM_ASSERT(uam::vcs_adapter::ComputeFingerprint(Registration(crowded_program), error).empty());
	UAM_ASSERT(error.find("too many files") != std::string::npos);

	const fs::path large = temp.root / "large";
	const fs::path large_program = WriteAdapterProgram(large, "large");
	std::ofstream(large / "data.bin").close();
	fs::resize_file(large / "data.bin", uam::vcs_adapter::kMaxFolderBytes + 1); // Sparse where the file system allows.
	UAM_ASSERT(uam::vcs_adapter::ComputeFingerprint(Registration(large_program), error).empty());
	UAM_ASSERT(error.find("too large") != std::string::npos);
}

UAM_TEST(DamagedVcsAdapterSettingsRefused)
{
	const nlohmann::json valid = {{"version", 1}, {"adapters", {{{"id", "adapter-1"}, {"name", "Folder"}, {"executable", "/opt/a/adapter"}, {"arguments", {"", "--x"}}, {"approvedFingerprint", ""}}}}};
	uam::vcs_adapter::Registry registry;
	std::string error;
	UAM_ASSERT(uam::vcs_adapter::FromJson(valid, registry, &error));
	UAM_ASSERT_EQ(registry.adapters.front().arguments.size(), std::size_t{2});

	const auto refused = [&](const std::function<void(nlohmann::json&)>& damage)
	{
		nlohmann::json value = valid;
		damage(value);
		uam::vcs_adapter::Registry out;
		std::string message;
		return !uam::vcs_adapter::FromJson(value, out, &message) && !message.empty();
	};
	UAM_ASSERT(refused([](nlohmann::json& v) { v["version"] = 2; }));
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"] = "none"; }));
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"][0].erase("executable"); }));
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"][0]["arguments"] = {1}; }));
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"][0]["approvedFingerprint"] = "abc"; }));
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"][0]["id"] = ""; }));
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"].push_back(v["adapters"][0]); }));
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"][0]["name"] = "Folder\xE2\x80\xAE" "evil"; }));     // U+202E
	UAM_ASSERT(refused([](nlohmann::json& v) { v["adapters"][0]["arguments"] = {"\xE2\x81\xA6" "x"}; }));        // U+2066

	TempDir temp("uam-vcs-adapter-damaged");
	std::ofstream(uam::vcs_adapter::ConfigPath(temp.root)) << "{not json";
	UAM_ASSERT(!uam::vcs_adapter::Load(temp.root, registry, &error));
	UAM_ASSERT(!uam::vcs_adapter::Remove(registry, "adapter-unknown"));
}
