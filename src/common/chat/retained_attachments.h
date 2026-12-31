#pragma once

#include "common/models/app_models.h"

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

namespace uam
{
	/// Keeps the attachments an edited message names, in the order it names them: the order its images now have in the
	/// text. False, changing nothing, when an ID is empty, repeated or not exactly one of the attachments.
	inline bool KeepRetainedAttachments(std::vector<MessageAttachment>& attachments, const std::vector<std::string>& retained_ids)
	{
		std::vector<MessageAttachment> kept;
		for (const std::string& id : retained_ids)
		{
			if (id.empty() || std::ranges::count(attachments, id, &MessageAttachment::id) != 1 || std::ranges::count(kept, id, &MessageAttachment::id) != 0)
				return false;
			kept.push_back(*std::ranges::find(attachments, id, &MessageAttachment::id));
		}
		attachments = std::move(kept);
		return true;
	}
} // namespace uam
