#include "app/svn_branch_service.h"
#include "app/svn_failure.h"
#include "common/models/app_models.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_lease.h"
#include "common/utils/shell_escape.h"
#include "common/vcs/svn_environment.h"
#include "cef/branch_operation_dispatch.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string_view>
#ifndef _WIN32
#include <sys/wait.h>
#endif

// This isolated program does not link the diagnostic writer; the stub keeps what SvnFailureMessage logs for the checks.
namespace uam::diagnostics
{
	std::string g_log;
	void Write(std::string_view message) { g_log.append(message).push_back('\n'); }
}

namespace
{
	void Check(bool condition, const std::string& message) { if (!condition) throw std::runtime_error(message); }
	/// The exclusive lease now belongs to worktree cleanup alone; a branch switch holds a shared one, and
	/// AppState::branch_switch_folders keeps others out of the switched folder (svn_history_tests.cpp).
	void WorkspaceRemapLeaseCase()
	{
		uam::WorkspaceLeaseGate gate;
		{
			const auto switching = gate.TryAcquireMutation();
			Check(static_cast<bool>(switching) && static_cast<bool>(gate.TryAcquireMutation()), "a new chat, a commit or an update runs beside a branch switch");
			Check(!gate.TryAcquireCleanup(), "worktree cleanup waits for a branch switch");
		}
		auto exclusive = gate.TryAcquireCleanup();
		Check(static_cast<bool>(exclusive), "cleanup owns an exclusive workspace lease");
		bool remapped = false;
		// Same dispatch guard as the CEF router; the directory mutation is injected.
		const auto dispatch = [&](std::string_view action)
		{
			std::shared_ptr<uam::WorkspaceLeaseGate::Lease> lease;
			if (uam::RequiresWorkspaceMutationLease(action))
			{
				lease = gate.TryAcquireMutation();
				if (!lease) return false;
			}
			remapped = true;
			return true;
		};
		Check(!dispatch("createSession") && !remapped, "new workspace users wait for the cleanup lease");
		Check(!dispatch("renameFolder") && !remapped, "folder remapping waits for the cleanup lease");
		exclusive.reset();
		Check(dispatch("renameFolder") && remapped, "folder remapping resumes after the cleanup lease releases");
	}
	void BranchDispatchFailureCases()
	{
		for (int failed_stage : {1, 2})
		{
			uam::WorkspaceLeaseGate gate;
			std::unordered_set<std::string> operations;
			int responses = 0, switches = 0;
			const auto attempt = [&](int failure)
			{
				if (operations.contains("chat")) return false;
				auto lease = gate.TryAcquireMutation();
				if (!lease) return false;
				operations.insert("chat");
				const auto post = [&](int stage)
				{
					if (failure == stage) { ++responses; return false; }
					return true;
				};
				if (!uam::query_handler_async::DispatchBranchOperation(operations, "chat", [&]() { return post(1); })) return false;
				if (!uam::query_handler_async::DispatchBranchOperation(operations, "chat", [&]() { return post(2); })) return false;
				++switches;
				operations.erase("chat");
				return true;
			};
			Check(!attempt(failed_stage), "injected first/second branch post failure returns failure");
			Check(responses == 1 && switches == 0, "dispatcher sends only its single failure, no switch command");
			Check(operations.empty(), "failed branch dispatch clears the chat operation marker");
			{ auto next_lease = gate.TryAcquireCleanup(); Check(static_cast<bool>(next_lease), "failed request releases its lease"); }
			Check(attempt(0) && switches == 1 && operations.empty(), "later request remains eligible after either post failure");
		}
	}
	struct Fixture
	{
		std::filesystem::path directory = std::filesystem::canonical(std::filesystem::temp_directory_path()) / ("uam-svn-branch-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
		uam::SvnBranchScope scope;
		/// The working-copy root svn reports; a remote scope's path need not exist on this computer.
		std::filesystem::path wcroot;
		std::string url = "file:///private/repository/lines/main", revision = "2", head = "3", uuid = "same-repository";
		std::string listing = "<lists><list path=\"file:///private/repository/lines\"><entry kind=\"dir\"><name>main</name></entry><entry kind=\"dir\"><name>feature &amp; fix</name></entry><entry kind=\"file\"><name>readme</name></entry></list></lists>";
		std::string status;
		/// Depth of one child folder. svnversion marks anything but infinity with `P`, as it does folders the account cannot read.
		std::string inventory_depth = "infinity";
		/// Replaces svn's recursive depth listing, and svnversion's reply; `svnversion_ok` false is a client without svnversion.
		std::string inventory, version;
		/// Files `svn update --set-depth exclude` left out, and files added here: svn lists neither with a last change.
		bool excluded_file = false, added_file = false;
		bool svnversion_ok = true, inventory_ok = true;
		std::string info_xml;
		int inventory_reads = 0, sparse_inventory_read = 0;
		int switch_timeout = 0;
		bool externals = false;
		bool switch_ok = true, verify_switch = true;
		/// Report URLs after a switch as svn does, with these characters unescaped.
		bool plain_urls = false;
		int switches = 0, reads = 0, cleanups = 0;
		std::vector<std::string> switch_args;
		/// Set to make one command fail the way RunSvn reports it: no output, and svn's reason as the failure line.
		std::function<bool(const std::vector<std::string>&)> fails;
		std::string failure_text;
		Fixture()
		{
			std::filesystem::create_directories(directory / ".svn");
			scope = {directory, directory, {}, true};
			status = "<?xml version=\"1.0\" encoding=\"UTF-8\"?><status><target path=\"working-copy\"></target></status>";
		}
		~Fixture() { std::error_code ec; std::filesystem::remove_all(directory, ec); }
		std::string ChildDepth() const { return sparse_inventory_read != 0 && sparse_inventory_read == inventory_reads ? "empty" : inventory_depth; }
		uam::SvnBranchRunner Runner()
		{
			return [this](const std::vector<std::string>& args, int timeout, std::string& output, std::string& failure)
			{
				++reads;
				// Reads that visit every file have their own limit; the switch only ends when it hangs.
				const bool tree = args[0] == "svnversion" || args[0] == "status" || args[0] == "propget" || std::find(args.begin(), args.end(), "infinity") != args.end();
				Check(timeout > 0 && timeout <= (args[0] == "switch" ? 60 * 60 * 1000 : tree ? 120000 : args[0] == "cleanup" ? 60000 : 10000), "command timeout is bounded");
				if (args[0] == "cleanup") ++cleanups;
				if (fails && fails(args)) { failure = failure_text; return false; }
				if (args[0] == "svnversion")
				{
					++inventory_reads;
					if (!svnversion_ok) { failure = "svnversion is missing"; return false; }
					output = !version.empty() ? version : ChildDepth() == "infinity" ? revision : revision + "P";
					return true;
				}
				if (args[0] == "info")
				{
					if (args[2] == "--xml")
					{
						if (std::find(args.begin(), args.end(), "infinity") != args.end())
						{
							Check(excluded_file || added_file, "the long listing is read only when a file has no last change");
							output = "<?xml version=\"1.0\"?><info><entry path=\"copy/file\"><wc-info><depth>" + std::string(excluded_file ? "exclude" : "infinity") + "</depth></wc-info></entry></info>";
							return true;
						}
						output = info_xml.empty() ? "<?xml version=\"1.0\"?><info><entry kind=\"dir\" path=\"copy\"><wc-info><wcroot-abspath>" + uam::paths::Utf8PathString(wcroot.empty() ? directory : wcroot) + "</wcroot-abspath><depth>infinity</depth></wc-info></entry></info>" : info_xml;
						return true;
					}
					const auto& field = args[3];
					if (field == "depth" && args[4] == "--depth")
					{
						output = !inventory.empty() ? inventory : "infinity   copy\n" + ChildDepth() + "   copy/child\n           copy/child/file";
						if (!inventory_ok) { failure = "Command output exceeded the 4 MiB safety limit."; return false; }
					}
					else if (field == "depth") output = "infinity";
					else if (field == "url") output = url;
					else if (field == "repos-root-url") output = "file:///private/repository";
					else if (field == "repos-uuid") output = uuid;
					else if (field == "kind") output = "dir";
					else if (field == "revision") output = args.back().starts_with("file:") ? head : revision;
					else if (field == "last-changed-revision") output = args[4] != "--depth" ? "7" : "2          copy\n" + std::string(excluded_file || added_file ? "" : "2") + "           copy/child/file";
					else return false;
					output += '\n';
					return true;
				}
				if (args[0] == "list") { output = listing; return true; }
				if (args[0] == "status") { output = status; return true; }
				if (args[0] == "propget") { output = externals ? "<?xml version=\"1.0\"?><properties><target><property>external</property></target></properties>" : "<?xml version=\"1.0\"?><properties></properties>"; return true; }
				if (args[0] == "switch")
				{
					++switches; switch_args = args; switch_timeout = timeout;
					Check(std::find(args.begin(), args.end(), "--force") == args.end(), "no force");
					Check(std::find(args.begin(), args.end(), "--ignore-ancestry") == args.end(), "ancestry is required");
					if (switch_ok && verify_switch) { url = args[args.size() - 2]; url.erase(url.rfind('@')); revision = *std::next(std::find(args.begin(), args.end(), "-r")); }
					if (plain_urls)
						for (const auto& [escaped, plain] : {std::pair{"%2B", "+"}, std::pair{"%40", "@"}, std::pair{"%28", "("}, std::pair{"%29", ")"}})
							for (auto at = url.find(escaped); at != std::string::npos; at = url.find(escaped)) url.replace(at, 3, plain);
					return switch_ok;
				}
				return args[0] == "cleanup";
			};
		}
	};
	void SourceOwnershipCases()
	{
		for (int field = 0; field < 4; ++field)
		for (int relationship = 0; relationship < 4; ++relationship)
		{
			Fixture f;
			ChatSession selected; selected.id = "selected"; selected.folder_id = "folder"; selected.workspace_directory = uam::paths::Utf8PathString(f.directory);
			ChatFolder folder; folder.id = "folder"; folder.directory = selected.workspace_directory;
			ChatSession other; other.id = "snapshot"; other.workspace_worktree_directory = uam::paths::Utf8PathString(f.directory.parent_path() / "separate-snapshot");
			const auto source = relationship == 0 ? f.directory : relationship == 1 ? f.directory.parent_path() : relationship == 2 ? f.directory / "child" : f.directory.parent_path() / "unrelated-source";
			ChatFolder fallback; fallback.id = "other-folder"; fallback.directory = uam::paths::Utf8PathString(source);
			if (field == 0) other.workspace_source_directory = fallback.directory;
			else if (field == 1) other.workspace_directory = fallback.directory;
			else if (field == 2) other.workspace_worktree_directory = fallback.directory;
			else { other.workspace_worktree_directory.clear(); other.folder_id = fallback.id; }
			f.scope = uam::BuildSvnBranchScope(true, selected, {folder, fallback}, {selected, other});
			const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			if (relationship < 3)
			{
				// Listing only reads, so a shared working copy is listed with the reason its choices are greyed.
				Check(found.ok && found.switch_refusal.find("Another chat uses this SVN working copy") != std::string::npos, "shared working copy is listed with its switch refusal");
				const int reads = f.reads;
				const auto refused = uam::SwitchSvnBranch(f.scope, found.context, "^/lines/feature & fix", f.Runner());
				Check(!refused.ok && f.reads == reads && f.switches == 0 && refused.error == found.switch_refusal, "real scope builder refuses switching another snapshot's equal/ancestor/descendant source before any SVN operation");
			}
			else Check(found.ok && found.switch_refusal.empty(), "unrelated snapshot source remains eligible");
		}
		{
			Fixture f; ChatSession selected; selected.id = "selected"; selected.folder_id = "folder";
			ChatFolder folder; folder.id = "folder"; folder.directory = uam::paths::Utf8PathString(f.directory);
			ChatSession remote; remote.id = "remote"; remote.execution_host_id = "remote"; remote.workspace_source_directory = folder.directory;
			const auto scope = uam::BuildSvnBranchScope(true, selected, {folder}, {selected, remote});
			Check(uam::DiscoverSvnBranches(scope, "^/lines", f.Runner()).ok, "same path on a remote host is a different workspace owner");
		}
	}
	void SparseDescendantCases()
	{
		for (const auto& depth : {"empty", "files", "immediates", "exclude"})
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(found.ok, "full copy initially discoverable");
			f.inventory_depth = depth;
			Check(!uam::SwitchSvnBranch(f.scope, found.context, "^/lines/feature & fix", f.Runner()).ok && f.switches == 0, "sparse/excluded descendant refuses without switch or expansion");
		}
		for (const auto& listing : {"\n", "infinity\nunknown    copy/child\n", "unexpected text\n"})
		{
			Fixture f; f.svnversion_ok = false; f.inventory = listing;
			Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok && f.switches == 0, "unverified/malformed inventory fails closed");
		}
		for (const auto& xml : {"<?xml version=\"1.0\"?><info></info>", "<?xml version=\"1.0\"?><info><entry kind=\"dir\"><wc-info></wc-info></entry></info>"})
		{
			Fixture f; f.info_xml = xml;
			Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "an unknown working-copy root fails closed");
		}
		{
			// Folders the account cannot read leave a P behind although everything visible is there in full.
			Fixture f; f.version = "2P";
			Check(uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "svnversion's P is settled by the listing");
			f.version.clear(); f.svnversion_ok = false;
			Check(uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "a client without svnversion is checked by the listing");
			f.inventory_depth = "exclude";
			Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "and still refuses excluded folders");
		}
		for (const bool svnversion : {true, false})
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.version = "2P"; f.svnversion_ok = svnversion; f.excluded_file = true;
			Check(!uam::SwitchSvnBranch(f.scope, found.context, "^/lines/feature & fix", f.Runner()).ok && f.switches == 0, "one excluded file refuses the switch");
			f.excluded_file = false; f.added_file = true;
			Check(uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "an added file is not an excluded one");
		}
		for (int changed_read : {2, 3})
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.sparse_inventory_read = f.inventory_reads + changed_read;
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, "^/lines/feature & fix", f.Runner());
			Check(!result.ok && f.switches == (changed_read == 2 ? 0 : 1), "inventory rechecked before mutation and before confirmed success");
			if (changed_read == 3) Check(result.error.find("inspect") != std::string::npos, "post-switch sparsity remains uncertain and requires inspection");
		}
	}
	/// Ordinary large working copies are listed and switched; what cannot be checked says that its size is why.
	void LargeWorkingCopyCases()
	{
		std::string many = "infinity   copy\n";
		for (int file = 0; file < 60000; ++file) many += "           copy/source/file-" + std::to_string(file) + ".txt\n";
		{
			Fixture f; f.inventory = many;
			const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(found.ok, "60,000 files are listed: " + found.error);
			const auto switched = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(switched.ok && f.switches == 1, "and switched: " + switched.error);
			f.svnversion_ok = false;
			Check(uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "also without svnversion");
		}
		{
			Fixture f; f.svnversion_ok = f.inventory_ok = false;
			const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(!found.ok && found.error == "Could not verify the full SVN working-copy root. This working copy has more files and folders than UAM can check.", "a listing past the limit names the size: " + found.error);
		}
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.status = std::string(128 * 1024 + 1, 'x');
			const auto refused = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!refused.ok && f.switches == 0 && refused.error.starts_with("Resolve changes, ignored/untracked paths"), "a very long list of changes is a changed working copy: " + refused.error);
		}
		std::cout << "PASS: large working copies are checked in full, and a limit names itself\n";
	}
	/// A switch that takes minutes is let finish and its result is confirmed, instead of being stopped halfway.
	void SlowSwitchCases()
	{
		Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
		const auto switched = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
		Check(switched.ok && f.switch_timeout >= 10 * 60 * 1000, "a switch may take minutes");
		Check(std::find(f.switch_args.begin(), f.switch_args.end(), "--quiet") != f.switch_args.end(), "a line per changed file cannot reach the output limit and end the switch");
		std::cout << "PASS: a switch has time to finish\n";
	}
	/// A stopped switch is unlocked, never rolled back, and choosing either folder again carries on from where it stopped.
	void InterruptedSwitchCases()
	{
		const auto entry = [](const std::string& path, const std::string& attributes) { return "<entry\n   path=\"" + path + "\">\n<wc-status\n   " + attributes + "\n   revision=\"3\">\n</wc-status>\n</entry>\n"; };
		const auto status = [](const std::string& entries) { return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<status>\n<target\n   path=\"working-copy\">\n" + entries + "</target>\n</status>\n"; };
		const std::string root = entry("working-copy", "item=\"incomplete\"\n   props=\"none\""), behind = entry("working-copy/z", "props=\"none\"\n   switched=\"true\"\n   item=\"normal\"");
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.failure_text = "Canceled.";
			f.fails = [](const std::vector<std::string>& args) { return args[0] == "switch"; };
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!result.ok && f.cleanups == 1 && result.error == "SVN did not confirm the switch. Canceled. Nothing was rolled back. The working copy is still on ^/lines/main.", "a stopped switch is unlocked and says where the working copy is: " + result.error);
		}
		for (const char* chosen : {"^/lines/main", "^/lines/feature & fix"})
		{
			Fixture f; f.status = status(root + behind);
			const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(found.ok, "an interrupted working copy is listed: " + found.error);
			// The finished switch leaves nothing behind.
			const auto run = [&f, runner = f.Runner(), clean = status({})](const std::vector<std::string>& args, const int timeout, std::string& output, std::string& failure)
			{
				if (args[0] == "switch") f.status = clean;
				return runner(args, timeout, output, failure);
			};
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, chosen, run);
			Check(result.ok && f.switches == 1, "the folder shown as current finishes it as another one does: " + result.error);
			Check(result.context.revision == (found.branches[0].path == chosen ? "2" : "3"), "finishing keeps the stopped switch's revision, going to another folder takes the newest");
		}
		// Only what the stopped switch left behind is accepted; anything of the person's refuses as before.
		for (const std::string& entries : {behind, root + entry("working-copy/a", "item=\"modified\" props=\"none\""), root + entry("working-copy/a", "item=\"unversioned\" props=\"none\""),
		         root + entry("working-copy/a", "item=\"normal\" props=\"modified\" switched=\"true\""), root + entry("working-copy/a", "item=\"missing\" props=\"none\""), root + entry("working-copy/a", "item=\"normal\" props=\"none\" switched=\"true\" tree-conflicted=\"true\""),
		         root + entry("working-copy/a", "item=\"normal\" props=\"none\" switched=\"true\" wc-locked=\"true\""), entry("working-copy/a", "item=\"incomplete\" props=\"none\"")})
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.status = status(entries);
			const auto refused = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!refused.ok && f.switches == 0 && refused.error.starts_with("This working copy is locked, incomplete") && refused.error.find("branch picker") == std::string::npos, "a change beside an interrupted switch refuses: " + entries);
		}
		std::cout << "PASS: an interrupted switch is unlocked and can be finished or undone\n";
	}
	/// svn reports `+`, `(` and `@` unescaped, so the folder in use is recognised and a finished switch is confirmed.
	void SpecialCharacterCases()
	{
		Fixture f;
		f.url = "file:///private/repository/lines/v1+hot(fix)@2";
		f.listing = "<lists><list path=\"x\"><entry kind=\"dir\"><name>v1+hot(fix)@2</name></entry><entry kind=\"dir\"><name>c++ @new</name></entry></list></lists>";
		f.plain_urls = true;
		auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
		Check(found.ok && found.branches.size() == 2 && found.branches[0].current && !found.branches[1].current, "the current folder is marked");
		Check(uam::SwitchSvnBranch(f.scope, found.context, "^/lines/v1+hot(fix)@2", f.Runner()).ok && f.switches == 0, "choosing it changes nothing");
		const auto switched = uam::SwitchSvnBranch(f.scope, found.context, "^/lines/c++ @new", f.Runner());
		Check(switched.ok && f.switches == 1 && f.url == "file:///private/repository/lines/c++%20@new", "a finished switch is confirmed: " + switched.error);
		std::cout << "PASS: folder names with +, brackets and @ are recognised\n";
	}
	/// svn's own reason reaches the person instead of a bare "could not": the service adds the runner's failure line.
	void FailureCarryThroughCases()
	{
		const std::string credentials = "SVN needs your credentials. Run svn info svn://repository.invalid/lines once in a terminal to save them, then retry.";
		{
			Fixture f; f.failure_text = "E155007: '/private/copy' is not a working copy";
			f.fails = [](const std::vector<std::string>& args) { return args[0] == "info" && args[3] == "depth" && args[4] == "--"; };
			const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(!result.ok && result.error == "Could not verify the full SVN working-copy root. E155007: '/private/copy' is not a working copy.", "working-copy read failure carries svn's reason: " + result.error);
		}
		{
			Fixture f; f.failure_text = credentials;
			f.fails = [](const std::vector<std::string>& args) { return args[0] == "info" && args.back().starts_with("file:"); };
			const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(!result.ok && result.error == "Could not discover directories in that SVN repository folder. " + credentials, "repository discovery carries the credentials message: " + result.error);
		}
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.failure_text = "E155004: Run 'svn cleanup' to remove locks (type 'svn help cleanup' for details)";
			f.fails = [](const std::vector<std::string>& args) { return args[0] == "status"; };
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!result.ok && f.switches == 0 && result.error.starts_with("Could not read the working copy's status. E155004: Run 'svn cleanup'"), "a failed status read is not reported as a dirty working copy: " + result.error);
		}
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.failure_text = credentials;
			f.fails = [](const std::vector<std::string>& args) { return args[0] == "propget"; };
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!result.ok && f.switches == 0 && result.error == "Could not check SVN external definitions. " + credentials, "a failed externals read is not reported as externals: " + result.error);
		}
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.failure_text = "E155004: Run 'svn cleanup' to remove locks (type 'svn help cleanup' for details)";
			f.fails = [](const std::vector<std::string>& args) { return args[0] == "switch"; };
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!result.ok && result.error == "SVN did not confirm the switch. E155004: Run 'svn cleanup' to remove locks (type 'svn help cleanup' for details). Nothing was rolled back. The working copy is still on ^/lines/main.", "switch failure adds svn's reason and where the working copy is: " + result.error);
			Check(result.error.find('\n') == std::string::npos, "one line");
			Check(f.cleanups == 0, "another svn command's lock on the working copy is never cleaned up");
		}
		{
			Fixture f; f.fails = [](const std::vector<std::string>& args) { return args[0] == "list"; };
			const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(!result.ok && result.error == "Could not discover directories in that SVN repository folder.", "a failure without a reason keeps the service's sentence");
		}
		std::cout << "PASS: SVN failure reasons carried into discovery and switch refusals\n";
	}
	/// A switch cut off partway, and every attempt after it, names the steps that finish it.
	void InterruptedSwitchStepsCases()
	{
		const std::string steps = "in the working copy, run svn cleanup and then svn switch \"file:///private/repository/lines/feature%20%26%20fix\".";
		const std::string picker = "choose ^/lines/feature & fix in the branch picker, or the previous folder to go back. Outside UAM, ";
		{
			// Unlocked, with nothing but the stopped switch's own marks: the picker finishes it, also after a second cut.
			Fixture f; auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.failure_text = "Canceled.";
			f.fails = [&](const std::vector<std::string>& args)
			{
				if (args[0] != "switch") return false;
				++f.switches;
				f.url = "file:///private/repository/lines/feature%20%26%20fix"; f.revision = f.head;
				f.status = "<?xml version=\"1.0\"?><status><target path=\"copy\"><entry path=\"copy\"><wc-status item=\"incomplete\" props=\"none\"/></entry><entry path=\"copy/child\"><wc-status item=\"normal\" props=\"none\" switched=\"true\"/></entry></target></status>";
				return true;
			};
			for (int attempt = 1; attempt <= 2; ++attempt)
			{
				const auto cut = uam::SwitchSvnBranch(f.scope, found.context, "^/lines/feature & fix", f.Runner());
				Check(!cut.ok && f.switches == attempt && f.cleanups == attempt && cut.error == "SVN did not confirm the switch. Canceled. Nothing was rolled back. It stopped partway, so the working copy can hold files from both folders. To finish it, " + picker + steps, "a switch canceled partway offers the picker and names the steps: " + cut.error);
				found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			}
		}
		for (const std::string& left : {"item=\"incomplete\"", "item=\"normal\" wc-locked=\"true\"", "item=\"normal\" switched=\"true\""})
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.failure_text = "E210002: Network connection closed unexpectedly";
			f.fails = [&](const std::vector<std::string>& args)
			{
				if (args[0] != "switch") return false;
				++f.switches;
				// svn moves the root first, then its children one by one.
				f.url = "file:///private/repository/lines/feature%20%26%20fix"; f.revision = f.head;
				f.status = "<?xml version=\"1.0\"?><status><target path=\"copy\"><entry path=\"copy/child\"><wc-status " + left + "/></entry></target></status>";
				return true;
			};
			const auto cut = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!cut.ok && cut.error == "SVN did not confirm the switch. E210002: Network connection closed unexpectedly. Nothing was rolled back. It stopped partway, so the working copy can hold files from both folders. To finish it, " + steps, "a switch cut off partway names the steps: " + cut.error);
			const auto after = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			const auto again = uam::SwitchSvnBranch(f.scope, after.context, found.branches[1].path, f.Runner());
			Check(!again.ok && f.switches == 1 && again.error.starts_with("This working copy is locked, incomplete or has folders from another branch") && again.error.ends_with(steps), "a later attempt names them too: " + again.error);
		}
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.fails = [&](const std::vector<std::string>& args)
			{
				if (args[0] == "switch") f.status = "<?xml version=\"1.0\"?><status><target path=\"copy\"><entry path=\"copy\"><wc-status item=\"normal\" wc-locked=\"true\"/></entry></target></status>";
				return args[0] == "switch";
			};
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!result.ok && result.error.find("stopped partway, so") == std::string::npos && result.error.find("Once no other SVN command is using it, " + steps) != std::string::npos, "another SVN command's lock is not a switch that stopped partway: " + result.error);
		}
		for (const bool unlocked : {false, true})
		{
			Fixture f; const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			// A stop ends the reads after the switch as well, but not the cleanup.
			bool cut = false;
			f.fails = [&](const std::vector<std::string>& args) { cut = cut || args[0] == "switch"; return cut && (args[0] != "cleanup" || !unlocked); };
			const auto result = uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner());
			Check(!result.ok && result.error == "SVN did not confirm the switch. Nothing was rolled back. If it stopped partway, " + (unlocked ? picker : "") + steps, "a working copy that cannot be read claims no state: " + result.error);
		}
		std::cout << "PASS: an interrupted switch names svn cleanup and the switch that finishes it\n";
	}
	/// The log keeps svn's own error lines only: no command output, workspace paths shortened, URL user names removed,
	/// and one entry per operation and code at a time.
	void LogSanitisingCases()
	{
		uam::diagnostics::g_log.clear();
		ProcessExecutionResult limited;
		limited.exit_code = 1;
		limited.output = "Index: secret.c\n+password = hunter2\n";
		limited.error = "Command output exceeded the 4 MiB safety limit.";
		uam::LogSvnFailure(limited, "diff", "/w");
		Check(uam::diagnostics::g_log.find("exceeded") != std::string::npos && uam::diagnostics::g_log.find("hunter2") == std::string::npos && uam::diagnostics::g_log.find("Index:") == std::string::npos, "an output-limited failure logs UAM's reason, never the output: " + uam::diagnostics::g_log);
		uam::diagnostics::g_log.clear();
		ProcessExecutionResult refused;
		refused.exit_code = 1;
		refused.output = "Sending        sub/file.txt\nsvn: E170013: Unable to connect to a repository at URL 'svn+ssh://alice@repository.invalid/r'\nsvn: E000013: Can't open file '/w/sub/.svn/wc.db': Permission denied\n";
		uam::LogSvnFailure(refused, "commit", "/w");
		const std::string first = uam::diagnostics::g_log;
		Check(first.find("svn+ssh://repository.invalid/r") != std::string::npos && first.find("alice") == std::string::npos, "URL user names are removed: " + first);
		Check(first.find("'sub/.svn/wc.db'") != std::string::npos && first.find("/w/") == std::string::npos && first.find("Sending") == std::string::npos, "workspace paths are relative and output lines are left out: " + first);
		uam::LogSvnFailure(refused, "commit", "/w");
		Check(uam::diagnostics::g_log == first, "the same failure is logged once in five minutes");
		uam::LogSvnFailure(refused, "update", "/w");
		Check(uam::diagnostics::g_log.size() > first.size(), "another operation's failure is logged");
		ProcessExecutionResult canceled = refused;
		canceled.canceled = true;
		const std::size_t before = uam::diagnostics::g_log.size();
		uam::LogSvnFailure(canceled, "status", "/w");
		Check(uam::diagnostics::g_log.size() == before, "a stop is not a failure");
		uam::diagnostics::g_log.clear();
		ProcessExecutionResult quoted;
		quoted.exit_code = 1;
		quoted.output = "+note: svn: E170001: Can't get password; token=sk-fixture\nsvn: E000013: Can't open file '/w2/x': Permission denied\n";
		uam::LogSvnFailure(quoted, "diff", "/w2");
		Check(uam::diagnostics::g_log.find("sk-fixture") == std::string::npos && uam::diagnostics::g_log.find("E000013") != std::string::npos, "svn's prefix inside content is not logged: " + uam::diagnostics::g_log);
#ifndef _WIN32
		uam::diagnostics::g_log.clear();
		const char* previous_home = std::getenv("HOME");
		const std::string saved_home = previous_home != nullptr ? previous_home : "";
		setenv("HOME", "/home/fixture/", 1);
		ProcessExecutionResult homed;
		homed.exit_code = 1;
		homed.output = "svn: E000013: Can't open file '/home/fixture/other/x' or '/home/fixturebeta/y': Permission denied\n";
		uam::LogSvnFailure(homed, "status", "/w3");
		if (previous_home != nullptr) setenv("HOME", saved_home.c_str(), 1); else unsetenv("HOME");
		Check(uam::diagnostics::g_log.find("'~/other/x'") != std::string::npos && uam::diagnostics::g_log.find("'/home/fixturebeta/y'") != std::string::npos, "only the whole home folder is shortened: " + uam::diagnostics::g_log);
#endif
		std::cout << "PASS: SVN failure log keeps svn's lines only, sanitised and rate limited\n";
	}
	/// Newest last-changed revision first, and the layout's branches folder offers the main line, which can be switched to.
	void RecencyAndMainLineCases()
	{
		Fixture f;
		f.listing = "<lists><list path=\"file:///private/repository/lines\"><entry kind=\"dir\"><name>main</name><commit revision=\"2\"><author>a</author></commit></entry><entry kind=\"dir\"><name>feature &amp; fix</name><commit revision=\"5\"></commit></entry><entry kind=\"dir\"><name>undated</name></entry></list></lists>";
		const auto plain = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
		Check(plain.ok && plain.branches.size() == 3 && plain.branches[0].name == "feature & fix" && plain.branches[0].revision == "5" && plain.branches[1].name == "main" && plain.branches[2].revision.empty(), "newest last-changed revision first, unknown last");
		SvnRepositoryLayout layout;
		layout.repository = "file:///private/repository";
		layout.trunk = "trunk";
		layout.branches = "lines";
		const std::vector<SvnRepositoryLayout> layouts{layout};
		const auto listed = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner(), &layouts);
		Check(listed.ok && listed.branches.size() == 4 && listed.branches[0].path == "^/trunk" && listed.branches[0].name == "trunk" && listed.branches[0].revision == "7" && !listed.branches[0].current, "the layout's branches folder lists its main line by its last change");
		Check(uam::DiscoverSvnBranches(f.scope, "^/elsewhere", f.Runner(), &layouts).branches.size() == 3, "another folder does not offer the main line");
		const auto switched = uam::SwitchSvnBranch(f.scope, listed.context, "^/trunk", f.Runner(), &layouts);
		Check(switched.ok && f.switches == 1 && f.switch_args[f.switch_args.size() - 2] == "file:///private/repository/trunk@3", "the main line can be switched to from the branches list: " + switched.error);
		std::cout << "PASS: SVN branches newest first, main line offered with the layout's branches folder\n";
	}
	/// An SSH workspace's scope compares the host's own paths and never inspects this computer.
	void RemoteScopeCases()
	{
		const std::string remote_root = "/srv/uam-remote-copy-that-is-not-here";
		{
			Fixture f;
			f.wcroot = remote_root;
			f.scope = {remote_root, remote_root, {}, true, "build-host"};
			const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(found.ok && found.switch_refusal.empty() && found.context.directory == remote_root, "remote working copy discovered through the runner: " + found.error);
			Check(uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner()).ok && f.switches == 1, "remote working copy switches");
		}
		{
			Fixture f;
			f.wcroot = remote_root + "/nested";
			f.scope = {remote_root, remote_root, {}, true, "build-host"};
			Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "a remote folder inside a working copy is not its root");
		}
		{
			Fixture f;
			f.wcroot = remote_root;
			f.scope = {remote_root, remote_root, {remote_root + "/child"}, true, "build-host"};
			const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(found.ok && !found.switch_refusal.empty(), "another chat on the same host makes the remote working copy shared");
			const int reads = f.reads;
			Check(!uam::SwitchSvnBranch(f.scope, found.context, found.branches[1].path, f.Runner()).ok && f.reads == reads && f.switches == 0, "shared remote working copy refuses before any svn command");
		}
		{
			// A Windows host: svn reports its root with `\` and another letter case; a chat in a differently cased child shares it.
			const std::string windows_root = "C:/Work/Copy";
			Fixture f;
			f.wcroot = "c:\\work\\copy";
			f.scope = {windows_root, windows_root, {}, true, "windows-host"};
			const auto found = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(found.ok && found.switch_refusal.empty() && found.context.directory == windows_root, "Windows host root matches regardless of case and keeps its spelling: " + found.error);
			f.scope.other_workspaces = {"c:\\WORK\\copy\\child"};
			Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).switch_refusal.empty(), "a Windows host's paths overlap regardless of case");
		}
		{
			Fixture f;
			f.scope = {"relative/copy", "relative/copy", {}, true, "build-host"};
			Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok && f.reads == 0, "a relative remote path never probes");
		}
		{
			ChatSession selected; selected.id = "selected"; selected.folder_id = "folder"; selected.execution_host_id = "build-host";
			ChatFolder folder; folder.id = "folder"; folder.directory = remote_root; folder.execution_host_id = "build-host";
			ChatSession same_host; same_host.id = "same"; same_host.execution_host_id = "build-host"; same_host.workspace_directory = remote_root;
			ChatSession local; local.id = "local"; local.workspace_directory = remote_root + "/local-only";
			const auto scope = uam::BuildSvnBranchScope(true, selected, {folder}, {selected, same_host, local});
			Check(scope.editable && scope.host == "build-host" && scope.directory == uam::paths::PathFromUtf8(remote_root), "an SSH chat's working copy is editable on its own host");
			Check(scope.other_workspaces.size() == 1 && scope.other_workspaces[0] == uam::paths::PathFromUtf8(remote_root), "only chats on the same host share it");
		}
		std::cout << "PASS: SSH working copies are checked on their own host's paths\n";
	}
	void InjectedCases()
	{
		RecencyAndMainLineCases();
		RemoteScopeCases();
		LogSanitisingCases();
		BranchDispatchFailureCases();
		SourceOwnershipCases();
		SparseDescendantCases();
		LargeWorkingCopyCases();
		SlowSwitchCases();
		InterruptedSwitchCases();
		InterruptedSwitchStepsCases();
		SpecialCharacterCases();
		WorkspaceRemapLeaseCase();
		{
			Fixture f; const auto result = uam::DiscoverSvnBranches(f.scope, "", f.Runner());
			Check(result.ok && result.error.empty() && result.branches.empty() && result.context.parent.empty(), "no implicit layout discovery");
			Check(f.switches == 0, "discovery never switches");
		}
		{
			Fixture f; const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			Check(result.ok && result.branches.size() == 2 && result.branches[0].current, "explicit parent directories");
			Check(result.branches[1].path == "^/lines/feature & fix", "decoded name retains path identity");
			const auto switched = uam::SwitchSvnBranch(f.scope, result.context, result.branches[1].path, f.Runner());
			Check(switched.ok && f.switches == 1 && switched.context.revision == "3", "verified pinned switch");
			Check(f.url.ends_with("feature%20%26%20fix"), "URL encoding is per path component");
			Check(f.switch_args[f.switch_args.size() - 2].ends_with("@3"), "target peg revision is pinned with its operative revision");
			Check(f.switch_args.back() == uam::paths::Utf8PathString(f.directory) + "/", "switch destination is a literal local path, not a peg target");
		}
		for (const std::string& path : {"branches", "^/../lines", "^/lines/./bad", "^/lines//bad", "^/lines\\bad", "^/lines\n"})
		{
			Fixture f; Check(!uam::DiscoverSvnBranches(f.scope, path, f.Runner()).ok && f.switches == 0, "unsafe mapping refused");
		}
		{
			Fixture f; Check(uam::DiscoverSvnBranches(f.scope, "^/", f.Runner()).ok, "explicit repository-root mapping supported");
		}
		for (const auto& entry : {"modified", "unversioned", "ignored", "conflicted", "external", "switched"})
		{
			Fixture f; const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.status = "<?xml version=\"1.0\"?><status><target path=\"copy\"><entry path=\"file\"><wc-status item=\"" + std::string(entry) + "\"/></entry></target></status>";
			Check(!uam::SwitchSvnBranch(f.scope, result.context, result.branches[1].path, f.Runner()).ok && f.switches == 0, "dirty and foreign subtree refusal");
		}
		{
			Fixture f; const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.scope.other_workspaces.push_back(f.directory / "child");
			Check(!uam::SwitchSvnBranch(f.scope, result.context, result.branches[1].path, f.Runner()).ok && f.switches == 0, "foreign chat refusal");
		}
		for (int change = 0; change < 4; ++change)
		{
			Fixture f; const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			if (change == 0) f.url += "-changed"; else if (change == 1) f.revision = "5"; else if (change == 2) f.head = "6"; else f.uuid = "foreign";
			Check(!uam::SwitchSvnBranch(f.scope, result.context, result.branches[1].path, f.Runner()).ok && f.switches == 0, "stale URL/revision/head/UUID refused");
		}
		for (const auto& xml : {"<lists><entry kind=\"dir\"><name>../bad</name></entry></lists>", "<lists><entry kind=\"dir\"><name>&unknown;</name></entry></lists>", "<!DOCTYPE bad><lists></lists>", "<lists><entry kind=\"dir\"><name>broken</lists>"})
		{
			Fixture f; f.listing = xml; Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "malformed listing refused");
		}
		{
			Fixture f; f.listing = std::string(128 * 1024 + 1, 'x'); Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok, "output bound");
		}
		for (bool failure : {false, true})
		{
			Fixture f; const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner());
			f.switch_ok = failure; f.verify_switch = false;
			Check(!uam::SwitchSvnBranch(f.scope, result.context, result.branches[1].path, f.Runner()).ok && f.switches == 1, "failed/unconfirmed switch does not report success or rollback");
		}
		{
			Fixture f; f.scope.editable = false; Check(!uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()).ok && f.reads == 0, "ineligible scope never probes");
		}
		{
			Fixture f; const auto result = uam::DiscoverSvnBranches(f.scope, "^/lines", f.Runner()); f.externals = true;
			const auto refused = uam::SwitchSvnBranch(f.scope, result.context, result.branches[1].path, f.Runner());
			Check(!refused.ok && f.switches == 0, "external properties refuse before mutation");
			Check(refused.error == "Resolve SVN external definitions before switching folders.", "a refusal read from svn's output keeps its own wording");
		}
		FailureCarryThroughCases();
		std::cout << "PASS: original SVN scenarios, real scope-builder ownership, descendant inventory and folder-remap lease regressions\n";
	}
	/// Real svn with the app's SVN environment (unless `shared_environment` is false, as a launch without a locale would be) and
	/// the app's failure message. The test shell form stands in for RunSvn's argv launch; the variables are the same.
	uam::SvnBranchRunner RealRunner(const std::string& config, bool shared_environment, int* switches = nullptr)
	{
		return [=](const std::vector<std::string>& args, int, std::string& output, std::string& failure)
		{
			if (switches != nullptr && args[0] == "switch") ++*switches;
			std::vector<std::string> command;
			if (args[0] != "svnversion") command = {"svn", "--config-dir", config, "--no-auth-cache"};
			command.insert(command.end(), args.begin(), args.end());
			std::string line;
#ifdef _WIN32
			(void)shared_environment;
			// _popen runs `cmd /c` without /S: a line starting with a quote and holding more than two loses its first and
			// last quote. One extra outer pair is what cmd strips, leaving every argument's own quotes intact. svn's errors
			// are on stderr, which _popen does not capture, so they join the output as they do through popen below.
			line = "\"" + uam::shell::JoinEscapedArgs(command) + " 2>&1\"";
			FILE* pipe = _popen(line.c_str(), "r");
#else
			if (shared_environment)
				for (const auto& [variable, value] : uam::vcs::SvnEnvironment({})) line += variable + "=" + uam::shell::EscapeArg(value) + " ";
			line += uam::shell::JoinEscapedArgs(command) + " 2>&1";
			FILE* pipe = popen(line.c_str(), "r");
#endif
			if (!pipe) return false;
			char buffer[4096]; output.clear(); while (std::fgets(buffer, sizeof(buffer), pipe)) output += buffer;
			ProcessExecutionResult result;
#ifdef _WIN32
			result.exit_code = _pclose(pipe);
#else
			const int status = pclose(pipe);
			result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
			result.ok = result.exit_code == 0;
			result.output = output;
			failure = result.ok ? std::string{} : uam::SvnFailureMessage(result, {});
			if (!result.ok) uam::LogSvnFailure(result, args[0]);
			return result.ok;
		};
	}
	/// Without the shared environment a non-ASCII working copy cannot even be read, and svn's reason reaches the refusal.
	void LocaleOffWorkingCopy(const std::filesystem::path& directory, const std::string& config)
	{
		uam::SvnBranchScope scope{directory, directory, {}, true};
		const auto found = uam::DiscoverSvnBranches(scope, "^/lines", RealRunner(config, false));
		Check(!found.ok && found.error.starts_with("Could not verify the full SVN working-copy root. E"), "without a UTF-8 locale the read fails with svn's code: " + found.error);
		std::cout << "PASS: control run without the shared SVN environment fails on the non-ASCII working copy: " << found.error << "\n";
	}
	/// A repository that refuses anonymous access: the person is told to save credentials, svn's chain stays in the log.
	void CredentialsWorkingCopy(const std::filesystem::path& directory, const std::string& config)
	{
		uam::SvnBranchScope scope{directory, directory, {}, true};
		const auto found = uam::DiscoverSvnBranches(scope, "^/lines", RealRunner(config, true));
		Check(!found.ok && found.error.starts_with("Could not discover directories in that SVN repository folder. SVN needs your credentials. Run svn info svn://") && found.error.ends_with(" once in a terminal to save them, then retry."), "credentials message: " + found.error);
		Check(found.error.find("E170013") == std::string::npos && found.error.find('\n') == std::string::npos, "one line without the connection wrapper");
		Check(uam::diagnostics::g_log.find("E170001") != std::string::npos, "svn's own lines go to the log");
		std::cout << "PASS: real svnserve without anonymous access asks for credentials: " << found.error << "\n";
	}
	/// Files the account may not read are missing without having been left out by the person, so the working copy is listed.
	void RestrictedWorkingCopy(const std::filesystem::path& directory, const std::string& config)
	{
		uam::SvnBranchScope scope{directory, directory, {}, true};
		const uam::SvnBranchRunner run = RealRunner(config, true);
		std::string range, failure;
		Check(run({"svnversion", "-n", uam::paths::Utf8PathString(directory)}, 10000, range, failure) && range.ends_with('P'), "svnversion calls the working copy partial: " + range);
		const auto found = uam::DiscoverSvnBranches(scope, "^/lines", run);
		Check(found.ok && found.branches.size() == 2, "a working copy without the files this account may not read is listed: " + found.error);
		std::cout << "PASS: real svnserve hides a folder and a file, and the working copy still counts as complete\n";
	}
	/// Real svn whose connection drops in the middle of a switch (`cut`): the script runs the steps the errors show, and the
	/// working copy is then listed on that branch and can be switched back.
	void InterruptedSwitch(const std::filesystem::path& directory, const std::string& config, const bool cut)
	{
		uam::SvnBranchScope scope{directory, directory, {}, true};
		const uam::SvnBranchRunner run = RealRunner(config, true);
		const auto found = uam::DiscoverSvnBranches(scope, "^/lines", run);
		Check(found.ok && found.branches.size() == 2, "the working copy is listed: " + found.error);
		if (cut)
		{
			const auto first = uam::SwitchSvnBranch(scope, found.context, "^/lines/next", run);
			Check(!first.ok && first.error.find("E210002") != std::string::npos && first.error.find("It stopped partway") != std::string::npos, "the dropped connection is reported: " + first.error);
			const auto listed = uam::DiscoverSvnBranches(scope, "^/lines", run);
			const auto again = uam::SwitchSvnBranch(scope, listed.context, "^/lines/next", run);
			Check(!again.ok && again.error.find("It stopped partway") != std::string::npos, "finishing it over the same connection stops partway too: " + again.error);
			std::cout << "ERROR " << first.error << "\nERROR " << again.error << "\n";
			return;
		}
		for (const auto& branch : found.branches) Check(branch.current == (branch.name == "next"), "the working copy is on the branch the steps named");
		const auto back = uam::SwitchSvnBranch(scope, found.context, "^/lines/main", run);
		Check(back.ok, "and can be switched again: " + back.error);
		std::cout << "PASS: the steps shown after a dropped connection finish the switch\n";
	}
	/// svn+ssh through the shared environment: ssh runs in batch mode and its refusal reads as missing credentials.
	void SshProbe(const std::string& config, const std::string& url)
	{
		std::string output, failure;
		const bool ok = RealRunner(config, true)({"info", "--non-interactive", "--", url}, 10000, output, failure);
		Check(!ok && failure.starts_with("SVN needs your credentials. Run svn info " + url), "batch ssh refusal asks for credentials: " + failure);
		std::cout << "PASS: svn+ssh refusal asks for credentials: " << failure << "\n";
	}
	/// Real svn, standard layout: the branches list puts the branch changed most recently first, includes trunk, and both
	/// a branch and trunk can be switched to from it.
	void SvnDefaultBranchPrefersMostRecent(const std::filesystem::path& directory, const std::string& config)
	{
		Check(uam::paths::Utf8PathString(directory.filename()) == "recency copy" && directory.parent_path().filename().string().starts_with("uam-svn-composer-"), "integration requires the disposable harness working copy");
		uam::SvnBranchScope scope{directory, directory, {}, true};
		const uam::SvnBranchRunner run = RealRunner(config, true);
		const std::vector<SvnRepositoryLayout> layouts;
		auto found = uam::DiscoverSvnBranches(scope, "^/branches", run, &layouts);
		Check(found.ok && found.branches.size() == 3, "real SVN layout listing: " + found.error);
		Check(found.branches[0].name == "older" && found.branches[1].name == "newer" && found.branches[2].name == "trunk", "most recently changed first: " + found.branches[0].name + ", " + found.branches[1].name + ", " + found.branches[2].name);
		Check(found.branches[2].current && found.branches[2].path == "^/trunk" && !found.branches[0].current, "trunk is the working copy's current line");
		const auto switched = uam::SwitchSvnBranch(scope, found.context, found.branches[0].path, run, &layouts);
		Check(switched.ok && switched.context.url.ends_with("/branches/older"), "real switch to the most recent branch: " + switched.error);
		found = uam::DiscoverSvnBranches(scope, "^/branches", run, &layouts);
		Check(found.ok && found.branches[0].current, "the switched-to branch is now current");
		const auto back = uam::SwitchSvnBranch(scope, found.context, "^/trunk", run, &layouts);
		Check(back.ok && back.context.url.ends_with("/trunk"), "real switch back to trunk from the same list: " + back.error);
		std::cout << "PASS: real SVN branches listed most recent first with trunk, switched to and back\n";
	}
	/// Real svn, 5,000 files and branch names svn writes unescaped in its URLs: listed, marked current, switched both ways.
	void LargeSpecialWorkingCopy(const std::filesystem::path& directory, const std::string& config)
	{
		Check(uam::paths::Utf8PathString(directory.filename()) == "large copy" && directory.parent_path().filename().string().starts_with("uam-svn-composer-"), "integration requires the disposable harness working copy");
		uam::SvnBranchScope scope{directory, directory, {}, true};
		const uam::SvnBranchRunner run = RealRunner(config, true);
		for (const std::string& target : {"^/branches/c++ (v1)", "^/branches/fix@2", "^/branches/c++ (v1)"})
		{
			const auto found = uam::DiscoverSvnBranches(scope, "^/branches", run);
			Check(found.ok && found.branches.size() == 2, "a large working copy is listed: " + found.error);
			const auto switched = uam::SwitchSvnBranch(scope, found.context, target, run);
			Check(switched.ok, "real switch to " + target + ": " + switched.error);
			const auto after = uam::DiscoverSvnBranches(scope, "^/branches", run);
			for (const auto& branch : after.branches) Check(branch.current == (branch.path == target), "only " + target + " is current");
		}
		std::cout << "PASS: real SVN working copy with 5,000 files switched between branches named with +, brackets and @\n";
	}
	void RealWorkingCopy(const std::filesystem::path& directory, const std::string& config, bool sparse = false)
	{
		const auto name = uam::paths::Utf8PathString(directory.filename());
		Check((name == "copy @literal" || name == "wc\xC3\xA9 @literal") && directory.parent_path().filename().string().starts_with("uam-svn-composer-") && uam::paths::PathFromUtf8(config) == directory.parent_path() / "config", "integration requires the disposable harness working copy and config");
		uam::SvnBranchScope scope{directory, directory, {}, true};
		int switches = 0;
		const uam::SvnBranchRunner run = RealRunner(config, true, &switches);
		auto found = uam::DiscoverSvnBranches(scope, "^/lines", run);
		if (sparse)
		{
			const auto attempted = uam::SwitchSvnBranch(scope, found.context, "^/lines/feature a", run);
			Check(!found.ok && !attempted.ok && switches == 0, "real sparse/excluded child refuses discovery and switch without mutation");
			std::cout << "PASS: disposable real SVN sparse/excluded descendant refusal without switch\n";
			return;
		}
		Check(found.ok && found.branches.size() == 2, "real SVN discovery: " + found.error);
		const auto choice = std::find_if(found.branches.begin(), found.branches.end(), [](const auto& c) { return c.name == "feature a"; });
		Check(choice != found.branches.end(), "real SVN encoded path choice");
		auto changed = uam::SwitchSvnBranch(scope, found.context, choice->path, run);
		Check(changed.ok && changed.context.url.ends_with("feature%20a"), "real SVN switch: " + changed.error);
		std::ifstream selected_file(directory / "tracked.txt");
		const std::string selected_text((std::istreambuf_iterator<char>(selected_file)), std::istreambuf_iterator<char>());
		Check(selected_text == "branch content\n", "real branch files match the explicitly selected target");
		found = uam::DiscoverSvnBranches(scope, "^/lines", run);
		std::ofstream(directory / "untracked.txt") << "retained user work";
		Check(!uam::SwitchSvnBranch(scope, found.context, "^/lines/main", run).ok, "real untracked refusal");
		Check(std::filesystem::exists(directory / "untracked.txt"), "real user file preserved");
		std::cout << "PASS: disposable real SVN discovery, encoded-path switch, selected file content and untracked-file preservation\n";
	}
}
int main(int argc, char** argv)
{
	try
	{
		if (argc == 4 && std::string(argv[1]) == "--integration") RealWorkingCopy(uam::paths::PathFromUtf8(argv[2]), argv[3]);
		else if (argc == 4 && std::string(argv[1]) == "--recency-integration") SvnDefaultBranchPrefersMostRecent(uam::paths::PathFromUtf8(argv[2]), argv[3]);
		else if (argc == 4 && std::string(argv[1]) == "--large-integration") LargeSpecialWorkingCopy(uam::paths::PathFromUtf8(argv[2]), argv[3]);
		else if (argc == 4 && std::string(argv[1]) == "--sparse-integration") RealWorkingCopy(uam::paths::PathFromUtf8(argv[2]), argv[3], true);
		else if (argc == 4 && std::string(argv[1]) == "--locale-off-integration") LocaleOffWorkingCopy(uam::paths::PathFromUtf8(argv[2]), argv[3]);
		else if (argc == 4 && std::string(argv[1]) == "--credentials-integration") CredentialsWorkingCopy(uam::paths::PathFromUtf8(argv[2]), argv[3]);
		else if (argc == 4 && std::string(argv[1]) == "--restricted-integration") RestrictedWorkingCopy(uam::paths::PathFromUtf8(argv[2]), argv[3]);
		else if (argc == 4 && (std::string(argv[1]) == "--cut-integration" || std::string(argv[1]) == "--repaired-integration")) InterruptedSwitch(uam::paths::PathFromUtf8(argv[2]), argv[3], std::string(argv[1]) == "--cut-integration");
		else if (argc == 4 && std::string(argv[1]) == "--ssh-probe") SshProbe(argv[2], argv[3]);
		else if (argc == 2 && std::string(argv[1]) == "--ownership-regression") SourceOwnershipCases();
		else if (argc == 2 && std::string(argv[1]) == "--depth-regression") SparseDescendantCases();
		else if (argc == 2 && std::string(argv[1]) == "--dispatch-regression") BranchDispatchFailureCases();
		else InjectedCases();
	}
	catch (const std::exception& e) { std::cerr << "FAIL: " << e.what() << '\n'; return 1; }
	return 0;
}
