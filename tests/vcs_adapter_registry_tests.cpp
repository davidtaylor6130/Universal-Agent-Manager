#include "test_harness.h"

#include "app/vcs_adapter_registry.h"

#include <fstream>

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
