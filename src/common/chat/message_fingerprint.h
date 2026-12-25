#pragma once

#include "common/models/app_models.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <random>
#include <string_view>
#include <vector>

namespace uam
{
	/// <summary>Tells whether a message still equals an earlier one without keeping the earlier one in memory.</summary>
	/// 128 bits, seeded once per process: never store one or compare it with another process's.
	struct MessageFingerprint
	{
		std::uint64_t low = 0;
		std::uint64_t high = 0;
		bool operator==(const MessageFingerprint&) const = default;
	};

	namespace message_fingerprint_detail
	{
		/// Four 64-bit lanes in xxHash64's round. A round is a bijection of its lane, so one changed word always
		/// changes the state; the lanes are folded only at the end.
		class Hasher
		{
		public:
			Hasher() : m_lanes(Seed()) {}

			void Word(std::uint64_t value)
			{
				Round(m_next++ & 3U, value);
			}

			void Text(std::string_view text)
			{
				const char* bytes = text.data();
				std::size_t left = text.size();
				// The length first, so neighbouring texts cannot trade bytes.
				Word(left);
				for (; left >= 32; bytes += 32, left -= 32)
				{
					std::array<std::uint64_t, 4> words;
					std::memcpy(words.data(), bytes, 32);
					for (std::size_t lane = 0; lane < 4; ++lane) Round(lane, words[lane]);
				}
				for (; left != 0;)
				{
					std::uint64_t word = 0;
					const std::size_t count = left < 8 ? left : 8;
					std::memcpy(&word, bytes, count);
					Word(word);
					bytes += count;
					left -= count;
				}
			}

			void Text(const std::optional<std::string>& text)
			{
				Word(text ? 1 : 0);
				if (text) Text(std::string_view(*text));
			}

			void Number(const std::optional<std::int64_t>& value)
			{
				Word(value ? 1 : 0);
				Word(value ? static_cast<std::uint64_t>(*value) : 0);
			}

			void Texts(const std::vector<std::string>& texts)
			{
				Word(texts.size());
				for (const std::string& text : texts) Text(std::string_view(text));
			}

			MessageFingerprint Finish() const
			{
				MessageFingerprint result{kPrime3, kPrime4};
				for (std::size_t lane = 0; lane < 4; ++lane)
				{
					result.low = Mix(result.low ^ m_lanes[lane]);
					result.high = Mix(result.high + std::rotl(m_lanes[3 - lane], 29));
				}
				return result;
			}

		private:
			static constexpr std::uint64_t kPrime1 = 0x9E3779B185EBCA87ULL;
			static constexpr std::uint64_t kPrime2 = 0xC2B2AE3D27D4EB4FULL;
			static constexpr std::uint64_t kPrime3 = 0x165667B19E3779F9ULL;
			static constexpr std::uint64_t kPrime4 = 0x85EBCA77C2B2AE63ULL;

			static std::uint64_t Mix(std::uint64_t value)
			{
				value = (value ^ (value >> 33)) * kPrime2;
				value = (value ^ (value >> 29)) * kPrime3;
				return value ^ (value >> 32);
			}

			static const std::array<std::uint64_t, 4>& Seed()
			{
				static const std::array<std::uint64_t, 4> seed = []
				{
					std::random_device random;
					std::array<std::uint64_t, 4> lanes;
					std::uint64_t clock = static_cast<std::uint64_t>(std::chrono::steady_clock::now().time_since_epoch().count());
					for (std::uint64_t& lane : lanes)
						lane = Mix((static_cast<std::uint64_t>(random()) << 32) ^ random() ^ ++clock);
					return lanes;
				}();
				return seed;
			}

			void Round(std::size_t lane, std::uint64_t value)
			{
				m_lanes[lane] = std::rotl(m_lanes[lane] + value * kPrime2, 31) * kPrime1;
			}

			std::array<std::uint64_t, 4> m_lanes;
			std::size_t m_next = 0;
		};

		// Each function names every field in a structured binding, so a field added to the model stops the build here
		// instead of being left out of saved chats.
		inline void Add(Hasher& hasher, const SubAgentChild& child)
		{
			const auto& [id, title, status, started_at, finished_at, duration] = child;
			hasher.Text(std::string_view(id));
			hasher.Text(std::string_view(title));
			hasher.Text(std::string_view(status));
			hasher.Number(started_at);
			hasher.Number(finished_at);
			hasher.Number(duration);
		}

		inline void Add(Hasher& hasher, const ToolCall& tool)
		{
			const auto& [id, name, args_json, result_text, status, is_sub_agent, sub_agent_id, sub_agent_title, kind, approval_status,
			    task_id, child_activity, sub_agent_children, sub_agent_children_authoritative] = tool;
			for (const std::string* text : {&id, &name, &args_json, &result_text, &status, &sub_agent_id, &sub_agent_title, &kind,
			         &approval_status, &task_id, &child_activity})
				hasher.Text(std::string_view(*text));
			hasher.Word((is_sub_agent ? 1U : 0U) | (sub_agent_children_authoritative ? 2U : 0U));
			hasher.Word(sub_agent_children.size());
			for (const SubAgentChild& child : sub_agent_children) Add(hasher, child);
		}

		inline void Add(Hasher& hasher, const MessagePlanEntry& entry)
		{
			const auto& [content, priority, status] = entry;
			hasher.Text(std::string_view(content));
			hasher.Text(std::string_view(priority));
			hasher.Text(std::string_view(status));
		}

		inline void Add(Hasher& hasher, const MessageBlock& block)
		{
			const auto& [type, text, tool_call_id, request_id_json, title, compaction_tokens_before, compaction_tokens_after] = block;
			for (const std::string* value : {&type, &text, &tool_call_id, &request_id_json, &title}) hasher.Text(std::string_view(*value));
			hasher.Word(static_cast<std::uint64_t>(compaction_tokens_before));
			hasher.Word(static_cast<std::uint64_t>(compaction_tokens_after));
		}

		inline void Add(Hasher& hasher, const MessageAttachment& attachment)
		{
			const auto& [id, name, kind, mime_type, path, size_bytes, copied, preview_key, preview_origin_path, source, source_uri,
			    origin_execution_host_id, native_part_key, native_tool_call_id, native_source_field, native_asset_key, content_digest,
			    native_inline_payload] = attachment;
			for (const std::string* text : {&id, &name, &kind, &mime_type, &path, &preview_key, &preview_origin_path, &source_uri,
			         &origin_execution_host_id, &native_part_key, &native_tool_call_id, &native_source_field, &native_asset_key, &content_digest})
				hasher.Text(std::string_view(*text));
			hasher.Word(size_bytes);
			hasher.Word((copied ? 1U : 0U) | (static_cast<std::uint64_t>(source) << 1U));
			// The payload is outside message equality: its digest above stands for the bytes.
			(void)native_inline_payload;
		}
	}

	inline MessageFingerprint FingerprintMessage(const Message& message)
	{
		const auto& [role, content, created_at, provider, tokens_input, tokens_output, estimated_cost_usd, time_to_first_token_ms,
		    processing_time_ms, interrupted, stop_reason, priority_steer, checkpoint_sha, checkpoint_parent_sha, workspace_head_sha, tool_calls, thoughts,
		    plan_summary, plan_entries, blocks, markdown_store_files, markdown_store_prompt_blocks, attachments, model_id, continues_turn,
		    acp_prompt_not_sent, acp_prompt_discarded, provider_event_ids, managed_origin_run_id, native_input_id, input_write_completed,
		    input_delivery_tracked, origin_request_id] = message;
		message_fingerprint_detail::Hasher hasher;
		for (const std::string* text : {&content, &created_at, &provider, &stop_reason, &checkpoint_sha, &checkpoint_parent_sha, &workspace_head_sha, &thoughts,
		         &plan_summary, &model_id})
			hasher.Text(std::string_view(*text));
		for (const int number : {tokens_input, tokens_output, time_to_first_token_ms, processing_time_ms})
			hasher.Word(static_cast<std::uint64_t>(number));
		hasher.Word(std::bit_cast<std::uint64_t>(estimated_cost_usd));
		std::uint64_t flags = static_cast<std::uint64_t>(role);
		for (const bool flag : {interrupted, priority_steer, continues_turn, acp_prompt_not_sent, acp_prompt_discarded, input_write_completed,
		         input_delivery_tracked})
			flags = (flags << 1U) | (flag ? 1U : 0U);
		hasher.Word(flags);
		hasher.Text(managed_origin_run_id);
		hasher.Text(native_input_id);
		hasher.Text(origin_request_id);
		hasher.Texts(markdown_store_files);
		hasher.Texts(markdown_store_prompt_blocks);
		hasher.Texts(provider_event_ids);
		hasher.Word(tool_calls.size());
		for (const ToolCall& tool : tool_calls) message_fingerprint_detail::Add(hasher, tool);
		hasher.Word(plan_entries.size());
		for (const MessagePlanEntry& entry : plan_entries) message_fingerprint_detail::Add(hasher, entry);
		hasher.Word(blocks.size());
		for (const MessageBlock& block : blocks) message_fingerprint_detail::Add(hasher, block);
		hasher.Word(attachments.size());
		for (const MessageAttachment& attachment : attachments) message_fingerprint_detail::Add(hasher, attachment);
		return hasher.Finish();
	}

	inline std::vector<MessageFingerprint> FingerprintMessages(const std::vector<Message>& messages)
	{
		std::vector<MessageFingerprint> fingerprints;
		fingerprints.reserve(messages.size());
		for (const Message& message : messages) fingerprints.push_back(FingerprintMessage(message));
		return fingerprints;
	}

	inline bool MessagesMatchFingerprints(const std::vector<Message>& messages, const std::vector<MessageFingerprint>& fingerprints)
	{
		return messages.size() == fingerprints.size() && std::equal(messages.begin(), messages.end(), fingerprints.begin(),
		    [](const Message& message, const MessageFingerprint& fingerprint) { return FingerprintMessage(message) == fingerprint; });
	}
}
