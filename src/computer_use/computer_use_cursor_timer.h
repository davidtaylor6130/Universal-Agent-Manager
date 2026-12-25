#pragma once

#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <thread>
#include <utility>

namespace uam::computer_use
{
	/// <summary>Hides the agent's on-screen cursor shortly after its last action, and as soon as control is paused, stopped or
	/// released, because no further tool call may come to hide it. Its thread starts with the first action.</summary>
	class CursorTimer
	{
	  public:
		CursorTimer(std::chrono::milliseconds idle, std::function<bool()> running, std::function<void()> hide, std::chrono::milliseconds poll = std::chrono::milliseconds(250))
		    : m_idle(idle), m_poll(poll), m_running(std::move(running)), m_hide(std::move(hide))
		{
		}
		CursorTimer(const CursorTimer&) = delete;
		CursorTimer& operator=(const CursorTimer&) = delete;

		~CursorTimer()
		{
			{
				const std::lock_guard<std::mutex> lock(m_mutex);
				m_closing = true;
			}
			m_changed.notify_all();
			if (m_thread.joinable()) m_thread.join();
			HideNow();
		}

		/// <summary>The cursor is about to be shown and stays until the action ends.</summary>
		void ActionStarted()
		{
			SetShown(std::chrono::steady_clock::time_point::max());
		}

		void ActionFinished()
		{
			SetShown(std::chrono::steady_clock::now() + m_idle);
		}

		void HideNow()
		{
			const std::lock_guard<std::mutex> lock(m_mutex);
			Hide();
		}

	  private:
		const std::chrono::milliseconds m_idle;
		const std::chrono::milliseconds m_poll;
		const std::function<bool()> m_running;
		const std::function<void()> m_hide;
		std::mutex m_mutex;
		std::condition_variable m_changed;
		bool m_shown = false;
		bool m_closing = false;
		std::chrono::steady_clock::time_point m_hide_at;
		std::thread m_thread;

		void SetShown(std::chrono::steady_clock::time_point hide_at)
		{
			{
				const std::lock_guard<std::mutex> lock(m_mutex);
				m_shown = true;
				m_hide_at = hide_at;
				if (!m_thread.joinable()) m_thread = std::thread([this]() { Watch(); });
			}
			m_changed.notify_all();
		}

		/// Called with the lock held, so a cursor shown for a new action is never hidden by an older decision.
		void Hide()
		{
			if (m_shown) m_hide();
			m_shown = false;
		}

		void Watch()
		{
			std::unique_lock<std::mutex> lock(m_mutex);
			while (!m_closing)
			{
				if (!m_shown)
				{
					m_changed.wait(lock);
					continue;
				}
				m_changed.wait_for(lock, m_poll);
				if (m_closing || !m_shown) continue;
				if (std::chrono::steady_clock::now() >= m_hide_at || !m_running()) Hide();
			}
		}
	};
} // namespace uam::computer_use
