#pragma once

#include "common/state/app_state.h"
#include "common/utils/nlohmann_json_utils.h"
#include "common/utils/string_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

/// Codex sends `mcpServer/elicitation/request` when an MCP server needs the user: to approve one of its tools, to fill in
/// a small form, or to finish a step on a web page. Every answer is {action, content, _meta}.
namespace uam::codex::elicitation
{
	inline constexpr const char* kAcceptLabel = "Accept";
	inline constexpr const char* kDeclineLabel = "Decline";
	inline constexpr const char* kFinishedLabel = "I have finished";
	inline constexpr const char* kSkipLabel = "Leave this empty";
	/// The server chooses its field names, so they are prefixed: none can pass for one of UAM's own question cards.
	inline constexpr const char* kActionId = "mcp:action";
	inline constexpr const char* kFieldIdPrefix = "mcp-field:";

	inline nlohmann::json ObjectField(const nlohmann::json& value, const char* key)
	{
		const nlohmann::json* field = nlohmann_json::FindObjectField(value, key);
		return field == nullptr ? nlohmann::json::object() : *field;
	}

	/// A tool approval never asks for values, so a server's own form or web page cannot pass for one and skip its question.
	inline bool IsToolApproval(const nlohmann::json& params)
	{
		return nlohmann_json::StringViewOrEmpty(ObjectField(params, "_meta"), "codex_approval_kind") == "mcp_tool_call" &&
		    nlohmann_json::StringViewOrEmpty(params, "mode") != "url" && ObjectField(ObjectField(params, "requestedSchema"), "properties").empty();
	}

	/// Whether Codex offers to remember the approval until this session ends.
	inline bool OffersSessionApproval(const nlohmann::json& params)
	{
		const nlohmann::json meta = ObjectField(params, "_meta");
		const nlohmann::json* persist = nlohmann_json::FindField(meta, "persist");
		return persist != nullptr && (*persist == "session" || (persist->is_array() && std::ranges::find(*persist, nlohmann::json("session")) != persist->end()));
	}

	/// Whether a Computer Use server asks. Only the user, on the computer it would control, may allow that.
	inline bool FromComputerUse(const nlohmann::json& params)
	{
		std::string server = strings::ToLowerAscii(nlohmann_json::StringViewOrEmpty(params, "serverName"));
		std::ranges::replace(server, '_', '-');
		return server.find("computer-use") != std::string::npos || server.find("uam-computer") != std::string::npos;
	}

	/// The arguments of a tool call as name and value rows; a list or group keeps its JSON text.
	inline std::vector<AcpPermissionArgumentState> Arguments(const nlohmann::json& arguments)
	{
		std::vector<AcpPermissionArgumentState> rows;
		for (nlohmann::json::const_iterator argument = arguments.cbegin(); argument != arguments.cend(); ++argument)
			rows.push_back({argument.key(), argument->is_string() ? argument->get<std::string>() : argument->dump(2, ' ', false, nlohmann::json::error_handler_t::replace),
			    argument->is_structured() && !argument->empty()});
		return rows;
	}

	inline nlohmann::json Result(const char* action, nlohmann::json content = nullptr, nlohmann::json meta = nullptr)
	{
		return {{"action", action}, {"content", std::move(content)}, {"_meta", std::move(meta)}};
	}

	/// The fixed answers of one form field, as the label shown and the value sent. Empty for free text and numbers.
	inline std::vector<std::pair<std::string, nlohmann::json>> Choices(const nlohmann::json& field)
	{
		std::vector<std::pair<std::string, nlohmann::json>> choices;
		if (nlohmann_json::StringViewOrEmpty(field, "type") == "boolean") return {{"Yes", true}, {"No", false}};
		const nlohmann::json source = nlohmann_json::StringViewOrEmpty(field, "type") == "array" ? ObjectField(field, "items") : field;
		for (const char* key : {"oneOf", "anyOf"})
			if (const nlohmann::json* titled = nlohmann_json::FindField(source, key); titled != nullptr && titled->is_array())
				for (const nlohmann::json& option : *titled)
					if (const nlohmann::json* value = nlohmann_json::FindStringField(option, "const"); value != nullptr)
						choices.emplace_back(nlohmann_json::TrimmedStringValueOr(option, "title", value->get<std::string>()), *value);
		if (const nlohmann::json* values = nlohmann_json::FindField(source, "enum"); values != nullptr && values->is_array())
		{
			const nlohmann::json* names = nlohmann_json::FindField(source, "enumNames");
			for (std::size_t index = 0; index < values->size(); ++index)
			{
				if (!(*values)[index].is_string()) continue;
				const bool named = names != nullptr && names->is_array() && index < names->size() && (*names)[index].is_string();
				choices.emplace_back(named ? (*names)[index].get<std::string>() : (*values)[index].get<std::string>(), (*values)[index]);
			}
		}
		return choices;
	}

	inline bool IsRequired(const nlohmann::json& schema, const std::string& name)
	{
		const nlohmann::json* required = nlohmann_json::FindField(schema, "required");
		return required != nullptr && required->is_array() && std::ranges::find(*required, nlohmann::json(name)) != required->end();
	}

	/// <summary>The questions that ask for this request's answer. Empty when UAM cannot show the request.</summary>
	inline std::vector<AcpUserInputQuestionState> Questions(const nlohmann::json& params)
	{
		std::vector<AcpUserInputQuestionState> questions;
		const std::string server = nlohmann_json::TrimmedStringValueOr(params, "serverName", "MCP server");
		const std::string message = nlohmann_json::TrimmedStringValueOr(params, "message", "This MCP server needs your answer.");
		const std::string_view mode = nlohmann_json::StringViewOrEmpty(params, "mode");
		if (mode == "url")
		{
			const std::string url = nlohmann_json::TrimmedStringValueOr(params, "url", "");
			if (url.empty()) return {};
			AcpUserInputQuestionState question;
			question.id = kActionId;
			question.header = server;
			question.question = message + "\n\n" + url;
			question.options = {{kFinishedLabel, "Open the page, complete it, then choose this."}, {kDeclineLabel, "Do not use this page."}};
			questions.push_back(std::move(question));
			return questions;
		}
		if (!mode.empty() && mode != "form") return {};
		const nlohmann::json schema = ObjectField(params, "requestedSchema");
		const nlohmann::json properties = ObjectField(schema, "properties");
		if (properties.empty())
		{
			AcpUserInputQuestionState question;
			question.id = kActionId;
			question.header = server;
			question.question = message;
			question.options = {{kAcceptLabel, ""}, {kDeclineLabel, ""}};
			questions.push_back(std::move(question));
			return questions;
		}
		for (nlohmann::json::const_iterator field = properties.cbegin(); field != properties.cend(); ++field)
		{
			const std::string_view type = nlohmann_json::StringViewOrEmpty(*field, "type");
			const std::vector<std::pair<std::string, nlohmann::json>> choices = Choices(*field);
			if (type != "string" && type != "number" && type != "integer" && type != "boolean" && type != "array") return {};
			if (type == "array" && choices.empty()) return {};
			AcpUserInputQuestionState question;
			question.id = kFieldIdPrefix + field.key();
			question.header = server;
			const std::string title = nlohmann_json::TrimmedStringValueOr(*field, "title", field.key());
			const std::string description = nlohmann_json::TrimmedStringValueOr(*field, "description", "");
			question.question = (questions.empty() ? message + "\n\n" : std::string{}) + title + (description.empty() ? std::string{} : ": " + description);
			question.is_multiple = type == "array";
			question.is_other = choices.empty();
			for (const std::pair<std::string, nlohmann::json>& choice : choices) question.options.push_back({choice.first, ""});
			if (!IsRequired(schema, field.key())) question.options.push_back({kSkipLabel, ""});
			questions.push_back(std::move(question));
		}
		return questions;
	}

	/// <summary>Turns the user's answers into the reply Codex expects. No answers cancels the request.
	/// Nothing is returned, with the reason in `error`, when an answer does not fit its field.</summary>
	inline std::optional<nlohmann::json> Answer(const nlohmann::json& params, const std::map<std::string, std::vector<std::string>>& answers, std::string& error)
	{
		if (answers.empty()) return Result("cancel");
		const nlohmann::json schema = ObjectField(params, "requestedSchema");
		const nlohmann::json properties = ObjectField(schema, "properties");
		if (nlohmann_json::StringViewOrEmpty(params, "mode") == "url" || properties.empty())
		{
			const auto chosen = answers.find(kActionId);
			if (chosen == answers.end() || chosen->second.empty()) return Result("cancel");
			if (chosen->second.front() == kDeclineLabel) return Result("decline");
			if (chosen->second.front() != kAcceptLabel && chosen->second.front() != kFinishedLabel)
			{
				error = "Choose one of the offered answers.";
				return std::nullopt;
			}
			return Result("accept", nlohmann::json::object());
		}
		if (const auto action = answers.find(kActionId); action != answers.end() && action->second == std::vector<std::string>{kDeclineLabel}) return Result("decline");
		nlohmann::json content = nlohmann::json::object();
		for (nlohmann::json::const_iterator field = properties.cbegin(); field != properties.cend(); ++field)
		{
			const std::string name = nlohmann_json::TrimmedStringValueOr(*field, "title", field.key());
			const std::vector<std::pair<std::string, nlohmann::json>> choices = Choices(*field);
			const std::string_view type = nlohmann_json::StringViewOrEmpty(*field, "type");
			const bool required = IsRequired(schema, field.key());
			const auto answered = answers.find(kFieldIdPrefix + field.key());
			std::vector<std::string> values = answered == answers.end() ? std::vector<std::string>{} : answered->second;
			if (!required) std::erase(values, std::string(kSkipLabel));
			if (values.empty())
			{
				if (!required) continue;
				error = "Answer \"" + name + "\" first.";
				return std::nullopt;
			}
			nlohmann::json converted = nlohmann::json::array();
			for (const std::string& value : values)
			{
				if (!choices.empty())
				{
					const auto choice = std::ranges::find_if(choices, [&value](const std::pair<std::string, nlohmann::json>& item) { return item.first == value; });
					if (choice == choices.end())
					{
						error = "Choose one of the offered answers for \"" + name + "\".";
						return std::nullopt;
					}
					converted.push_back(choice->second);
				}
				else if (type == "number" || type == "integer")
				{
					const nlohmann::json number = nlohmann::json::parse(strings::Trim(value), nullptr, false);
					if (!(type == "integer" ? number.is_number_integer() : number.is_number()))
					{
						error = "Enter a " + std::string(type == "integer" ? "whole " : "") + "number for \"" + name + "\".";
						return std::nullopt;
					}
					converted.push_back(number);
				}
				else
					converted.push_back(value);
			}
			content[field.key()] = type == "array" ? converted : converted.front();
		}
		return Result("accept", std::move(content));
	}
} // namespace uam::codex::elicitation
