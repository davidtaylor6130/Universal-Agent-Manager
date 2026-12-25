#pragma once

#include "common/chat/chat_message_page_index.h"
#include "common/chat/message_fingerprint.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace uam
{
	/// <summary>Where a saved chat file holds one message, and what that message was.</summary>
	struct SavedTranscriptRow
	{
		chat_pages::Span span;
		/// Transcript digest of this and every earlier message, so a digest can continue after unchanged rows.
		std::uint64_t running_digest = 0;
		MessageFingerprint fingerprint;
		bool indexed_user = false;
		/// Whether reading the row back gives exactly that message; false when it holds something the file does not store.
		bool reads_back = false;
	};

	/// <summary>The rows of one chat file revision that this process wrote or read. Never saved; a different revision voids it.</summary>
	struct SavedTranscript
	{
		std::string revision;
		/// What loading that file sets as ChatSession::persisted_messages_digest.
		std::string persisted_messages_digest;
		std::vector<SavedTranscriptRow> rows;
	};

	/// <summary>The part of a transcript a save takes from the saved file instead of serialising it again.</summary>
	struct ReusedTranscriptRows
	{
		std::shared_ptr<const SavedTranscript> saved;
		/// Messages [0, count) are unchanged since the saved file was written.
		std::size_t count = 0;
		/// Transcript position of the first message the snapshot carries; at most count.
		std::size_t first_row = 0;
		/// Every message of the transcript, including those before first_row.
		std::vector<MessageFingerprint> fingerprints;

		/// Counts the unchanged rows of a transcript whose fingerprints are already filled in.
		void Match(std::shared_ptr<const SavedTranscript> candidate)
		{
			saved = std::move(candidate);
			count = 0;
			if (!saved) return;
			const std::size_t limit = std::min(saved->rows.size(), fingerprints.size());
			while (count < limit && saved->rows[count].fingerprint == fingerprints[count]) ++count;
		}
	};
}
