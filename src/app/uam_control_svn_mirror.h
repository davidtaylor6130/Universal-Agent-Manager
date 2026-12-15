#pragma once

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
	/// last received, with the SVN path; `refusal` is set, and the question empty, when the arguments are not exactly
	/// that list (David, 2026-12-15: one card per list; a changed list asks again).
	std::string CardQuestion(std::string_view method, const nlohmann::json& arguments, const nlohmann::json& preview, std::string& refusal);

	struct WorkResult
	{
		bool ok = false;
		nlohmann::json result;
		std::string error, reason;
	};
	using Work = std::function<WorkResult(std::stop_token)>;
	/// The worker's job, from values captured on the app thread. `card_shown`: the person approved exactly the listed
	/// commits on the card, so only those may be committed; false in YOLO or with the hidden setting on.
	Work MakeWork(std::string_view method, const std::filesystem::path& data_root, const ChatSession& chat, const nlohmann::json& arguments, bool card_shown);
}
