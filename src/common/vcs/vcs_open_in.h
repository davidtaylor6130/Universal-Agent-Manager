#pragma once

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace uam::vcs
{
	namespace open_in_detail
	{
		inline bool HostCharactersOnly(std::string_view host)
		{
			return !host.empty() && std::ranges::all_of(host, [](unsigned char c) { return std::isalnum(c) != 0 || c == '-' || c == '.'; });
		}

		/// A browsable path: segments separated by `/`, none empty, `.` or `..`, and nothing that would change the address' meaning.
		inline bool PlainPath(std::string_view path, const std::size_t minimum_segments)
		{
			std::size_t segments = 0;
			std::size_t start = 0;
			while (start <= path.size())
			{
				const std::size_t end = std::min(path.find('/', start), path.size());
				const std::string_view part = path.substr(start, end - start);
				if (part.empty() || part == "." || part == "..") return false;
				++segments;
				start = end + 1;
			}
			return segments >= minimum_segments && std::ranges::none_of(path, [](unsigned char c) { return c == '?' || c == '#' || c == '\\' || c == '~' || c == ':'; });
		}

		inline std::string GitWebPath(std::string path)
		{
			while (path.ends_with('/')) path.pop_back();
			if (path.ends_with(".git")) path.resize(path.size() - 4);
			return path;
		}
	} // namespace open_in_detail

	/// <summary>The web address to open for a repository remote, or nothing when there is no unambiguous one. `http` and `https`
	/// addresses are kept with any user name or password removed. For Git (`git`), `ssh://[user@]host[:22]/owner/repo(.git)` and
	/// `[user@]host:owner/repo(.git)` map to `https://host/owner/repo` when the host is a domain name and the path is plain;
	/// a non-default SSH port, a home-relative or absolute scp path and every other scheme (`svn://`, `svn+ssh://`, `file://`,
	/// `git://`) give nothing.</summary>
	inline std::optional<std::string> BrowserUrlForRemote(std::string_view remote, const bool git)
	{
		using namespace open_in_detail;
		while (!remote.empty() && std::isspace(static_cast<unsigned char>(remote.front())) != 0) remote.remove_prefix(1);
		while (!remote.empty() && std::isspace(static_cast<unsigned char>(remote.back())) != 0) remote.remove_suffix(1);
		if (remote.empty() || remote.size() > 2048 || std::ranges::any_of(remote, [](unsigned char c) { return c <= 32 || c == 127; })) return std::nullopt;

		const std::size_t protocol = remote.find("://");
		if (protocol == std::string_view::npos)
		{
			if (!git) return std::nullopt;
			// scp form: the colon must come before any slash, or it is a local path.
			const std::size_t colon = remote.find(':');
			if (colon == std::string_view::npos || remote.substr(0, colon).find('/') != std::string_view::npos) return std::nullopt;
			std::string_view host = remote.substr(0, colon);
			if (const std::size_t at = host.rfind('@'); at != std::string_view::npos) host.remove_prefix(at + 1);
			const std::string path = GitWebPath(std::string(remote.substr(colon + 1)));
			if (host.find('.') == std::string_view::npos || !HostCharactersOnly(host) || !PlainPath(path, 2)) return std::nullopt;
			return "https://" + std::string(host) + "/" + path;
		}

		std::string scheme(remote.substr(0, protocol));
		std::ranges::transform(scheme, scheme.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		const std::string_view rest = remote.substr(protocol + 3);
		const std::size_t authority_end = std::min(rest.find_first_of("/?#"), rest.size());
		std::string_view authority = rest.substr(0, authority_end);
		// Credentials and user names never reach the browser.
		if (const std::size_t at = authority.rfind('@'); at != std::string_view::npos) authority.remove_prefix(at + 1);
		std::string_view host = authority;
		std::string_view port;
		if (const std::size_t colon = authority.rfind(':'); colon != std::string_view::npos)
		{
			host = authority.substr(0, colon);
			port = authority.substr(colon + 1);
			if (port.empty() || port.size() > 5 || !std::ranges::all_of(port, [](unsigned char c) { return std::isdigit(c) != 0; })) return std::nullopt;
		}
		if (!HostCharactersOnly(host)) return std::nullopt;
		const std::string_view after = rest.substr(authority_end);
		// An `@` after the authority means user info that was not percent-encoded (a `/`, `?` or `#` in a password), so the
		// authority above was cut short and the rest of the password would reach the browser.
		if (after.find('@') != std::string_view::npos) return std::nullopt;

		if (scheme == "http" || scheme == "https")
		{
			std::string url = scheme + "://" + std::string(authority) + std::string(after);
			if (git)
			{
				const std::size_t path_end = std::min(after.find_first_of("?#"), after.size());
				url = scheme + "://" + std::string(authority) + GitWebPath(std::string(after.substr(0, path_end)));
			}
			return url;
		}
		if (git && scheme == "ssh")
		{
			if (!port.empty() && port != "22") return std::nullopt;
			if (after.empty() || after.front() != '/') return std::nullopt;
			const std::string path = GitWebPath(std::string(after.substr(1)));
			if (host.find('.') == std::string_view::npos || !PlainPath(path, 2)) return std::nullopt;
			return "https://" + std::string(host) + "/" + path;
		}
		return std::nullopt;
	}
} // namespace uam::vcs
