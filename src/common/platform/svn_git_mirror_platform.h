#pragma once

// Operating-system pieces of the SVN Git mirror (#521): a synced write, an exclusive lock on a file that the system
// releases when the process ends, whether a process that names the mirror still runs, and the person's Subversion
// configuration folder.

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>

#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>
#endif

namespace uam::platform
{
	/// Writes (or appends) and syncs the bytes before returning, so a rename or ref move that depends on them never sees less.
	inline bool WriteFileSynced(const std::filesystem::path& path, std::string_view content, bool append)
	{
#ifdef _WIN32
		FILE* file = _wfopen(path.c_str(), append ? L"ab" : L"wb");
#else
		FILE* file = std::fopen(path.c_str(), append ? "ab" : "wb");
#endif
		if (file == nullptr) return false;
		const bool written = std::fwrite(content.data(), 1, content.size(), file) == content.size() && std::fflush(file) == 0;
#ifdef _WIN32
		const bool synced = _commit(_fileno(file)) == 0;
#else
		const bool synced = fsync(fileno(file)) == 0;
#endif
		return std::fclose(file) == 0 && written && synced;
	}

	/// An exclusive, non-blocking lock on `path` (created when missing), held until destruction or process end.
	class ExclusiveFileLock
	{
	  public:
		explicit ExclusiveFileLock(const std::filesystem::path& path)
		{
#ifdef _WIN32
			m_file = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
			OVERLAPPED overlapped{};
			m_held = m_file != INVALID_HANDLE_VALUE && LockFileEx(m_file, LOCKFILE_EXCLUSIVE_LOCK | LOCKFILE_FAIL_IMMEDIATELY, 0, 1, 0, &overlapped);
#else
			m_file = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
			m_held = m_file >= 0 && flock(m_file, LOCK_EX | LOCK_NB) == 0;
#endif
		}
		~ExclusiveFileLock()
		{
#ifdef _WIN32
			if (m_file != INVALID_HANDLE_VALUE) CloseHandle(m_file);
#else
			if (m_file >= 0) close(m_file);
#endif
		}
		ExclusiveFileLock(const ExclusiveFileLock&) = delete;
		ExclusiveFileLock& operator=(const ExclusiveFileLock&) = delete;
		bool Held() const { return m_held; }

	  private:
		bool m_held = false;
#ifdef _WIN32
		HANDLE m_file = INVALID_HANDLE_VALUE;
#else
		int m_file = -1;
#endif
	};

	/// True when a running process has `text` (plain ASCII, as `ps` escapes the rest) on its command line, or when the
	/// process list cannot be read. Windows needs no list: a file a process still has open cannot be deleted there.
	inline bool RunningCommandLineContains(std::string_view text)
	{
#ifdef _WIN32
		(void)text;
		return false;
#else
		FILE* list = popen("ps -A -ww -o args=", "r");
		if (list == nullptr) return true;
		std::string lines;
		char buffer[4096];
		for (std::size_t count = 0; (count = std::fread(buffer, 1, sizeof(buffer), list)) > 0;) lines.append(buffer, count);
		(void)pclose(list);
		return lines.empty() || lines.find(text) != std::string::npos;
#endif
	}

	/// Where svn reads the person's configuration: %APPDATA%\Subversion on Windows, ~/.subversion elsewhere.
	inline std::filesystem::path SubversionConfigDirectory()
	{
#ifdef _WIN32
		if (const wchar_t* appdata = _wgetenv(L"APPDATA"); appdata != nullptr && *appdata != L'\0') return std::filesystem::path(appdata) / "Subversion";
#else
		if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') return std::filesystem::path(home) / ".subversion";
#endif
		return {};
	}
}
