#include "app/uam_control_svn_mirror.h"

#include "app/svn_git_mirror_service.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/utils/diagnostic_log.h"

#include <algorithm>
#include <set>
#include <vector>

namespace uam::uam_control_svn_mirror
{
	namespace
	{
		constexpr std::size_t kMaxCardBytes = 2048;
		constexpr std::size_t kMaxCommits = 1000;

		bool CommitId(const std::string& value)
		{
			return (value.size() == 40 || value.size() == 64) && std::ranges::all_of(value, [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
		}

		std::vector<std::string> CommitList(const nlohmann::json& value)
		{
			std::vector<std::string> commits;
			if (!value.is_array()) return commits;
			for (const auto& item : value)
				if (item.is_string()) commits.push_back(item.get<std::string>());
			return commits;
		}

		struct MirrorChat
		{
			std::filesystem::path repository, checkout;
			std::string branch, error;
		};

		MirrorChat FindMirrorChat(const std::filesystem::path& data_root, const ChatSession& chat, const SvnGitMirrorRunner& run)
		{
			MirrorChat found;
			found.error = "This chat does not work through SVN through Git, so there is nothing to pull or publish.";
			if (!uam::paths::IsControllerLocalWorkspace(chat) || !uam::paths::IsGitWorktreeIsolated(chat) || chat.workspace_branch_name.empty()) return found;
			const std::filesystem::path repository = SvnGitMirrorChatRepositoryOf(uam::paths::PathFromUtf8(chat.workspace_worktree_directory), run);
			if (repository.empty() || SvnGitMirrorOfChatRepository({data_root}, repository, run).empty()) return found;
			found.repository = repository;
			found.checkout = uam::paths::PathFromUtf8(chat.workspace_source_directory);
			found.branch = chat.workspace_branch_name;
			found.error.clear();
			return found;
		}

		WorkResult Failed(const SvnGitMirrorResult& result, std::string_view fallback)
		{
			if (!result.diagnostic.empty()) uam::diagnostics::Write("SVN mirror (agent request): " + result.diagnostic);
			return {.error = result.error.empty() ? std::string(fallback) : result.error};
		}
	}

	bool IsSvnMirrorMethod(std::string_view method) { return method == "svn_pull" || method == "svn_publish" || method == "svn_publish_preview"; }

	bool NeedsCard(std::string_view method) { return method == "svn_pull" || method == "svn_publish"; }

	bool ValidArguments(std::string_view method, const nlohmann::json& arguments)
	{
		if (!arguments.is_object()) return false;
		if (method != "svn_publish") return arguments.empty();
		if (arguments.size() != 1 || !arguments.contains("commits") || !arguments["commits"].is_array() || arguments["commits"].empty() ||
		    arguments["commits"].size() > kMaxCommits) return false;
		return std::ranges::all_of(arguments["commits"], [](const nlohmann::json& item) { return item.is_string() && CommitId(item.get<std::string>()); });
	}

	std::string CardHeader(std::string_view method) { return method == "svn_publish" ? "Publish to SVN" : "Pull from SVN"; }

	std::string CardQuestion(std::string_view method, const nlohmann::json& arguments, const nlohmann::json& preview, std::string& refusal)
	{
		refusal.clear();
		if (method == "svn_pull")
			return "Pull new SVN revisions into this chat's mirror? Pull writes nothing to SVN and changes no files in this chat; "
			       "the agent then rebases onto them itself.";
		std::vector<std::string> listed;
		if (preview.is_object() && preview.contains("commits"))
			for (const auto& commit : preview["commits"]) listed.push_back(commit.value("commit", std::string{}));
		if (listed.empty() || listed != CommitList(arguments.value("commits", nlohmann::json::array())))
		{
			refusal = "Call svn_publish_preview first and pass exactly the commits it listed, in that order; the list changed or was not previewed.";
			return {};
		}
		const std::string path = preview.value("svnPath", std::string{});
		std::string question = "Publish " + std::to_string(listed.size()) + (listed.size() == 1 ? " commit" : " commits") + " to SVN path " +
		    (path.empty() ? std::string("the repository root") : path) + ", one revision each, in this order?";
		std::size_t index = 0;
		for (const auto& commit : preview["commits"])
		{
			std::string line = "\n" + std::to_string(++index) + ". " + commit.value("subject", std::string{});
			const auto files = commit.value("files", nlohmann::json::array());
			std::size_t shown = 0;
			for (const auto& file : files)
			{
				if (shown == 4) break;
				line += (shown++ == 0 ? " — " : ", ") + file.get<std::string>();
			}
			if (files.size() > shown) line += " and " + std::to_string(files.size() - shown) + " more";
			// A long list stays whole in the tool's preview; the card says how many it does not show.
			if (question.size() + line.size() > kMaxCardBytes - 64)
			{
				question += "\n…and " + std::to_string(listed.size() - index + 1) + " more commits.";
				break;
			}
			question += line;
		}
		return question;
	}

	Work MakeWork(std::string_view method, const std::filesystem::path& data_root, const ChatSession& chat, const nlohmann::json& arguments, const bool card_shown)
	{
		return [method = std::string(method), data_root, chat, arguments, card_shown](std::stop_token stop) -> WorkResult
		{
			const SvnGitMirrorRunner run = CreateSvnGitMirrorRunner();
			const MirrorChat target = FindMirrorChat(data_root, chat, run);
			if (target.repository.empty()) return {.error = target.error};
			const SvnGitMirrorScope scope{data_root, target.checkout, {}, stop};
			if (method == "svn_publish_preview")
			{
				const SvnGitMirrorChatState state = ReadSvnGitMirrorChatState(scope, target.repository, target.branch, run);
				if (!state.ok) return Failed(state, "Could not read the SVN mirror.");
				nlohmann::json commits = nlohmann::json::array();
				for (const auto& commit : state.commits) commits.push_back({{"commit", commit.commit}, {"subject", commit.subject}, {"files", commit.files}});
				return {.ok = true,
				        .result = {{"svnPath", state.svn_path}, {"revision", state.revision}, {"branch", state.branch}, {"commits", std::move(commits)},
				                   {"note", "Pass exactly these commit ids, in this order, to svn_publish. Below YOLO the user approves the list on one card."}},
				        .reason = "Listed the commits svn_publish would write."};
			}
			if (method == "svn_pull")
			{
				const SvnGitMirrorResult pulled = PullSvnGitMirrorChat(scope, target.repository, run);
				if (!pulled.ok) return Failed(pulled, "Pulling from SVN failed.");
				return {.ok = true,
				        .result = {{"imported", pulled.imported}, {"revision", pulled.revision}, {"upstream", "svn/" + pulled.svn_path},
				                   {"note", "Your branch and files are unchanged; rebase onto the upstream to bring the revisions in."}},
				        .reason = "Pulled SVN revisions into the mirror."};
			}
			const std::vector<std::string> commits = CommitList(arguments.value("commits", nlohmann::json::array()));
			SvnGitPublishRequest request;
			// Below YOLO the card approved exactly this list; every commit the service asks about must be in it.
			request.approval = {SvnGitMirrorRequester::Agent, !card_shown, false};
			const std::set<std::string> approved(commits.begin(), commits.end());
			request.approve = [approved](const SvnGitPublishStep& step) { return !step.copy && approved.contains(step.commit); };
			const SvnGitPublishResult published = PublishSvnGitMirrorChat(scope, target.repository, target.branch, commits, request, run);
			nlohmann::json revisions = nlohmann::json::array();
			for (const auto& [commit, revision] : published.published) revisions.push_back({{"commit", commit}, {"revision", revision}});
			if (!published.ok)
			{
				WorkResult failed = Failed(published, "Publishing to SVN failed.");
				if (published.changed) failed.error = "The branch's commits changed since the preview, so nothing was published. Call svn_publish_preview again; the user approves the new list.";
				else if (!revisions.empty()) failed.error += " Already in SVN: " + std::to_string(revisions.size()) + " of the commits.";
				return failed;
			}
			return {.ok = true, .result = {{"published", std::move(revisions)}}, .reason = "Published commits to SVN."};
		};
	}
}
