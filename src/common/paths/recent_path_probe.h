#pragma once

#include "common/platform/background_thread_priority.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>

namespace uam::paths
{
	/// <summary>The display readers that share the memo; each has its own key space and probe count.</summary>
	enum class RecentPathProbeKind { CatalogWorkspace, WorkspaceOwnership };

	/// <summary>Number of disk probes RecentPathProbe ran for a reader, so tests can prove which pushes probe.</summary>
	inline std::atomic<std::size_t>& RecentPathProbeCount(RecentPathProbeKind kind)
	{
		static std::atomic<std::size_t> counts[2];
		return counts[static_cast<std::size_t>(kind)];
	}

	/// <summary>
	/// Expired entries whose fresh probe returned a different value, on any reader. A [desync] report quotes how
	/// many changed since the previous report, so a repair caused by a path resolving differently on disk can be
	/// told apart from a write that bypassed a revision stamp.
	/// </summary>
	inline std::atomic<std::size_t>& RecentPathProbeChangeCount()
	{
		static std::atomic<std::size_t> count{0};
		return count;
	}

	/// <summary>Clock the memo reads, so tests can step its expiry; nullptr restores the real clock.</summary>
	inline std::chrono::steady_clock::time_point (*&RecentPathProbeClock())()
	{
		static std::chrono::steady_clock::time_point (*clock)() = &std::chrono::steady_clock::now;
		return clock;
	}

	/// <summary>
	/// Set by the first probe that took 50 ms or longer, such as one on a network drive. From then on expired entries
	/// are refreshed on a background thread, because a drive that is slow or gone would hold up the window for each of them.
	/// </summary>
	inline std::atomic<bool>& RecentPathProbeSlowDriveSeen()
	{
		static std::atomic<bool> seen{false};
		return seen;
	}

	/// <summary>Also forgets that a slow drive was seen, so every test starts with probes on its own thread.</summary>
	inline void SetRecentPathProbeClockForTests(std::chrono::steady_clock::time_point (*clock)())
	{
		RecentPathProbeSlowDriveSeen() = false;
		RecentPathProbeClock() = clock != nullptr ? clock : &std::chrono::steady_clock::now;
	}

	/// <summary>
	/// Reuses a disk-probing path result (a canonical path, an ownership key) for two to three seconds per key.
	/// Only for display code that runs on every state push: there each scope otherwise costs a realpath on the UI thread.
	/// The first probe of a path runs on the calling thread. So does a later one while every probe has been fast; once a slow
	/// drive was seen, an expired entry is returned as it is and one background thread refreshes it, so `probe` must own
	/// everything it reads. Expiry is spread per key so one push does not repeat every probe at once. A symlink retargeted,
	/// or a folder created, inside the window is shown under its previous resolution until the entry is probed again; code
	/// that writes, launches or decides ownership must keep probing directly.
	/// </summary>
	inline std::string RecentPathProbe(RecentPathProbeKind kind, const std::string& path, std::function<std::string()> probe)
	{
		struct Entry
		{
			std::chrono::steady_clock::time_point probed_at;
			std::string value;
			bool refreshing = false;
		};
		struct Refresh
		{
			RecentPathProbeKind kind;
			std::string key;
			std::function<std::string()> probe;
		};
		struct Memo
		{
			std::mutex mutex;
			std::unordered_map<std::string, Entry> cache;
			std::deque<Refresh> waiting;
			bool worker_running = false;
		};
		// Never destroyed: a worker stuck on a drive that is gone can still be there when the process exits.
		static Memo& memo = *new Memo;
		static const auto run = [](RecentPathProbeKind probe_kind, const std::string& key, const std::function<std::string()>& read)
		{
			const std::chrono::steady_clock::time_point started = RecentPathProbeClock()();
			std::string value = read();
			const std::chrono::steady_clock::time_point finished = RecentPathProbeClock()();
			if (finished - started >= std::chrono::milliseconds(50)) RecentPathProbeSlowDriveSeen() = true;
			++RecentPathProbeCount(probe_kind);
			const std::lock_guard<std::mutex> lock(memo.mutex);
			if (const auto previous = memo.cache.find(key); previous != memo.cache.end() && previous->second.value != value) ++RecentPathProbeChangeCount();
			if (memo.cache.size() >= 4096 && !memo.cache.contains(key)) memo.cache.clear(); // ponytail: wholesale reset bounds the map; LRU only if scope counts grow.
			memo.cache[key] = Entry{finished, value};
			return value;
		};
		static const auto refresh_waiting = []
		{
			for (;;)
			{
				Refresh next;
				{
					const std::lock_guard<std::mutex> lock(memo.mutex);
					if (memo.waiting.empty())
					{
						memo.worker_running = false;
						return;
					}
					next = std::move(memo.waiting.front());
					memo.waiting.pop_front();
				}
				try { (void)run(next.kind, next.key, next.probe); }
				catch (...)
				{
					const std::lock_guard<std::mutex> lock(memo.mutex);
					if (const auto failed = memo.cache.find(next.key); failed != memo.cache.end()) failed->second.refreshing = false;
				}
			}
		};

		const std::string key = (kind == RecentPathProbeKind::CatalogWorkspace ? "catalog\n" : "ownership\n") + path;
		const std::chrono::steady_clock::time_point now = RecentPathProbeClock()();
		// Entries written by one push would otherwise all expire in the same later push.
		const std::chrono::milliseconds lifetime{2000 + static_cast<long long>(std::hash<std::string>{}(key) % 1000)};
		{
			const std::lock_guard<std::mutex> lock(memo.mutex);
			if (const auto found = memo.cache.find(key); found != memo.cache.end())
			{
				Entry& entry = found->second;
				// A clock that stepped backwards would leave the age negative and the entry alive for good; treat it as expired.
				if (entry.refreshing || (now >= entry.probed_at && now - entry.probed_at < lifetime)) return entry.value;
				if (RecentPathProbeSlowDriveSeen())
				{
					memo.waiting.push_back({kind, key, std::move(probe)});
					entry.refreshing = true;
					if (!memo.worker_running)
					{
						try
						{
							uam::platform::StartBackgroundThread(refresh_waiting).detach();
							memo.worker_running = true;
						}
						catch (const std::system_error&)
						{
							// No thread to be had: keep the last answer and try again on the next read.
							memo.waiting.pop_back();
							entry.refreshing = false;
						}
					}
					return entry.value;
				}
			}
		}
		return run(kind, key, probe);
	}
} // namespace uam::paths
