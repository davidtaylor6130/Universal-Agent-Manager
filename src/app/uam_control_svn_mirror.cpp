#include "app/uam_control_svn_mirror.h"

#include "app/svn_git_mirror_service.h"
#include "common/paths/path_utils.h"
#include "common/paths/workspace_root.h"
#include "common/utils/diagnostic_log.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <set>
#include <vector>

namespace uam::uam_control_svn_mirror
{
	namespace
	{
		/// The card shows the whole list or the call is refused: Allow approves exactly what the person could read.
		constexpr std::size_t kMaxCardBytes = 2048;
		constexpr std::size_t kMaxSubjectBytes = 120;
		constexpr std::size_t kMaxFileBytes = 160;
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

		/// A path on one bounded line, with the spaces that are part of its name.
		std::string PathLine(std::string path)
		{
			std::ranges::replace_if(path, [](char ch) { return ch == '\r' || ch == '\n'; }, ' ');
			path.resize(uam::strings::Utf8Prefix(path, kMaxFileBytes).size());
			return path;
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

		/// What a publish really wrote, as counts and revisions only, so the log can hold it too: "2 of 5 commits (r3 to r4)".
		std::string PublishedSummary(const SvnGitPublishResult& published, std::size_t requested)
		{
			std::string text = std::to_string(published.published.size()) + " of " + std::to_string(requested) + (requested == 1 ? " commit" : " commits");
			if (published.published.empty()) return text;
			const long long first = published.published.front().second, last = published.published.back().second;
			return text + " (r" + std::to_string(first) + (first == last ? std::string{} : " to r" + std::to_string(last)) + ")";
		}

		/// Written by the worker itself, so a stopped chat, a closed connection or a quitting app cannot lose the outcome.
		void LogOutcome(std::string_view action, const std::string& chat_id, const SvnGitMirrorResult& result, const std::string& summary)
		{
			uam::diagnostics::Write("SVN mirror (agent request): " + std::string(action) + " for chat " + chat_id + (result.ok ? " finished: " : result.stopped ? " was stopped: " : " failed: ") + summary + ".");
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
		if (preview.is_object() && preview.contains("commits") && preview["commits"].is_array())
			for (const auto& commit : preview["commits"]) listed.push_back(commit.value("commit", std::string{}));
		const std::vector<std::string> requested = CommitList(arguments.value("commits", nlohmann::json::array()));
		// The leading part of the preview, in its order: an agent may publish a long list in smaller batches.
		if (listed.empty() || requested.empty() || requested.size() > listed.size() || !std::equal(requested.begin(), requested.end(), listed.begin()))
		{
			refusal = "Call svn_publish_preview first and pass its commits in that order (all of them, or the first few); the list changed or was not previewed.";
			return {};
		}
		const std::string path = preview.value("svnPath", std::string{});
		std::string question = "Publish " + std::to_string(requested.size()) + (requested.size() == 1 ? " commit" : " commits") + " to SVN path " +
		    (path.empty() ? std::string("the repository root") : PathLine(path)) + (requested.size() == 1 ? ", as one revision?" : ", one revision each, in this order?");
		for (std::size_t index = 0; index < requested.size(); ++index)
		{
			const nlohmann::json& commit = preview["commits"][index];
			question += "\n" + std::to_string(index + 1) + ". " + uam::strings::SafeLine(commit.value("subject", std::string{}), kMaxSubjectBytes, true);
			for (const auto& file : commit.value("files", nlohmann::json::array()))
				if (file.is_string()) question += "\n    " + PathLine(file.get<std::string>());
		}
		if (question.size() > kMaxCardBytes)
		{
			refusal = "These commits and their files do not fit on one approval card, so nothing was asked or published; publish fewer at a time, passing the first few commits of the preview.";
			return {};
		}
		return question;
	}

	nlohmann::json CardData(std::string_view method, const nlohmann::json& arguments, const nlohmann::json& preview)
	{
		std::string refusal;
		if (method != "svn_publish" || CardQuestion(method, arguments, preview, refusal).empty() || !refusal.empty()) return nullptr;
		const std::size_t count = arguments["commits"].size();
		nlohmann::json commits = nlohmann::json::array();
		for (std::size_t index = 0; index < count; ++index)
		{
			const nlohmann::json& commit = preview["commits"][index];
			nlohmann::json files = nlohmann::json::array();
			for (const auto& file : commit.value("files", nlohmann::json::array()))
				if (file.is_string()) files.push_back(PathLine(file.get<std::string>()));
			commits.push_back({{"commit", commit.value("commit", std::string{})}, {"subject", uam::strings::SafeLine(commit.value("subject", std::string{}), kMaxSubjectBytes, true)}, {"files", std::move(files)}});
		}
		return {{"svnPath", PathLine(preview.value("svnPath", std::string{}))}, {"commits", std::move(commits)}};
	}

	Work MakeWork(std::string_view method, const std::filesystem::path& data_root, const ChatSession& chat, const nlohmann::json& arguments,
	    const SvnGitPublishApproval approval, const nlohmann::json& preview)
	{
		const std::string approved_svn_path = preview.is_object() ? preview.value("svnPath", std::string{}) : std::string{};
		std::vector<std::string> previewed;
		if (preview.is_object() && preview.contains("commits") && preview["commits"].is_array())
			for (const auto& commit : preview["commits"]) previewed.push_back(commit.value("commit", std::string{}));
		return [method = std::string(method), data_root, chat, arguments, approval, approved_svn_path, previewed](std::stop_token stop) -> WorkResult
		{
			const SvnGitMirrorRunner run = CreateSvnGitMirrorRunner();
			const MirrorChat target = FindMirrorChat(data_root, chat, run);
			if (target.repository.empty()) return {.error = target.error};
			const SvnGitMirrorScope scope{data_root, target.checkout, {}, stop};
			if (method == "svn_publish_preview")
			{
				const SvnGitMirrorChatState state = ReadSvnGitMirrorChatState(scope, target.repository, target.branch, run);
				if (!state.ok) return Failed(state, "Could not read the SVN mirror.");
				if (state.rebase_required)
					return {.ok = true,
					        .result = {{"svnPath", state.svn_path}, {"upstream", SvnGitMirrorUpstreamName(state.upstream_ref)}, {"revision", state.revision}, {"branch", state.branch}, {"commits", nlohmann::json::array()},
					                   {"rebaseRequired", true}, {"rebaseCommand", state.rebase_command}, {"note", "This branch does not contain the newest SVN revisions UAM has. Call svn_pull, which also shows this chat what other chats pulled or published, rebase onto " + SvnGitMirrorUpstreamName(state.upstream_ref) + " with `" + state.rebase_command + "`, then preview again."}},
					        .reason = "The chat must pull from SVN and rebase its branch before anything can be published."};
				nlohmann::json commits = nlohmann::json::array();
				for (const auto& commit : state.commits) commits.push_back({{"commit", commit.commit}, {"subject", commit.subject}, {"files", commit.files}});
				return {.ok = true,
				        .result = {{"svnPath", state.svn_path}, {"upstream", SvnGitMirrorUpstreamName(state.upstream_ref)}, {"revision", state.revision}, {"branch", state.branch}, {"commits", std::move(commits)},
				                   {"note", "Pass exactly these commit ids, in this order, to svn_publish. Below YOLO the user approves the list on one card."}},
				        .reason = "Listed the commits svn_publish would write."};
			}
			if (method == "svn_pull")
			{
				const SvnGitMirrorResult pulled = PullSvnGitMirrorChat(scope, target.repository, target.branch, run);
				LogOutcome("pull", chat.id, pulled, pulled.ok ? std::to_string(pulled.imported.size()) + " revisions imported" : "revisions already read are kept for the next pull");
				if (pulled.stopped) return {.error = "Pulling from SVN was stopped. SVN and this chat's branch are unchanged; the next pull continues."};
				if (!pulled.ok) return Failed(pulled, "Pulling from SVN failed.");
				nlohmann::json reply{{"imported", pulled.imported}, {"revision", pulled.revision}, {"upstream", SvnGitMirrorUpstreamName(pulled.upstream_ref)},
				                     {"note", "Your branch and files are unchanged; call svn_publish_preview to see whether a rebase must bring the revisions in, and with which command."}};
				if (const SvnGitMirrorChatState state = ReadSvnGitMirrorChatState(scope, target.repository, target.branch, run); state.ok && state.rebase_required)
				{
					reply["rebaseCommand"] = state.rebase_command;
					reply["note"] = "Your branch and files are unchanged; run `" + state.rebase_command + "` to bring the revisions in.";
				}
				else if (state.ok) reply["note"] = "Your branch and files are unchanged and already contain these revisions.";
				if (!pulled.warning.empty()) reply["warning"] = pulled.warning;
				return {.ok = true, .result = std::move(reply), .reason = "Pulled SVN revisions into the mirror."};
			}
			const std::vector<std::string> commits = CommitList(arguments.value("commits", nlohmann::json::array()));
			SvnGitPublishRequest request;
			// Below YOLO the card approved exactly this list onto exactly this path; every step the service asks about must
			// be one of those commits on that path, and the mirror itself refuses any other list or path before writing.
			request.approval = approval;
			// The preview's whole list must still be the branch's (new commits or a rebase ask again); the card approved its
			// first few or all of them, and only those are written.
			request.publish_first = commits.size();
			const std::set<std::string> approved(commits.begin(), commits.end());
			request.approve = [approved, approved_svn_path](const SvnGitPublishStep& step)
			{
				return !step.copy && step.svn_path == approved_svn_path && approved.contains(step.commit);
			};
			if (previewed.size() < commits.size() || !std::equal(commits.begin(), commits.end(), previewed.begin()))
				return {.error = "Call svn_publish_preview first and pass its commits in that order (all of them, or the first few)."};
			const SvnGitPublishResult published = PublishSvnGitMirrorChat(scope, target.repository, chat.id, target.branch, previewed, approved_svn_path, request, run);
			const std::string summary = PublishedSummary(published, commits.size());
			LogOutcome("publish", chat.id, published, summary + " in SVN");
			nlohmann::json revisions = nlohmann::json::array();
			for (const auto& [commit, revision] : published.published) revisions.push_back({{"commit", commit}, {"revision", revision}});
			if (!published.ok)
			{
				WorkResult failed = Failed(published, "Publishing to SVN failed.");
				if (published.stopped) failed.error = revisions.empty() ? "Publishing to SVN was stopped before anything was written; the commits stay on the branch." : "Publishing to SVN was stopped.";
				if (published.changed) failed.error = "The branch's commits or its SVN path changed since the preview, so nothing was published. Call svn_publish_preview again; the user approves the new list.";
				else if (!revisions.empty()) failed.error += " Already in SVN: " + summary + ".";
				return failed;
			}
			return {.ok = true, .result = {{"published", std::move(revisions)}}, .reason = "Published " + summary + " to SVN."};
		};
	}
}
