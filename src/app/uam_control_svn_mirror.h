#pragma once

#include "app/svn_git_mirror_service.h"
#include "common/models/app_models.h"

#include <nlohmann/json.hpp>

#include <filesystem>
#include <functional>
#include <stop_token>
#include <string>
#include <string_view>

/// The UAM tools an agent uses to request SVN through Git actions (#521): svn_publish_preview lists what would be
/// published, svn_pull and svn_publish ask the person below YOLO. Each runs on a worker and replies when done.
namespace uam::uam_control_svn_mirror
{
	bool IsSvnMirrorMethod(std::string_view method);
	/// svn_pull and svn_publish: below YOLO each waits for the person's card unless the hidden remote-commit setting is on.
	bool NeedsCard(std::string_view method);
	bool ValidArguments(std::string_view method, const nlohmann::json& arguments);
	std::string CardHeader(std::string_view method);
	/// The card's question. For svn_publish it lists every commit (subject and files) of the preview this connection
	/// last received, with every file and the SVN path; `refusal` is set, and the question empty, when the arguments are
	/// not the preview's list (or its first few, in order) or the whole list does not fit on the card (David, 2026-12-15:
	/// one card per list; a changed list asks again).
	std::string CardQuestion(std::string_view method, const nlohmann::json& arguments, const nlohmann::json& preview, std::string& refusal);

	/// The svn_publish card's structured content: {svnPath, commits: [{commit, subject, files}]} for exactly the requested
	/// commits of the preview (each line bounded as in the question text); null when CardQuestion would refuse.
	nlohmann::json CardData(std::string_view method, const nlohmann::json& arguments, const nlohmann::json& preview);

	struct WorkResult
	{
		bool ok = false;
		nlohmann::json result;
		std::string error, reason;
	};
	using Work = std::function<WorkResult(std::stop_token)>;
	/// The worker's job, from values captured on the app thread.
	/// `approval` says whether the card was shown (requester Agent below YOLO) or skipped (YOLO, or the hidden setting as
	/// `remote_commit_override`); `preview` is the connection's last svn_publish_preview result: its whole list and path are
	/// the identity the publish is checked against.
	Work MakeWork(std::string_view method, const std::filesystem::path& data_root, const ChatSession& chat, const nlohmann::json& arguments,
	    SvnGitPublishApproval approval, const nlohmann::json& preview);
}
