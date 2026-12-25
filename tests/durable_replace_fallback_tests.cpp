#include "data_folder_test_support.h"

#include <algorithm>

#if !defined(_WIN32)
#include <sys/stat.h>

using namespace uam_test;

namespace
{
	/// Restores the calling thread's injected errnos and the process-wide swap capability cache.
	struct ReplaceFaults
	{
		ReplaceFaults() { Clear(); }
		~ReplaceFaults() { Clear(); }
		static void Clear()
		{
			uam::io::t_rename_swap_errno_for_tests = 0;
			uam::io::t_replace_install_errno_for_tests = 0;
			uam::io::t_replace_restore_errno_for_tests = 0;
			uam::io::t_replace_reshape_errno_for_tests = 0;
			uam::io::t_replace_install_drops_destination_for_tests = false;
			uam::io::t_replace_install_lands_before_error_for_tests = false;
			uam::io::t_replace_install_substitutes_destination_for_tests = false;
			uam::io::ResetRenameSwapCapabilityCacheForTests();
		}
	};

	dev_t DeviceOf(const fs::path& path)
	{
		struct stat info{};
		UAM_ASSERT(lstat(path.c_str(), &info) == 0);
		return info.st_dev;
	}

	/// Names in a folder other than the expected durable files: a leaked kept predecessor or candidate shows up here.
	std::vector<std::string> Leftovers(const fs::path& folder, const std::vector<std::string>& expected)
	{
		std::vector<std::string> extra;
		for (const auto& entry : fs::directory_iterator(folder))
		{
			const std::string name = entry.path().filename().string();
			if (std::find(expected.begin(), expected.end(), name) == expected.end()) extra.push_back(name);
		}
		return extra;
	}
} // namespace

UAM_TEST(DurableReplaceFallsBackAndCachesVolumeWhenRenameSwapIsUnsupported)
{
	for (const int refused : {ENOTSUP, EINVAL, ENOTTY})
	{
		ReplaceFaults faults;
		TempDir temp("uam-durable-replace-fallback");
		const fs::path file = temp.root / "memory.md";
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "first", {}, true).success);
		UAM_ASSERT(!uam::io::RenameSwapKnownUnsupported(DeviceOf(file)));

		uam::io::t_rename_swap_errno_for_tests = refused;
		const auto second = uam::io::AtomicWriteFileDetailed(file, "second", {}, true);
		UAM_ASSERT(second.success && second.primary_committed && !second.backup_degraded && second.replace_fallback);
		UAM_ASSERT(second.stage == uam::io::AtomicWriteStage::Complete && second.error.empty());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("second"));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("first"));
		UAM_ASSERT(uam::io::RenameSwapKnownUnsupported(DeviceOf(file)));
		UAM_ASSERT(Leftovers(temp.root, {"memory.md", "memory.md.bak"}).empty());

		// The cached refusal skips the exchange even once the injected refusal is gone.
		uam::io::t_rename_swap_errno_for_tests = 0;
		const auto third = uam::io::AtomicWriteFileDetailed(file, "third", {}, false);
		UAM_ASSERT(third.success && third.replace_fallback);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("third"));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("first"));
		UAM_ASSERT(Leftovers(temp.root, {"memory.md", "memory.md.bak"}).empty());

		// A volume that supports the exchange keeps using it.
		uam::io::ResetRenameSwapCapabilityCacheForTests();
		const auto fourth = uam::io::AtomicWriteFileDetailed(file, "fourth", {}, true);
		UAM_ASSERT(fourth.success && !fourth.replace_fallback);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("third"));
	}
}

UAM_TEST(DurableReplaceFallbackCopiesPredecessorKeepingModeAndSingleLink)
{
	ReplaceFaults faults;
	TempDir temp("uam-durable-replace-copy");
	const fs::path file = temp.root / "AGENTS.md";
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "instructions v1", {}, false).success);
	UAM_ASSERT(chmod(file.c_str(), 0640) == 0);
	uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
	const auto replaced = uam::io::AtomicWriteFileDetailed(file, "instructions v2", {}, true);
	UAM_ASSERT(replaced.success && replaced.primary_committed && !replaced.backup_degraded && replaced.replace_fallback);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("instructions v2"));
	const fs::path backup = uam::io::MakeBackupPath(file);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(backup), std::string("instructions v1"));
	struct stat info{};
	UAM_ASSERT(stat(backup.c_str(), &info) == 0);
	UAM_ASSERT_EQ(static_cast<int>(info.st_mode & 07777), 0640);
	UAM_ASSERT(stat(file.c_str(), &info) == 0 && info.st_nlink == 1);
	UAM_ASSERT(stat(backup.c_str(), &info) == 0 && info.st_nlink == 1);
	// A failed fallback must leave the previous file exactly as it was: same file, one link, unchanged change time.
	struct stat before{};
	UAM_ASSERT(stat(file.c_str(), &before) == 0);
	uam::io::t_replace_install_errno_for_tests = EIO;
	UAM_ASSERT(!uam::io::AtomicWriteFileDetailed(file, "instructions v3", {}, true).success);
	struct stat after{};
	UAM_ASSERT(stat(file.c_str(), &after) == 0);
	UAM_ASSERT(after.st_ino == before.st_ino && after.st_nlink == 1);
#if defined(__APPLE__)
	UAM_ASSERT(after.st_ctimespec.tv_sec == before.st_ctimespec.tv_sec && after.st_ctimespec.tv_nsec == before.st_ctimespec.tv_nsec);
#else
	UAM_ASSERT(after.st_ctim.tv_sec == before.st_ctim.tv_sec && after.st_ctim.tv_nsec == before.st_ctim.tv_nsec);
#endif
	UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("instructions v2"));
	UAM_ASSERT(Leftovers(temp.root, {"AGENTS.md", "AGENTS.md.bak"}).empty());
}

UAM_TEST(DurableReplaceOtherSwapErrorsStillFailWithoutFallback)
{
	ReplaceFaults faults;
	TempDir temp("uam-durable-replace-refused");
	const fs::path file = temp.root / "settings.txt";
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "kept", {}, false).success);
	uam::io::t_rename_swap_errno_for_tests = EACCES;
	const auto refused = uam::io::AtomicWriteFileDetailed(file, "lost", {}, true);
	UAM_ASSERT(!refused.success && !refused.primary_committed && !refused.replace_fallback);
	UAM_ASSERT(refused.error.find("Failed to atomically swap destination") == 0);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("kept"));
	UAM_ASSERT(!uam::io::RenameSwapKnownUnsupported(DeviceOf(file)));
	UAM_ASSERT(Leftovers(temp.root, {"settings.txt"}).empty());
}

UAM_TEST(DurableReplaceFallbackInstallFailureKeepsDestinationAndRemovesCopies)
{
	ReplaceFaults faults;
	TempDir temp("uam-durable-replace-install");
	const fs::path file = temp.root / "folders.txt";
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "previous", {}, false).success);
	uam::io::t_rename_swap_errno_for_tests = EINVAL;
	for (int attempt = 0; attempt < 2; ++attempt)
	{
		uam::io::t_replace_install_errno_for_tests = EIO;
		const auto failed = uam::io::AtomicWriteFileDetailed(file, "candidate", {}, true);
		UAM_ASSERT(!failed.success && !failed.primary_committed && failed.replace_fallback);
		UAM_ASSERT(failed.error.find("Failed to replace destination") == 0);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("previous"));
		UAM_ASSERT(Leftovers(temp.root, {"folders.txt"}).empty());
	}
}

UAM_TEST(DurableReplaceFallbackRestoresPredecessorWhenAFailedRenameDroppedTheName)
{
	ReplaceFaults faults;
	TempDir temp("uam-durable-replace-restore");
	const fs::path file = temp.root / "CLAUDE.md";
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "previous", {}, false).success);
	uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
	uam::io::t_replace_install_errno_for_tests = EIO;
	uam::io::t_replace_install_drops_destination_for_tests = true;
	const auto failed = uam::io::AtomicWriteFileDetailed(file, "candidate", {}, true);
	UAM_ASSERT(!failed.success && !failed.primary_committed && failed.replace_fallback);
	UAM_ASSERT(failed.error.find("previous file was restored") != std::string::npos);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("previous"));
	UAM_ASSERT(Leftovers(temp.root, {"CLAUDE.md"}).empty());
}

UAM_TEST(DurableReplaceFallbackHeldFailureKeepsEveryCopyWithoutOverwritingBackup)
{
	for (const bool backup_exists : {false, true})
	{
		ReplaceFaults faults;
		TempDir temp("uam-durable-replace-held");
		const fs::path file = temp.root / "settings.txt";
		const fs::path backup = uam::io::MakeBackupPath(file);
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "previous", {}, false).success);
		if (backup_exists) UAM_ASSERT(uam::io::AtomicWriteFileDetailed(backup, "older backup", {}, false).success);
		uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
		uam::io::t_replace_install_errno_for_tests = EIO;
		uam::io::t_replace_install_drops_destination_for_tests = true;
		uam::io::t_replace_restore_errno_for_tests = EIO;
		const auto held = uam::io::AtomicWriteFileDetailed(file, "candidate", {}, true);
		UAM_ASSERT(!held.success && !held.primary_committed && held.replace_fallback);
		UAM_ASSERT(!fs::exists(file));
		std::vector<std::string> contents;
		for (const auto& entry : fs::directory_iterator(temp.root)) contents.push_back(uam::io::ReadTextFile(entry.path()));
		std::sort(contents.begin(), contents.end());
		// The candidate is never discarded, and the previous file survives as .bak or beside the older .bak.
		if (backup_exists)
		{
			// Kept under a name the abandoned-temporary sweeps never match, and the error names it.
			UAM_ASSERT_EQ(uam::io::ReadTextFile(backup), std::string("older backup"));
			UAM_ASSERT(contents == std::vector<std::string>({"candidate", "older backup", "previous"}));
			const auto held_copy = std::find_if(fs::directory_iterator(temp.root), fs::directory_iterator{}, [](const fs::directory_entry& entry)
			{ return entry.path().filename().string().rfind("settings.txt.held.", 0) == 0; });
			UAM_ASSERT(held_copy != fs::directory_iterator{});
			UAM_ASSERT_EQ(uam::io::ReadTextFile(held_copy->path()), std::string("previous"));
			UAM_ASSERT(held.error.find(held_copy->path().filename().string()) != std::string::npos);
		}
		else
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(backup), std::string("previous"));
			UAM_ASSERT(contents == std::vector<std::string>({"candidate", "previous"}));
		}
	}
}

UAM_TEST(DurableReplaceFallbackHoldsPreviousFileWhenAnotherFileTookTheName)
{
	ReplaceFaults faults;
	TempDir temp("uam-durable-replace-substituted");
	const fs::path file = temp.root / "settings.txt";
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "previous", {}, false).success);
	uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
	uam::io::t_replace_install_errno_for_tests = EIO;
	uam::io::t_replace_install_substitutes_destination_for_tests = true;
	const auto held = uam::io::AtomicWriteFileDetailed(file, "candidate", {}, true);
	UAM_ASSERT(!held.success && !held.primary_committed && held.replace_fallback);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("unrelated"));
	std::vector<std::string> contents;
	for (const auto& entry : fs::directory_iterator(temp.root))
	{
		const std::string name = entry.path().filename().string();
		UAM_ASSERT(name.find(".tmp.") == std::string::npos || uam::io::ReadTextFile(entry.path()) == "candidate");
		contents.push_back(uam::io::ReadTextFile(entry.path()));
	}
	std::sort(contents.begin(), contents.end());
	UAM_ASSERT(contents == std::vector<std::string>({"candidate", "previous", "unrelated"}));
}

UAM_TEST(DurableReplaceFallbackTreatsAnInstallErrorAfterTheRenameLandedAsReplaced)
{
	ReplaceFaults faults;
	TempDir temp("uam-durable-replace-landed");
	const fs::path file = temp.root / "memory.md";
	UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "previous", {}, false).success);
	uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
	uam::io::t_replace_install_errno_for_tests = EIO;
	uam::io::t_replace_install_lands_before_error_for_tests = true;
	const auto replaced = uam::io::AtomicWriteFileDetailed(file, "candidate", {}, true);
	UAM_ASSERT(replaced.success && replaced.primary_committed && replaced.replace_fallback);
	UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("candidate"));
	UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("previous"));
	UAM_ASSERT(Leftovers(temp.root, {"memory.md", "memory.md.bak"}).empty());
}

UAM_TEST(DurableReplaceFallbackUsesKeptCopyWhenItCannotTakeTheCandidateName)
{
	for (const bool preserve_backup : {false, true})
	{
		ReplaceFaults faults;
		TempDir temp("uam-durable-replace-reshape");
		const fs::path file = temp.root / "folders.txt";
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "previous", {}, false).success);
		uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
		uam::io::t_replace_reshape_errno_for_tests = EIO;
		const auto replaced = uam::io::AtomicWriteFileDetailed(file, "candidate", {}, preserve_backup);
		UAM_ASSERT(replaced.success && replaced.primary_committed && !replaced.backup_degraded);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("candidate"));
		if (preserve_backup)
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("previous"));
			UAM_ASSERT(Leftovers(temp.root, {"folders.txt", "folders.txt.bak"}).empty());
		}
		else
			UAM_ASSERT(Leftovers(temp.root, {"folders.txt"}).empty());
	}
}

UAM_TEST(DurableReplaceConditionalFallbackFailuresKeepCandidateAndEvidenceContract)
{
	// 0: install fails, destination intact. 1: install dropped the name and restore failed (held).
	for (int scenario = 0; scenario < 2; ++scenario)
	{
		ReplaceFaults faults;
		TempDir temp("uam-durable-replace-conditional-failure");
		const fs::path file = temp.root / "chat.json";
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "predecessor", {}, false).success);
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(uam::io::MakeBackupPath(file), "older backup", {}, false).success);
		const fs::path candidate = uam::io::MakeTempWritePath(file);
		const fs::path evidence = temp.root / "chat.json.evidence";
		uam::io::AtomicWriteResult staged;
		UAM_ASSERT(uam::io::WriteAndSyncAtomicTemp(candidate, "candidate", {}, staged));
		uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
		uam::io::t_replace_install_errno_for_tests = EIO;
		uam::io::t_replace_install_drops_destination_for_tests = scenario == 1;
		uam::io::t_replace_restore_errno_for_tests = scenario == 1 ? EIO : 0;
		const auto failed = uam::io::CommitSyncedAtomicTemp(file, candidate, true, {}, true, true, evidence);
		UAM_ASSERT(!failed.success && !failed.primary_committed && failed.replace_fallback);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(candidate), std::string("candidate"));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("older backup"));
		if (scenario == 0)
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("predecessor"));
			UAM_ASSERT(!fs::exists(evidence));
		}
		else
		{
			// The held predecessor stays at the reserved evidence path its owner reports.
			UAM_ASSERT(!fs::exists(file));
			UAM_ASSERT_EQ(uam::io::ReadTextFile(evidence), std::string("predecessor"));
		}
	}
}

UAM_TEST(DurableReplaceConditionalFallbackLandedAndReshapeFailuresStillCommit)
{
	for (const bool landed : {true, false})
	{
		ReplaceFaults faults;
		TempDir temp("uam-durable-replace-conditional-commit");
		const fs::path file = temp.root / "chat.json";
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "predecessor", {}, false).success);
		const fs::path candidate = uam::io::MakeTempWritePath(file);
		const fs::path evidence = temp.root / "chat.json.evidence";
		uam::io::AtomicWriteResult staged;
		UAM_ASSERT(uam::io::WriteAndSyncAtomicTemp(candidate, "candidate", {}, staged));
		uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
		if (landed)
		{
			uam::io::t_replace_install_errno_for_tests = EIO;
			uam::io::t_replace_install_lands_before_error_for_tests = true;
		}
		else
			uam::io::t_replace_reshape_errno_for_tests = EIO;
		const auto committed = uam::io::CommitSyncedAtomicTemp(file, candidate, true, {}, true, true, evidence);
		UAM_ASSERT(committed.success && committed.primary_committed && !committed.backup_degraded);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("candidate"));
		UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("predecessor"));
		UAM_ASSERT(Leftovers(temp.root, {"chat.json", "chat.json.bak"}).empty());
	}
}

UAM_TEST(DurableReplaceFallbackKeepsConditionalPredecessorEvidenceContract)
{
	for (const bool preserve_backup : {false, true})
	{
		ReplaceFaults faults;
		TempDir temp("uam-durable-replace-conditional");
		const fs::path file = temp.root / "chat.json";
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "predecessor", {}, false).success);
		const fs::path candidate = uam::io::MakeTempWritePath(file);
		const fs::path evidence = temp.root / "chat.json.evidence";
		uam::io::AtomicWriteResult staged;
		UAM_ASSERT(uam::io::WriteAndSyncAtomicTemp(candidate, "candidate", {}, staged));
		uam::io::t_rename_swap_errno_for_tests = ENOTSUP;
		bool reached_cleanup = false;
		const auto committed = uam::io::CommitSyncedAtomicTemp(file, candidate, preserve_backup, [&](uam::io::AtomicWriteStage stage)
		{
			if (stage == uam::io::AtomicWriteStage::BeforeBackupCleanup)
			{
				// Exactly where the exchange leaves it: the predecessor sits at the candidate name, evidence stays reserved.
				reached_cleanup = true;
				UAM_ASSERT_EQ(uam::io::ReadTextFile(candidate), std::string("predecessor"));
				UAM_ASSERT(!fs::exists(evidence));
			}
			return true;
		}, true, true, evidence);
		UAM_ASSERT(reached_cleanup);
		UAM_ASSERT(committed.success && committed.primary_committed && committed.replace_fallback && committed.error.empty());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("candidate"));
		UAM_ASSERT(!fs::exists(candidate) && !fs::exists(evidence));
		if (preserve_backup)
		{
			UAM_ASSERT_EQ(uam::io::ReadTextFile(uam::io::MakeBackupPath(file)), std::string("predecessor"));
			UAM_ASSERT(Leftovers(temp.root, {"chat.json", "chat.json.bak"}).empty());
		}
		else
			UAM_ASSERT(Leftovers(temp.root, {"chat.json"}).empty());
	}
}
#endif

// Shared by every platform: what a two-step native replacement (Windows ReplaceFileW) does after failing part-way.
using namespace uam_test;

namespace
{
	std::vector<std::string> FileNames(const fs::path& folder)
	{
		std::vector<std::string> names;
		for (const auto& entry : fs::directory_iterator(folder)) names.push_back(entry.path().filename().string());
		std::sort(names.begin(), names.end());
		return names;
	}

	bool MoveWithoutReplacing(const fs::path& from, const fs::path& to)
	{
		std::error_code error;
		if (fs::exists(fs::symlink_status(to, error))) return false;
		fs::rename(from, to, error);
		return !error;
	}
}

UAM_TEST(InterruptedReplaceRestoresThePreviousFileOrInstallsTheOnlyCopy)
{
	using uam::io::InterruptedReplaceOutcome;
	for (const bool evidence : {false, true})
	{
		TempDir temp("uam-interrupted-replace");
		const fs::path file = temp.root / "chat.json", candidate = temp.root / "chat.json.tmp.new", previous = temp.root / "chat.json.tmp.old";
		UAM_ASSERT(uam::io::WriteTextFile(candidate, "new"));
		UAM_ASSERT(uam::io::WriteTextFile(previous, "old"));
		uam::io::AtomicWriteResult result;
		result.error = "failed";
		UAM_ASSERT(uam::io::RecoverInterruptedReplace(file, candidate, previous, evidence, MoveWithoutReplacing, result) == InterruptedReplaceOutcome::Unchanged);
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("old"));
		UAM_ASSERT(uam::strings::Contains(result.error, "its previous file was restored"));
	}
	{
		// The previous file is gone, so the new version is the only copy and must not be thrown away.
		TempDir temp("uam-interrupted-replace-only-copy");
		const fs::path file = temp.root / "chat.json", candidate = temp.root / "chat.json.tmp.new";
		UAM_ASSERT(uam::io::WriteTextFile(candidate, "new"));
		uam::io::AtomicWriteResult result;
		result.error = "failed";
		UAM_ASSERT(uam::io::RecoverInterruptedReplace(file, candidate, temp.root / "chat.json.tmp.old", false, MoveWithoutReplacing, result) == InterruptedReplaceOutcome::Installed);
		UAM_ASSERT(result.error.empty());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("new"));
	}
}

UAM_TEST(InterruptedReplaceKeepsEverySurvivingCopyWhenNothingCanBePutBack)
{
	TempDir temp("uam-interrupted-replace-held");
	const fs::path file = temp.root / "chat.json", candidate = temp.root / "chat.json.tmp.new", previous = temp.root / "chat.json.tmp.old";
	UAM_ASSERT(uam::io::WriteTextFile(candidate, "new"));
	UAM_ASSERT(uam::io::WriteTextFile(previous, "old"));
	uam::io::AtomicWriteResult result;
	result.error = "failed";
	const auto refuse_destination = [&](const fs::path& from, const fs::path& to) { return to != file && MoveWithoutReplacing(from, to); };
	UAM_ASSERT(uam::io::RecoverInterruptedReplace(file, candidate, previous, false, refuse_destination, result) == uam::io::InterruptedReplaceOutcome::Held);
	const std::vector<std::string> names = FileNames(temp.root);
	UAM_ASSERT_EQ(names.size(), std::size_t{2});
	std::vector<std::string> contents;
	for (const std::string& name : names)
	{
		UAM_ASSERT(name.starts_with("chat.json.held.")); // No temporary-file sweep matches this name.
		UAM_ASSERT(uam::strings::Contains(result.error, name));
		contents.push_back(uam::io::ReadTextFile(temp.root / name));
	}
	std::sort(contents.begin(), contents.end());
	UAM_ASSERT_EQ(contents, (std::vector<std::string>{"new", "old"}));
}

UAM_TEST(InterruptedReplaceLeavesAnUntouchedDestinationAlone)
{
	TempDir temp("uam-interrupted-replace-untouched");
	const fs::path file = temp.root / "chat.json", candidate = temp.root / "chat.json.tmp.new";
	UAM_ASSERT(uam::io::WriteTextFile(file, "old"));
	UAM_ASSERT(uam::io::WriteTextFile(candidate, "new"));
	uam::io::AtomicWriteResult result;
	result.error = "failed";
	UAM_ASSERT(uam::io::RecoverInterruptedReplace(file, candidate, temp.root / "chat.json.tmp.old", false, MoveWithoutReplacing, result) == uam::io::InterruptedReplaceOutcome::Unchanged);
	UAM_ASSERT_EQ(result.error, std::string("failed"));
	UAM_ASSERT_EQ(FileNames(temp.root), (std::vector<std::string>{"chat.json", "chat.json.tmp.new"}));
}

#if defined(_WIN32)
UAM_TEST(DurableReplaceWindowsPartialFailureKeepsThePreviousFile)
{
	for (const bool preserve_backup : {false, true})
	{
		TempDir temp("uam-windows-partial-replace");
		const fs::path file = temp.root / "chat.json";
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "old", {}, false).success);
		uam::io::t_replace_file_error_for_tests = ERROR_UNABLE_TO_MOVE_REPLACEMENT_2;
		const uam::io::AtomicWriteResult failed = uam::io::AtomicWriteFileDetailed(file, "new", {}, preserve_backup);
		uam::io::t_replace_file_error_for_tests = 0;
		UAM_ASSERT(!failed.success && !failed.primary_committed && !failed.error.empty());
		UAM_ASSERT_EQ(uam::io::ReadTextFile(file), std::string("old"));
		UAM_ASSERT_EQ(FileNames(temp.root), (std::vector<std::string>{"chat.json"}));
		// An ordinary replacement leaves no moved-aside copy behind.
		UAM_ASSERT(uam::io::AtomicWriteFileDetailed(file, "new", {}, preserve_backup).success);
		UAM_ASSERT_EQ(FileNames(temp.root), preserve_backup ? (std::vector<std::string>{"chat.json", "chat.json.bak"}) : (std::vector<std::string>{"chat.json"}));
	}
}
#endif
