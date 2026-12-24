#pragma once

#include "common/models/app_models.h"
#include "common/models/revisioned_vector.h"
#include "common/models/stamped_elements.h"
#include "common/utils/hash_utils.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace uam
{
	/// <summary>
	/// Remembers the digest of each chat's summary between state pushes, so a push recomputes only the chats whose
	/// summary may differ and its cost follows what changed instead of how many chats there are.
	///
	/// A digest is reused while its chat was not opened for writing since (ChatSession::change_stamp and the revision of
	/// its transcript), while nothing outside the chat was read for it (Computed::self_contained), and while nobody marked
	/// it. The owner of a pass marks the chats whose outside inputs moved: Align, then Mark, then Recompute.
	///
	/// A stamp cannot see a write through a reference kept from before the digest was computed. Such a write normally
	/// follows within the same action, so a chat opened in the last few seconds is recomputed anyway (kSettleTime), and
	/// Verify recomputes the others a slice at a time and reports any that differ.
	/// </summary>
	class ChatDigestTable
	{
	  public:
		using TimePoint = std::chrono::steady_clock::time_point;
		static constexpr std::chrono::seconds kSettleTime{3};
		/// Chats still settling that a pass recomputes, newest first. A loop that opens every chat would otherwise make every pass recompute them all.
		static constexpr std::size_t kMaxSettlingChats = 32;

		struct Computed
		{
			std::uint64_t digest = 0;
			/// Nothing outside the chat was read, other than inputs whose changes the owner marks.
			bool self_contained = false;
		};

		/// <summary>Matches what is remembered to the chats as they are now and marks every chat opened for writing since.</summary>
		void Align(const std::vector<ChatSession>& chats, TimePoint now)
		{
			++m_pass;
			Unmark();
			m_parents_moved = false;
			// While no chat anywhere was opened for writing, added or moved, this list is as the last pass left it.
			const Seen seen{chats.data(), chats.size(), ChangeStamp::Latest(), RevisionedVector<Message>::LatestRevision()};
			if (m_layout == 0 || !(seen == m_seen))
			{
				if (!AlignInPlace(chats)) AlignByIdentity(chats);
				m_seen = seen;
			}
			Settle(now);
		}

		/// <summary>Has this pass recompute the chat: something its summary reads moved, or is too short-lived to remember.</summary>
		void Mark(std::string_view id)
		{
			const auto [first, last] = m_positions.equal_range(id);
			for (auto entry = first; entry != last; ++entry) MarkPosition(entry->second);
		}
		void MarkAll()
		{
			for (std::size_t position = 0; position < m_entries.size(); ++position) MarkPosition(position);
		}
		/// <summary>Marks the visible chats the predicate accepts.</summary>
		template <class Predicate> void MarkIf(const std::vector<ChatSession>& chats, Predicate&& predicate)
		{
			for (std::size_t position = 0; position < m_entries.size(); ++position)
				if (m_entries[position].visible && !m_entries[position].marked && predicate(chats[position])) MarkPosition(position);
		}

		/// <summary>Computes the marked chats, and the chats that follow a parent whose settings moved. compute(chat, position) returns Computed.</summary>
		template <class Compute> void Recompute(const std::vector<ChatSession>& chats, Compute&& compute)
		{
			// Marks added while computing (none today) are covered too.
			for (std::size_t index = 0; index < m_marked.size(); ++index) Update(chats, m_marked[index], compute);
			m_marked.clear();
			if (!m_parents_moved) return;
			m_parents_moved = false;
			for (std::size_t position = 0; position < m_entries.size(); ++position)
				if (m_entries[position].visible && m_entries[position].follows_parent && m_entries[position].pass != m_pass) Update(chats, position, compute);
		}

		/// <summary>
		/// Recomputes up to limit chats this pass reused and that were not checked in this cycle, and calls
		/// diverged(chat) for each whose digest differed. Returns whether every chat has been checked in the cycle.
		/// </summary>
		template <class Compute, class Diverged>
		bool Verify(const std::vector<ChatSession>& chats, std::uint64_t cycle, std::size_t limit, Compute&& compute, Diverged&& diverged)
		{
			bool finished = true;
			for (std::size_t position = 0; position < m_entries.size(); ++position)
			{
				Entry& entry = m_entries[position];
				if (entry.checked == cycle) continue;
				if (entry.visible && entry.pass != m_pass)
				{
					if (limit == 0)
					{
						finished = false;
						break;
					}
					--limit;
					const std::uint64_t remembered = m_digests[position];
					Update(chats, position, compute);
					if (m_digests[position] != remembered) diverged(chats[position]);
				}
				entry.checked = cycle;
			}
			// A repaired parent may carry a setting its sub-agent chats follow.
			Recompute(chats, compute);
			return finished;
		}

		/// <summary>One digest per chat, by its place in the chat list; zero for a chat the interface does not list.</summary>
		const std::vector<std::uint64_t>& Digests() const { return m_digests; }
		/// <summary>Changes whenever a chat is added, removed, moved, shown or hidden: until then a place names the same chat.</summary>
		std::uint64_t Layout() const { return m_layout; }
		/// <summary>Visible chats whose remembered digest this pass reused.</summary>
		std::size_t ReusedCount() const
		{
			return static_cast<std::size_t>(std::ranges::count_if(m_entries, [this](const Entry& entry) { return entry.visible && entry.pass != m_pass; }));
		}
		/// <summary>The chat with this id in the list last aligned, or null.</summary>
		const ChatSession* Find(const std::vector<ChatSession>& chats, std::string_view id) const
		{
			const auto found = m_positions.find(id);
			return found == m_positions.end() || found->second >= chats.size() ? nullptr : &chats[found->second];
		}

		/// <summary>A sub-agent or goal chat is listed under its owner, never as a chat of its own.</summary>
		static bool IsInternal(const ChatSession& chat) { return !chat.agent_run_id.empty() || !chat.goal_owner_chat_id.empty(); }

	  private:
		struct Entry
		{
			std::string id;
			std::uint64_t stamp = 0;
			std::uint64_t transcript = 0;
			/// What a sub-agent chat reads from its parents to follow their memory level.
			std::uint64_t parent_identity = 0;
			/// The pass that last computed it, and the verifying cycle that last checked it.
			std::uint64_t pass = 0;
			std::uint64_t checked = 0;
			bool marked = false;
			bool visible = false;
			bool self_contained = false;
			bool follows_parent = false;
		};

		struct Seen
		{
			const ChatSession* chats = nullptr;
			std::size_t count = 0;
			std::uint64_t latest_stamp = 0;
			std::uint64_t latest_transcript = 0;
			bool operator==(const Seen&) const = default;
		};

		static bool Listed(const ChatSession& chat) { return !IsInternal(chat); }

		static std::uint64_t ParentIdentity(const ChatSession& chat)
		{
			std::uint64_t hash = uam::hashing::kFnv1a64OffsetBasis;
			const auto add = [&hash](std::string_view text)
			{
				hash = (hash ^ std::hash<std::string_view>{}(text)) * uam::hashing::kFnv1a64Prime;
				hash = (hash ^ text.size()) * uam::hashing::kFnv1a64Prime;
			};
			for (const std::string* field : {&chat.id, &chat.created_at, &chat.memory_level, &chat.provider_id, &chat.execution_host_id, &chat.agent_run_id,
			         &chat.goal_owner_chat_id, &chat.managed_root_chat_id, &chat.managed_root_created_at, &chat.subagent_parent_chat_id, &chat.subagent_parent_created_at})
				add(*field);
			return (hash ^ (chat.memory_enabled ? 1u : 2u)) * uam::hashing::kFnv1a64Prime;
		}

		void MarkPosition(std::size_t position)
		{
			if (std::exchange(m_entries[position].marked, true)) return;
			m_marked.push_back(position);
		}

		void Unmark()
		{
			for (const std::size_t position : m_marked) m_entries[position].marked = false;
			m_marked.clear();
		}

		/// <summary>The usual case: the same chats in the same places. False when they are not; nothing is lost then.</summary>
		bool AlignInPlace(const std::vector<ChatSession>& chats)
		{
			if (m_layout == 0 || chats.size() != m_entries.size()) return false;
			for (std::size_t position = 0; position < chats.size(); ++position)
			{
				const ChatSession& chat = chats[position];
				const Entry& entry = m_entries[position];
				if (entry.stamp == chat.change_stamp.value() && entry.transcript == chat.messages.revision()) continue;
				if (entry.id != chat.id || entry.visible != Listed(chat))
				{
					Unmark();
					return false;
				}
				MarkPosition(position);
			}
			return true;
		}

		void AlignByIdentity(const std::vector<ChatSession>& chats)
		{
			// Copied from, never moved from: m_positions still views the ids these entries hold.
			const std::vector<Entry> previous = std::exchange(m_entries, std::vector<Entry>(chats.size()));
			const std::vector<std::uint64_t> previous_digests = std::exchange(m_digests, std::vector<std::uint64_t>(chats.size(), 0));
			std::vector<char> taken(previous.size(), 0);
			for (std::size_t position = 0; position < chats.size(); ++position)
			{
				const ChatSession& chat = chats[position];
				Entry& entry = m_entries[position];
				const auto [first, last] = m_positions.equal_range(chat.id);
				for (auto known = first; known != last; ++known)
				{
					if (taken[known->second]) continue;
					taken[known->second] = 1;
					entry = previous[known->second];
					m_digests[position] = previous_digests[known->second];
					break;
				}
				const bool visible = Listed(chat);
				const bool unchanged = entry.pass != 0 && entry.visible == visible && entry.stamp == chat.change_stamp.value() && entry.transcript == chat.messages.revision();
				entry.id = chat.id;
				entry.visible = visible;
				if (!unchanged) MarkPosition(position);
			}
			// The keys view the ids kept in m_entries, so they are taken after that vector has its final elements.
			m_positions.clear();
			m_positions.reserve(m_entries.size());
			for (std::size_t position = 0; position < m_entries.size(); ++position) m_positions.emplace(m_entries[position].id, position);
			// Layouts are compared between tables too (one per thread), so a value is never used twice.
			static std::atomic<std::uint64_t> next_layout{0};
			m_layout = ++next_layout;
			m_parents_moved = true;
		}

		/// <summary>Marks the chats whose digest is not remembered: opened too recently, or read from something outside the chat.</summary>
		void Settle(TimePoint now)
		{
			if (m_settling_since == TimePoint{} || now < m_settling_since || now - m_settling_since >= kSettleTime)
			{
				// A clock that stepped back says nothing about how long ago the chats were opened, so none settle by it.
				if (m_settling_since != TimePoint{} && now >= m_settling_since) m_settled_stamp = m_settling_stamp;
				m_settling_since = now;
				m_settling_stamp = ChangeStamp::Latest();
			}
			std::vector<std::pair<std::uint64_t, std::size_t>> settling;
			for (std::size_t position = 0; position < m_entries.size(); ++position)
			{
				const Entry& entry = m_entries[position];
				if (!entry.visible || entry.marked) continue;
				if (!entry.self_contained) MarkPosition(position);
				else if (entry.stamp > m_settled_stamp) settling.emplace_back(entry.stamp, position);
			}
			if (settling.size() > kMaxSettlingChats)
			{
				std::ranges::nth_element(settling, settling.begin() + static_cast<std::ptrdiff_t>(kMaxSettlingChats), std::ranges::greater{});
				settling.resize(kMaxSettlingChats);
			}
			for (const auto& [stamp, position] : settling) MarkPosition(position);
		}

		template <class Compute> void Update(const std::vector<ChatSession>& chats, std::size_t position, Compute& compute)
		{
			const ChatSession& chat = chats[position];
			Entry& entry = m_entries[position];
			entry.marked = false;
			entry.pass = m_pass;
			entry.stamp = chat.change_stamp.value();
			entry.transcript = chat.messages.revision();
			const std::uint64_t parent_identity = ParentIdentity(chat);
			m_parents_moved = m_parents_moved || parent_identity != entry.parent_identity;
			entry.parent_identity = parent_identity;
			entry.follows_parent = !chat.subagent_parent_chat_id.empty();
			if (!entry.visible)
			{
				m_digests[position] = 0;
				return;
			}
			const Computed computed = compute(chat, position);
			// Zero marks a chat the interface does not list.
			m_digests[position] = computed.digest == 0 ? 1 : computed.digest;
			entry.self_contained = computed.self_contained;
		}

		std::vector<Entry> m_entries;
		std::vector<std::uint64_t> m_digests;
		std::unordered_multimap<std::string_view, std::size_t> m_positions;
		std::vector<std::size_t> m_marked;
		Seen m_seen;
		std::uint64_t m_layout = 0;
		std::uint64_t m_pass = 0;
		bool m_parents_moved = false;
		TimePoint m_settling_since{};
		std::uint64_t m_settling_stamp = 0;
		std::uint64_t m_settled_stamp = 0;
	};
} // namespace uam
