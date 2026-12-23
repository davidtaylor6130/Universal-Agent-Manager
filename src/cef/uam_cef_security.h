#pragma once

#include "cef/cef_includes.h"
#include "common/chat/html_view.h"
#include "common/paths/path_utils.h"
#include "common/utils/range_utils.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>

#if defined(_WIN32)
#include <shellapi.h>
#include <windows.h>
#endif

#if defined(__APPLE__)
#include "common/platform/platform_application_macos.h"
#endif

namespace uam::cef
{
	inline constexpr std::string_view kFileUrlPrefix = "file://";
	inline constexpr std::string_view kLocalhostFilePrefix = "localhost/";
	inline constexpr std::string_view kLocalhostHost = "localhost";
	inline constexpr std::string_view kUamUiUrlPrefix = "uam://app/";
	inline constexpr std::string_view kUamUiIndexUrl = "uam://app/index.html";
	inline constexpr std::string_view kContentSecurityPolicy =
	    "default-src 'self'; script-src 'self'; style-src 'self' 'unsafe-inline'; "
	    "img-src 'self' data: blob: https:; font-src 'self' data:; "
	    "connect-src 'self' https://api.github.com https://registry.npmjs.org https://formulae.brew.sh; "
	    "worker-src 'self' blob:; object-src 'none'; base-uri 'none'; frame-src uam://app/html-view-frame.html";
	/// Sandboxed host page for agent HTML views. It gets its own restrictive policy instead of the app's.
	inline constexpr std::string_view kHtmlViewFrameResource = "html-view-frame.html";
	inline constexpr std::string_view kHtmlViewFrameUrl = "uam://app/html-view-frame.html";
	/// Embedder for the hidden runtime check. It frames the host page exactly as the visible card does.
	inline constexpr std::string_view kHtmlViewProbeUrl = "uam://app/html-view-probe.html";
	/// Page script reaches the network through these whatever the frame's policy says: `connect-src` does not cover WebRTC, and
	/// CEF 146 ignored the `webrtc 'block'` directive and the WebRTC IP-handling switch (not re-probed on CEF 156). UAM uses no WebRTC, so no frame gets them.
	inline constexpr std::array<const char*, 3> kRendererGlobalsRemoved = {"RTCPeerConnection", "webkitRTCPeerConnection", "RTCIceTransport"};
	/// Stops `<link rel="preconnect">` and `<link rel="dns-prefetch">`, which no policy covers and which otherwise open connections or send DNS queries from any frame. 2 means never.
	inline constexpr const char* kNetworkPredictionPreference = "net.network_prediction_options";
	inline constexpr int kNetworkPredictionNever = 2;

	/// <summary>Whether a console message's script belongs to UAM's own interface, not to an agent's HTML view.</summary>
	inline bool IsUamInterfaceScript(std::string_view source)
	{
		return (source.starts_with(kUamUiUrlPrefix) || source.starts_with(kFileUrlPrefix)) && !source.starts_with(kHtmlViewFrameUrl);
	}

	inline std::string StripUrlQueryAndFragment(std::string url)
	{
		const std::size_t query_pos = url.find('?');
		const std::size_t fragment_pos = url.find('#');
		const std::size_t cut_pos = std::min(query_pos, fragment_pos);

		if (cut_pos != std::string::npos)
		{
			url.resize(cut_pos);
		}

		return url;
	}

	inline std::string PercentDecode(std::string_view value)
	{
		std::string out;
		out.reserve(value.size());

		for (std::size_t i = 0; i < value.size(); ++i)
		{
			const char ch = value[i];
			if (ch == '%' && i + 2 < value.size())
			{
				const int hi = uam::strings::HexDigitValue(static_cast<unsigned char>(value[i + 1]));
				const int lo = uam::strings::HexDigitValue(static_cast<unsigned char>(value[i + 2]));
				if (hi >= 0 && lo >= 0)
				{
					out.push_back(static_cast<char>((hi << 4) | lo));
					i += 2;
					continue;
				}
			}

			out.push_back(ch);
		}

		return out;
	}

	inline std::string UrlScheme(const std::string& url)
	{
		const std::size_t colon_pos = url.find(':');
		if (colon_pos == std::string::npos)
		{
			return {};
		}

		return uam::strings::ToLowerAscii(url.substr(0, colon_pos));
	}

	inline std::string RemoveLocalhostFileAuthority(std::string path)
	{
		if (uam::strings::StartsWithIgnoreCase(path, kLocalhostFilePrefix))
		{
			path.erase(0, kLocalhostHost.size());
		}

		return path;
	}

	inline std::string DecodeFileUrlPathForComparison(const std::string& stripped_file_url)
	{
		if (!uam::strings::StartsWithIgnoreCase(stripped_file_url, kFileUrlPrefix))
		{
			return stripped_file_url;
		}

		return RemoveLocalhostFileAuthority(PercentDecode(stripped_file_url.substr(kFileUrlPrefix.size())));
	}

	inline std::string NormalizeFileUrlForComparison(const std::string& url)
	{
		std::string stripped = StripUrlQueryAndFragment(url);
		if (UrlScheme(stripped) != "file")
		{
			return stripped;
		}

		if (!uam::strings::StartsWithIgnoreCase(stripped, kFileUrlPrefix))
		{
			return stripped;
		}

		std::string path = DecodeFileUrlPathForComparison(stripped);

#if defined(_WIN32)
		if (path.size() >= 3 && path[0] == '/' && uam::strings::IsAsciiAlpha(static_cast<unsigned char>(path[1])) && path[2] == ':')
		{
			path.erase(0, 1);
		}
#endif

		const std::filesystem::path fs_path = uam::paths::PathFromUtf8(path);
		const std::filesystem::path final_path = uam::paths::NormalizeExistingPath(fs_path);
		return "file://" + uam::paths::PortablePathString(final_path);
	}

	inline bool IsTrustedUiUrl(const std::string& url, const std::string& trusted_index_url)
	{
		const std::string stripped_url = StripUrlQueryAndFragment(url);
		const std::string stripped_trusted = StripUrlQueryAndFragment(trusted_index_url);

		if (stripped_url.empty() || stripped_trusted.empty())
		{
			return false;
		}

		if (UrlScheme(stripped_url) == "file" && UrlScheme(stripped_trusted) == "file")
		{
			return NormalizeFileUrlForComparison(stripped_url) == NormalizeFileUrlForComparison(stripped_trusted);
		}

		return stripped_url == stripped_trusted;
	}

	/// <summary>Response policy for one packaged UI resource key (relative path).</summary>
	inline std::string ContentSecurityPolicyForUiResource(std::string_view relative_key)
	{
		return std::string(relative_key == kHtmlViewFrameResource ? uam::html_view::kContentSecurityPolicy : kContentSecurityPolicy);
	}

	/// <summary>The renderer bridge binds only in the trusted top-level UI document, never in a subframe.</summary>
	inline bool ShouldBindUiBridge(bool is_main_frame, const std::string& frame_url, const std::string& trusted_index_url)
	{
		return is_main_frame && IsTrustedUiUrl(frame_url, trusted_index_url);
	}

	inline bool IsTrustedMainFrame(CefRefPtr<CefFrame> frame, const std::string& trusted_index_url)
	{
		return frame != nullptr && frame->IsMain() && IsTrustedUiUrl(frame->GetURL().ToString(), trusted_index_url);
	}

	inline bool ShouldOpenExternally(const std::string& url)
	{
		constexpr std::array<std::string_view, 5> kExternalUrlSchemes = {
		    "http",
		    "https",
		    "mailto",
		    "ftp",
		    "tel",
		};

		const std::string scheme = UrlScheme(url);
		return uam::ranges::Contains(kExternalUrlSchemes, scheme);
	}

	enum class NavigationDecision
	{
		Allow,
		Cancel,
		CancelAndOpenExternally,
	};

	/// <summary>The main frame may load only the UI index; a subframe only the HTML view frame host.
	/// Blocked subframe navigations never open the system browser, so frame content cannot launch URLs.</summary>
	inline NavigationDecision DecideNavigation(bool is_main_frame, const std::string& url, const std::string& trusted_index_url)
	{
		if (is_main_frame ? IsTrustedUiUrl(url, trusted_index_url) : StripUrlQueryAndFragment(url) == kHtmlViewFrameUrl)
			return NavigationDecision::Allow;
		return is_main_frame && ShouldOpenExternally(url) ? NavigationDecision::CancelAndOpenExternally : NavigationDecision::Cancel;
	}

	template <typename ExternalOpener>
	inline bool CancelPopupAndOpenExternally(const std::string& url, ExternalOpener opener)
	{
		if (ShouldOpenExternally(url))
		{
			(void)opener(url);
		}
		return true;
	}

	inline bool OpenUrlExternally(const std::string& url, std::string* error_out = nullptr)
	{
#if defined(_WIN32)
		int wide_len = MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, nullptr, 0);
		if (wide_len <= 0)
		{
			if (error_out != nullptr)
			{
				*error_out = "Failed to convert URL to UTF-16.";
			}
			return false;
		}

		std::wstring wide_url(static_cast<std::size_t>(wide_len), L'\0');
		MultiByteToWideChar(CP_UTF8, 0, url.c_str(), -1, wide_url.data(), wide_len);
		wide_url.resize(static_cast<std::size_t>(wide_len - 1));
		const HINSTANCE result = ShellExecuteW(nullptr, L"open", wide_url.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
		if (reinterpret_cast<std::uintptr_t>(result) <= 32)
		{
			if (error_out != nullptr)
			{
				*error_out = "ShellExecuteW failed to open URL.";
			}
			return false;
		}
		return true;
#elif defined(__APPLE__)
		return uam::platform::OpenExternalUrl(url, error_out);
#else
		(void)url;
		if (error_out != nullptr)
		{
			*error_out = "Opening external URLs is unsupported on this platform.";
		}
		return false;
#endif
	}

	inline std::string FileUrlFromPath(const std::filesystem::path& path)
	{
		const std::filesystem::path final_path = uam::paths::NormalizeExistingOrAbsolutePath(path);
		return "file://" + std::string(final_path.has_root_name() ? "/" : "") + uam::paths::PortablePathString(final_path);
	}

	inline std::optional<std::filesystem::path> FindTrustedUiIndexPath(const std::filesystem::path& exe_dir)
	{
		std::filesystem::path current = exe_dir;
		while (!current.empty())
		{
			const auto resources_dist = current / "Resources" / "UI-V2" / "dist" / "index.html";
			if (uam::paths::PathExistsNoThrow(resources_dist))
			{
				return resources_dist;
			}

			const auto flat_dist = current / "UI-V2" / "dist" / "index.html";
			if (uam::paths::PathExistsNoThrow(flat_dist))
			{
				return flat_dist;
			}

			const std::filesystem::path parent = current.parent_path();
			if (parent == current)
			{
				break;
			}
			current = parent;
		}

		return std::nullopt;
	}

	inline std::filesystem::path ResolveTrustedUiRoot(const std::filesystem::path& exe_dir)
	{
		if (const std::optional<std::filesystem::path> index = FindTrustedUiIndexPath(exe_dir))
		{
			return uam::paths::NormalizeExistingPath(index->parent_path());
		}
		return uam::paths::NormalizeExistingOrAbsolutePath("UI-V2/dist");
	}

	/// <summary>Validates URL paths independently of the mutable installed bundle.</summary>
	inline std::optional<std::filesystem::path> TrustedUiResourceRelativePath(const std::string& raw_url)
	{
		const std::string url = StripUrlQueryAndFragment(raw_url);
		if (!uam::strings::StartsWithIgnoreCase(url, kUamUiUrlPrefix)) return std::nullopt;

		std::string relative_text = PercentDecode(
		    std::string_view(url).substr(kUamUiUrlPrefix.size()));
		if (relative_text.empty()) relative_text = "index.html";
		if (relative_text.find('\0') != std::string::npos || relative_text.find('\\') != std::string::npos)
			return std::nullopt;

		const std::filesystem::path relative = uam::paths::PathFromUtf8(relative_text);
		if (relative.empty() || relative.is_absolute() || relative.has_root_name()) return std::nullopt;
		for (const auto& component : relative)
		{
			if (component == "." || component == "..") return std::nullopt;
		}

		return relative;
	}

	inline std::optional<std::filesystem::path> ResolveTrustedUiResourcePath(
	    const std::filesystem::path& root, const std::string& raw_url)
	{
		const std::optional<std::filesystem::path> relative = TrustedUiResourceRelativePath(raw_url);
		if (!relative) return std::nullopt;
		const std::filesystem::path candidate = root / *relative;
		if (!uam::paths::IsSameOrInsideRoot(root, candidate) ||
		    uam::paths::IsLinkOrReparsePointNoThrow(candidate) ||
		    !uam::paths::IsRegularFileNoThrow(candidate)) return std::nullopt;
		return uam::paths::NormalizeExistingPath(candidate);
	}

	inline std::string ResolveTrustedUiIndexUrl(const std::filesystem::path& exe_dir)
	{
		(void)exe_dir;
		return std::string(kUamUiIndexUrl);
	}

	inline std::string ResolveTrustedUiIndexUrl()
	{
		CefString exe_dir_str;
		if (CefGetPath(PK_DIR_EXE, exe_dir_str))
		{
			return ResolveTrustedUiIndexUrl(uam::paths::PathFromUtf8(exe_dir_str.ToString()));
		}

		return ResolveTrustedUiIndexUrl(".");
	}
} // namespace uam::cef
