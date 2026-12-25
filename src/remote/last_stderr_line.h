#pragma once

#include "common/utils/string_utils.h"

#include <cstddef>
#include <iostream>
#include <map>
#include <mutex>
#include <optional>
#include <streambuf>
#include <string>
#include <string_view>
#include <thread>

namespace uam::remote
{
	/// <summary>
	/// Remembers the last complete line this process wrote to stderr, which is the line the app reads its outcome from.
	/// Threads may write at the same time: each one's text is collected apart and a finished line is passed on whole. A flush passes on the
	/// calling thread's unfinished text; another thread's line then starts on a line of its own.
	/// </summary>
	class LastStderrLine final : public std::streambuf
	{
	  public:
		LastStderrLine() : m_flags(std::cerr.flags()), m_target(std::cerr.rdbuf(this))
		{
			// Left on, every << would flush its own piece of a line.
			std::cerr.unsetf(std::ios_base::unitbuf);
		}
		~LastStderrLine() override
		{
			std::cerr.rdbuf(m_target);
			std::cerr.setf(m_flags & std::ios_base::unitbuf);
			for (auto& [writer, text] : m_unfinished) (void)PassOn(writer, text, text.bytes.size());
			(void)m_target->pubsync();
		}
		LastStderrLine(const LastStderrLine&) = delete;
		LastStderrLine& operator=(const LastStderrLine&) = delete;

		std::string Line() const
		{
			std::scoped_lock lock(m_mutex);
			return m_last;
		}

	  protected:
		int_type overflow(int_type value) override
		{
			if (traits_type::eq_int_type(value, traits_type::eof())) return traits_type::not_eof(value);
			const char character = traits_type::to_char_type(value);
			return Write(std::string_view(&character, 1)) ? value : traits_type::eof();
		}
		std::streamsize xsputn(const char* bytes, std::streamsize size) override
		{
			return Write(std::string_view(bytes, static_cast<std::size_t>(size))) ? size : 0;
		}
		int sync() override
		{
			std::scoped_lock lock(m_mutex);
			const auto mine = m_unfinished.find(std::this_thread::get_id());
			const bool passed = mine == m_unfinished.end() || PassOn(mine->first, mine->second, mine->second.bytes.size());
			return m_target->pubsync() == 0 && passed ? 0 : -1;
		}

	  private:
		struct Unfinished
		{
			std::string bytes;
			std::size_t passed_on = 0;
		};

		bool Write(std::string_view bytes)
		{
			std::scoped_lock lock(m_mutex);
			const auto mine = m_unfinished.try_emplace(std::this_thread::get_id()).first;
			std::string& text = mine->second.bytes;
			text.append(bytes);
			const std::size_t end = text.rfind('\n');
			if (end == std::string::npos) return true;
			const bool passed = PassOn(mine->first, mine->second, end + 1);
			for (std::string_view finished(text.data(), end);;)
			{
				const std::size_t before = finished.rfind('\n');
				const std::string_view line = uam::strings::TrimAsciiView(before == std::string_view::npos ? finished : finished.substr(before + 1));
				if (!line.empty()) m_last = std::string(line);
				if (!line.empty() || before == std::string_view::npos) break;
				finished = finished.substr(0, before);
			}
			text.erase(0, end + 1);
			mine->second.passed_on = 0;
			if (text.empty()) m_unfinished.erase(mine);
			return passed;
		}

		bool PassOn(std::thread::id writer, Unfinished& text, std::size_t end)
		{
			if (text.passed_on >= end) return true;
			if (m_open && *m_open != writer && traits_type::eq_int_type(m_target->sputc('\n'), traits_type::eof())) return false;
			const std::streamsize size = static_cast<std::streamsize>(end - text.passed_on);
			const bool passed = m_target->sputn(text.bytes.data() + text.passed_on, size) == size;
			text.passed_on = end;
			m_open.reset();
			if (text.bytes[end - 1] != '\n') m_open = writer;
			return passed;
		}

		mutable std::mutex m_mutex;
		const std::ios_base::fmtflags m_flags;
		std::streambuf* const m_target;
		std::map<std::thread::id, Unfinished> m_unfinished;
		std::optional<std::thread::id> m_open; ///< Whose unfinished text the target's current line holds.
		std::string m_last;
	};
}
