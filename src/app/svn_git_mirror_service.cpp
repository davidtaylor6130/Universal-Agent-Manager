#include "app/svn_git_mirror_service.h"

#include "common/paths/path_utils.h"
#include "common/platform/svn_git_mirror_platform.h"
#include "common/utils/base64.h"
#include "common/utils/hash_utils.h"
#include "common/utils/string_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>


namespace uam
{
	namespace
	{
		namespace fs = std::filesystem;
		using Json = nlohmann::json;

		/// SVN's own default when the configuration sets no `global-ignores` (svn 1.14).
		constexpr std::string_view kSvnDefaultGlobalIgnores = "*.o *.lo *.la *.al .libs *.so *.so.[0-9]* *.a *.pyc *.pyo __pycache__ *.rej *~ #*# .#* .*.swp .DS_Store [Tt]humbs.db";
		constexpr std::string_view kUpstreamPrefix = "refs/uam-svn/upstream";
		constexpr const char* kRevisionMapFile = "revmap.jsonl";
		constexpr const char* kPublishJournalFile = "publish-journal.json";
		constexpr const char* kStateFile = "state.json";
		/// A path's commits in the state file that SVN has, or may have, and that only its next Pull maps.
		constexpr const char* kUnpulledPublishes = "unpulled_publishes";
		constexpr std::string_view kStartPrefix = "refs/uam-svn/start";
		constexpr std::size_t kArgumentChunk = 200;
		constexpr std::string_view kCommitProperty = "uam:git-commit";
		constexpr std::string_view kBranchProperty = "uam:git-branch";
		/// The one line UAM adds to an SVN log message when the server refuses its revision properties.
		constexpr std::string_view kCommitTrailer = "UAM-Git-Commit: ";
		constexpr const char* kPublishMessage = "publish-message.txt";
		/// svn's out-of-date errors: SVN refused the commit atomically, so nothing was written.
		constexpr std::string_view kOutOfDateCodes[] = {"E155011", "E160028", "E170004", "E160024", "E155015", "E160020"};
		/// A start-commit or pre-commit hook blocked the commit.
		constexpr std::string_view kHookBlockedCode = "E165001";

		/// One plain line for the person; SVN's and Git's own output stays in the diagnostic log.
		struct MirrorError
		{
			std::string message;
			/// For the diagnostic log only: which step refused and svn's or Git's first line, never shown to the person.
			std::string detail = {};
			/// The caller's stop ended the action, always between two changes to SVN.
			bool stopped = false;
		};

		/// A stopped action ends with one line; whatever it left in the bridge is cleaned up by the next one.
		MirrorError StoppedError() { return {"The SVN mirror action was stopped; the next one tidies up after it.", {}, true}; }

		/// What the diagnostic log may hold about a failed step: the tool, the step and svn's error code, never the tool's
		/// text, which carries repository URLs, paths and branch names.
		std::string Detail(std::string_view tool, std::string_view step, std::string_view output)
		{
			std::string detail = std::string(tool) + " " + std::string(step) + " failed";
			for (std::size_t at = 0; at + 7 <= output.size(); ++at)
				if ((output[at] == 'E' || output[at] == 'W') && (at == 0 || !std::isalnum(static_cast<unsigned char>(output[at - 1]))) &&
				    std::all_of(output.begin() + static_cast<std::ptrdiff_t>(at) + 1, output.begin() + static_cast<std::ptrdiff_t>(at) + 7, [](char ch) { return ch >= '0' && ch <= '9'; }))
					return detail + " (" + std::string(output.substr(at, 7)) + ")";
			return detail;
		}

		std::string Trim(std::string_view text)
		{
			const auto first = text.find_first_not_of(" \t\r\n");
			if (first == std::string_view::npos) return {};
			const auto last = text.find_last_not_of(" \t\r\n");
			return std::string(text.substr(first, last - first + 1));
		}

		bool ParseRevision(std::string_view text, long long& revision)
		{
			const std::string trimmed = Trim(text);
			const auto [end, code] = std::from_chars(trimmed.data(), trimmed.data() + trimmed.size(), revision);
			return !trimmed.empty() && code == std::errc{} && end == trimmed.data() + trimmed.size() && revision >= 0;
		}

		// ----- Minimal reading of svn's --xml output: svn escapes only the predefined entities and numeric references.

		void AppendUtf8(std::string& out, std::uint32_t code_point)
		{
			if (code_point < 0x80) out.push_back(static_cast<char>(code_point));
			else if (code_point < 0x800)
			{
				out.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
				out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
			}
			else if (code_point < 0x10000)
			{
				out.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
				out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
			}
			else
			{
				out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
				out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
			}
		}

		std::string XmlText(std::string_view text)
		{
			std::string out;
			out.reserve(text.size());
			for (std::size_t index = 0; index < text.size();)
			{
				const std::size_t semicolon = text[index] == '&' ? text.find(';', index) : std::string_view::npos;
				if (semicolon == std::string_view::npos || semicolon - index > 10)
				{
					out.push_back(text[index++]);
					continue;
				}
				const std::string_view name = text.substr(index + 1, semicolon - index - 1);
				if (name == "amp") out.push_back('&');
				else if (name == "lt") out.push_back('<');
				else if (name == "gt") out.push_back('>');
				else if (name == "quot") out.push_back('"');
				else if (name == "apos") out.push_back('\'');
				else if (name.starts_with("#x") || name.starts_with("#"))
				{
					const bool hex = name.starts_with("#x");
					std::uint32_t value = 0;
					const std::string_view digits = name.substr(hex ? 2 : 1);
					std::from_chars(digits.data(), digits.data() + digits.size(), value, hex ? 16 : 10);
					AppendUtf8(out, value);
				}
				else out.append(text.substr(index, semicolon - index + 1));
				index = semicolon + 1;
			}
			return out;
		}

		/// One element: its opening tag (attributes) and its inner text, in document order.
		struct XmlElement
		{
			std::string_view tag, body;
		};

		std::vector<XmlElement> XmlElements(std::string_view xml, std::string_view name)
		{
			std::vector<XmlElement> elements;
			const std::string open = "<" + std::string(name), close = "</" + std::string(name) + ">";
			std::size_t position = 0;
			while ((position = xml.find(open, position)) != std::string_view::npos)
			{
				const std::size_t after = position + open.size();
				if (after >= xml.size() || (xml[after] != '>' && xml[after] != ' ' && xml[after] != '\n' && xml[after] != '\t' && xml[after] != '\r' && xml[after] != '/'))
				{
					position = after;
					continue;
				}
				const std::size_t tag_end = xml.find('>', after);
				if (tag_end == std::string_view::npos) break;
				const std::string_view tag = xml.substr(position, tag_end - position + 1);
				if (tag.ends_with("/>"))
				{
					elements.push_back({tag, {}});
					position = tag_end + 1;
					continue;
				}
				const std::size_t end = xml.find(close, tag_end);
				if (end == std::string_view::npos) break;
				elements.push_back({tag, xml.substr(tag_end + 1, end - tag_end - 1)});
				position = end + close.size();
			}
			return elements;
		}

		std::string XmlAttribute(std::string_view tag, std::string_view name)
		{
			const std::string key = " " + std::string(name) + "=\"";
			std::size_t start = tag.find(key);
			if (start == std::string_view::npos)
			{
				const std::string line_key = "\n" + std::string(name) + "=\"";
				start = tag.find(line_key);
				if (start == std::string_view::npos) return {};
			}
			start += key.size();
			const std::size_t end = tag.find('"', start);
			return end == std::string_view::npos ? std::string{} : XmlText(tag.substr(start, end - start));
		}

		std::string XmlChildText(std::string_view body, std::string_view name)
		{
			const auto elements = XmlElements(body, name);
			return elements.empty() ? std::string{} : XmlText(elements.front().body);
		}

		/// A `property` element's value; svn writes one that XML cannot hold as base64.
		std::string XmlPropertyValue(const XmlElement& property)
		{
			std::string value = XmlText(property.body);
			std::string decoded;
			return XmlAttribute(property.tag, "encoding") == "base64" && uam::base64::Decode(Trim(value), decoded) ? decoded : value;
		}

		// ----- Names, keys and encodings.

		bool Unreserved(unsigned char ch)
		{
			return std::isalnum(ch) || ch == '-' || ch == '_';
		}

		std::string PercentEncode(std::string_view text, bool keep_slash)
		{
			static constexpr char kHex[] = "0123456789ABCDEF";
			std::string out;
			for (const unsigned char ch : text)
			{
				if (Unreserved(ch) || (keep_slash && ch == '/') || (keep_slash && (ch == '.' || ch == '~'))) out.push_back(static_cast<char>(ch));
				else
				{
					out.push_back('%');
					out.push_back(kHex[ch >> 4]);
					out.push_back(kHex[ch & 0x0F]);
				}
			}
			return out;
		}

		std::string PercentDecode(std::string_view text)
		{
			std::string out;
			for (std::size_t index = 0; index < text.size(); ++index)
			{
				unsigned value = 0;
				if (text[index] == '%' && index + 2 < text.size() &&
				    std::from_chars(text.data() + index + 1, text.data() + index + 3, value, 16).ptr == text.data() + index + 3)
				{
					out.push_back(static_cast<char>(value));
					index += 2;
				}
				else out.push_back(text[index]);
			}
			return out;
		}

		/// Scheme and host compared without regard to case; the path keeps its case.
		std::string NormalizedRootUrl(std::string_view url)
		{
			std::string normalized(url);
			while (normalized.ends_with('/')) normalized.pop_back();
			const std::size_t scheme = normalized.find("://");
			if (scheme == std::string::npos) return normalized;
			const std::size_t host_end = normalized.find('/', scheme + 3);
			const std::size_t limit = host_end == std::string::npos ? normalized.size() : host_end;
			for (std::size_t index = 0; index < limit; ++index) normalized[index] = static_cast<char>(std::tolower(static_cast<unsigned char>(normalized[index])));
			return normalized;
		}

		std::string HashName(std::string_view text)
		{
			return uam::hashing::Hex64Padded(uam::hashing::Fnv1a64(text));
		}

		/// svn prints Windows' own separators there; elsewhere a backslash is an ordinary character of a file name.
		std::string SlashPath(std::string text)
		{
			if constexpr (uam::paths::kHostUsesWindowsPathRules) std::replace(text.begin(), text.end(), '\\', '/');
			while (text.starts_with("./")) text.erase(0, 2);
			if (text == ".") text.clear();
			return text;
		}

		/// SHA-1 of `data` in lower-case hex: the checksum `svn info` gives for a file's text as the repository stores it.
		std::string Sha1Hex(std::string_view data)
		{
			std::uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
			std::string message(data);
			const std::uint64_t bits = static_cast<std::uint64_t>(data.size()) * 8;
			message.push_back(static_cast<char>(0x80));
			while (message.size() % 64 != 56) message.push_back('\0');
			for (int shift = 56; shift >= 0; shift -= 8) message.push_back(static_cast<char>((bits >> shift) & 0xFF));
			const auto rotate = [](std::uint32_t value, int count) { return (value << count) | (value >> (32 - count)); };
			for (std::size_t block = 0; block < message.size(); block += 64)
			{
				std::uint32_t w[80];
				for (int i = 0; i < 16; ++i)
					w[i] = (static_cast<std::uint32_t>(static_cast<unsigned char>(message[block + 4 * i])) << 24) | (static_cast<std::uint32_t>(static_cast<unsigned char>(message[block + 4 * i + 1])) << 16) |
					    (static_cast<std::uint32_t>(static_cast<unsigned char>(message[block + 4 * i + 2])) << 8) | static_cast<std::uint32_t>(static_cast<unsigned char>(message[block + 4 * i + 3]));
				for (int i = 16; i < 80; ++i) w[i] = rotate(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
				std::uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
				for (int i = 0; i < 80; ++i)
				{
					const std::uint32_t f = i < 20 ? (b & c) | (~b & d) : i < 40 ? b ^ c ^ d : i < 60 ? (b & c) | (b & d) | (c & d) : b ^ c ^ d;
					const std::uint32_t k = i < 20 ? 0x5A827999 : i < 40 ? 0x6ED9EBA1 : i < 60 ? 0x8F1BBCDC : 0xCA62C1D6;
					const std::uint32_t next = rotate(a, 5) + f + e + k + w[i];
					e = d;
					d = c;
					c = rotate(b, 30);
					b = a;
					a = next;
				}
				h[0] += a;
				h[1] += b;
				h[2] += c;
				h[3] += d;
				h[4] += e;
			}
			static constexpr char kHex[] = "0123456789abcdef";
			std::string hex;
			for (const std::uint32_t value : h)
				for (int shift = 28; shift >= 0; shift -= 4) hex.push_back(kHex[(value >> shift) & 0xF]);
			return hex;
		}

		bool ReadFileBytes(const fs::path& path, std::string& out)
		{
			std::ifstream file(path, std::ios::binary);
			if (!file) return false;
			out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
			return true;
		}

		bool WriteSynced(const fs::path& path, std::string_view content, bool append) { return uam::platform::WriteFileSynced(path, content, append); }

		bool WriteFileBytes(const fs::path& path, std::string_view content)
		{
			std::ofstream file(path, std::ios::binary | std::ios::trunc);
			file.write(content.data(), static_cast<std::streamsize>(content.size()));
			return static_cast<bool>(file.flush());
		}

		/// Rewrites a file of a private checkout. SVN keeps `svn:needs-lock` files read-only, so the write is allowed for the
		/// rewrite only.
		bool RewriteCheckedOutFile(const fs::path& path, std::string_view content)
		{
			std::error_code error;
			const fs::perms before = fs::status(path, error).permissions();
			const bool read_only = !error && (before & fs::perms::owner_write) == fs::perms::none;
			if (read_only) fs::permissions(path, fs::perms::owner_write, fs::perm_options::add, error);
			const bool written = WriteFileBytes(path, content);
			if (read_only) fs::permissions(path, before, fs::perm_options::replace, error);
			return written;
		}

		/// Synced write-then-rename, so a reader sees the old or the new file, never a partial one.
		void ReplaceFile(const fs::path& path, std::string_view content)
		{
			fs::path temporary = path;
			temporary += ".tmp";
			std::error_code error;
			if (!WriteSynced(temporary, content, false)) throw MirrorError{"UAM could not write the SVN mirror's records."};
			fs::rename(temporary, path, error);
			if (error) throw MirrorError{"UAM could not write the SVN mirror's records."};
		}

		/// Turns every content conversion off for a Git repository, whatever its committed `.gitattributes` say: the mirror
		/// holds SVN's exact bytes, and Git would otherwise change them in the checkouts and commits made from it.
		void WriteExactAttributes(const fs::path& git_dir)
		{
			constexpr std::string_view kExact = "* -text -ident -filter -working-tree-encoding\n";
			const fs::path file = git_dir / "info" / "attributes";
			std::string text;
			if (ReadFileBytes(file, text) && text.ends_with(kExact)) return;
			// The last matching line wins.
			if (!text.empty() && text.back() != '\n') text += '\n';
			std::error_code error;
			fs::create_directories(file.parent_path(), error);
			try
			{
				ReplaceFile(file, text + std::string(kExact));
			}
			catch (const MirrorError&)
			{
				// A panel refresh and a Pull may write it at the same moment; one of them is enough.
				if (!ReadFileBytes(file, text) || !text.ends_with(kExact)) throw;
			}
		}

		/// Appends one synced line. A stop mid-append can leave a partial last line; the next line starts on its own line.
		void AppendSyncedLine(const fs::path& path, const std::string& line)
		{
			std::string existing;
			const bool torn = ReadFileBytes(path, existing) && !existing.empty() && existing.back() != '\n';
			if (!WriteSynced(path, (torn ? "\n" : "") + line + "\n", true)) throw MirrorError{"UAM could not write the SVN mirror's records."};
		}

		std::vector<std::string> SplitWhitespace(std::string_view text)
		{
			std::vector<std::string> words;
			std::istringstream stream{std::string(text)};
			for (std::string word; stream >> word;) words.push_back(word);
			return words;
		}

		std::vector<std::string> SplitLines(std::string_view text)
		{
			std::vector<std::string> lines;
			for (std::size_t start = 0; start < text.size();)
			{
				const std::size_t end = std::min(text.find_first_of("\r\n", start), text.size());
				if (end > start) lines.emplace_back(text.substr(start, end - start));
				start = end + 1;
			}
			return lines;
		}

		fs::path DefaultSvnConfigDirectory() { return uam::platform::SubversionConfigDirectory(); }

		/// `[miscellany] global-ignores` from the SVN configuration, read the way svn reads it (a line starting with
		/// whitespace continues the value); SVN's default list when it is not set.
		std::vector<std::string> ClientGlobalIgnores(const fs::path& config_directory)
		{
			std::string config;
			const fs::path directory = config_directory.empty() ? DefaultSvnConfigDirectory() : config_directory;
			if (directory.empty() || !ReadFileBytes(directory / "config", config)) return SplitWhitespace(kSvnDefaultGlobalIgnores);
			std::istringstream lines(config);
			bool miscellany = false, reading = false, found = false;
			std::string value;
			for (std::string line; std::getline(lines, line);)
			{
				if (!line.empty() && line.back() == '\r') line.pop_back();
				if (reading && !line.empty() && (line.front() == ' ' || line.front() == '\t'))
				{
					value += " " + Trim(line);
					continue;
				}
				reading = false;
				const std::string trimmed = Trim(line);
				if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';') continue;
				if (trimmed.front() == '[')
				{
					miscellany = trimmed == "[miscellany]";
					continue;
				}
				const std::size_t separator = trimmed.find_first_of("=:");
				if (!miscellany || separator == std::string::npos) continue;
				std::string key = Trim(trimmed.substr(0, separator));
				std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
				if (key != "global-ignores") continue;
				value = Trim(trimmed.substr(separator + 1));
				reading = found = true;
			}
			return found ? SplitWhitespace(value) : SplitWhitespace(kSvnDefaultGlobalIgnores);
		}

		/// Escapes Git glob characters in a literal folder name, so `lib[1]` means that folder and not `lib1`.
		std::string GlobEscape(std::string_view text)
		{
			std::string out;
			for (const char ch : text)
			{
				if (ch == '*' || ch == '?' || ch == '[' || ch == '\\') out.push_back('\\');
				out.push_back(ch);
			}
			return out;
		}

		/// A path below `folder`, relative and with forward slashes, from svn's absolute or relative name. svn makes a
		/// relative target absolute from its resolved working folder (`/private/var` for `/var` on macOS).
		std::string SvnNameBelow(const fs::path& folder, const std::string& name)
		{
			std::string path = SlashPath(name);
			std::error_code error;
			const fs::path resolved = fs::weakly_canonical(folder, error);
			for (const fs::path& base_path : {folder, error ? folder : resolved})
			{
				const std::string base = SlashPath(uam::paths::Utf8PathString(base_path));
				if (path == base) return {};
				if (path.starts_with(base + "/")) return path.substr(base.size() + 1);
			}
			return path;
		}

		/// Expanded keyword names each `svn:keywords` value covers.
		const std::map<std::string, std::vector<std::string>>& KeywordNames()
		{
			static const std::map<std::string, std::vector<std::string>> names{{"Id", {"Id"}}, {"Header", {"Header"}},
			    {"Date", {"Date", "LastChangedDate"}}, {"LastChangedDate", {"Date", "LastChangedDate"}},
			    {"Rev", {"Rev", "Revision", "LastChangedRevision"}}, {"Revision", {"Rev", "Revision", "LastChangedRevision"}},
			    {"LastChangedRevision", {"Rev", "Revision", "LastChangedRevision"}}, {"Author", {"Author", "LastChangedBy"}},
			    {"LastChangedBy", {"Author", "LastChangedBy"}}, {"URL", {"URL", "HeadURL"}}, {"HeadURL", {"URL", "HeadURL"}}};
			return names;
		}

		/// Contracts expanded keywords the way svn does (`$Id: … $` to `$Id$`, a fixed-width `$Id:: … $` to the same width
		/// of spaces). False when a keyword is one UAM does not know; the caller then asks svn for the stored text.
		bool ContractKeywordText(std::string& text, const std::string& keywords)
		{
			std::set<std::string> names;
			for (const auto& keyword : SplitWhitespace(keywords))
			{
				const auto found = KeywordNames().find(keyword);
				if (found == KeywordNames().end()) return false;
				names.insert(found->second.begin(), found->second.end());
			}
			std::string out;
			std::size_t index = 0;
			while (index < text.size())
			{
				bool replaced = false;
				if (text[index] == '$')
					for (const auto& name : names)
					{
						if (text.compare(index + 1, name.size(), name) != 0 || index + 1 + name.size() >= text.size() || text[index + 1 + name.size()] != ':') continue;
						std::size_t value = index + 2 + name.size();
						const bool fixed = value < text.size() && text[value] == ':';
						if (fixed) ++value;
						if (value >= text.size() || text[value] != ' ') continue;
						const std::size_t end = text.find_first_of("$\n", value);
						if (end == std::string::npos || text[end] != '$') continue;
						out += "$" + name;
						if (fixed) out += "::" + std::string(end - (index + 3 + name.size()), ' ');
						out += "$";
						index = end + 1;
						replaced = true;
						break;
					}
				if (!replaced) out.push_back(text[index++]);
			}
			text = std::move(out);
			return true;
		}

		/// SVN's pattern match for auto-props (apr_fnmatch on a name): `*`, `?` and `[...]` with ranges and `!`/`^`.
		bool GlobMatch(std::string_view pattern, std::string_view name)
		{
			std::size_t p = 0, n = 0, star = std::string_view::npos, resume = 0;
			while (n < name.size())
			{
				if (p < pattern.size() && pattern[p] == '*')
				{
					star = p++;
					resume = n;
					continue;
				}
				bool matched = false;
				std::size_t next = p + 1;
				if (p < pattern.size() && pattern[p] == '?') matched = true;
				else if (p < pattern.size() && pattern[p] == '[')
				{
					std::size_t at = p + 1;
					const bool negate = at < pattern.size() && (pattern[at] == '!' || pattern[at] == '^');
					if (negate) ++at;
					bool in = false;
					const std::size_t start = at;
					while (at < pattern.size() && (pattern[at] != ']' || at == start))
					{
						if (at + 2 < pattern.size() && pattern[at + 1] == '-' && pattern[at + 2] != ']')
						{
							in = in || (name[n] >= pattern[at] && name[n] <= pattern[at + 2]);
							at += 3;
						}
						else
						{
							if (name[n] == pattern[at]) in = true;
							++at;
						}
					}
					if (at < pattern.size())
					{
						matched = in != negate;
						next = at + 1;
					}
					else matched = name[n] == '[';
				}
				else if (p < pattern.size()) matched = pattern[p] == name[n];
				if (matched)
				{
					p = next;
					++n;
				}
				else if (star != std::string_view::npos)
				{
					p = star + 1;
					n = ++resume;
				}
				else return false;
			}
			while (p < pattern.size() && pattern[p] == '*') ++p;
			return p == pattern.size();
		}

		/// Adds the properties the auto-props `rules` (lines of `pattern = name=value;name2`, `;;` for a literal `;`) give a
		/// new file called `name`; later rules win, and letter case does not matter, as in SVN.
		void ApplyAutoProps(std::string_view rules, std::string_view name, std::map<std::string, std::string>& properties)
		{
			std::istringstream lines{std::string(rules)};
			for (std::string line; std::getline(lines, line);)
			{
				const std::size_t equals = line.find('=');
				const std::string trimmed = Trim(line);
				if (equals == std::string::npos || trimmed.empty() || trimmed.front() == '#') continue;
				if (!GlobMatch(uam::strings::ToLowerAscii(Trim(line.substr(0, equals))), uam::strings::ToLowerAscii(name))) continue;
				std::vector<std::string> items{""};
				const std::string values = line.substr(equals + 1);
				for (std::size_t index = 0; index < values.size(); ++index)
				{
					if (values[index] == ';' && index + 1 < values.size() && values[index + 1] == ';') { items.back().push_back(';'); ++index; }
					else if (values[index] == ';') items.emplace_back();
					else items.back().push_back(values[index]);
				}
				for (const auto& item : items)
				{
					const std::size_t at = item.find('=');
					const std::string property = Trim(item.substr(0, at));
					if (!property.empty()) properties[property] = at == std::string::npos ? std::string("*") : Trim(item.substr(at + 1));
				}
			}
		}

		/// The client's own `[auto-props]`, applied only when `[miscellany] enable-auto-props` is yes.
		std::string ClientAutoProps(const fs::path& config_directory)
		{
			std::string config;
			const fs::path directory = config_directory.empty() ? uam::platform::SubversionConfigDirectory() : config_directory;
			if (directory.empty() || !ReadFileBytes(directory / "config", config)) return {};
			std::istringstream lines(config);
			std::string section, rules;
			bool enabled = false;
			for (std::string line; std::getline(lines, line);)
			{
				if (!line.empty() && line.back() == '\r') line.pop_back();
				const std::string trimmed = Trim(line);
				if (trimmed.empty() || trimmed.front() == '#' || trimmed.front() == ';') continue;
				if (trimmed.front() == '[') { section = trimmed; continue; }
				if (section == "[auto-props]") rules += trimmed + "\n";
				else if (section == "[miscellany]" && trimmed.find('=') != std::string::npos)
				{
					std::string key = Trim(trimmed.substr(0, trimmed.find('=')));
					std::string value = Trim(trimmed.substr(trimmed.find('=') + 1));
					std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
					std::transform(value.begin(), value.end(), value.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
					if (key == "enable-auto-props") enabled = value == "yes" || value == "true" || value == "on" || value == "1";
				}
			}
			return enabled ? rules : std::string{};
		}

		std::mutex g_busy_mutex;
		std::set<std::string> g_busy_mirrors;

		/// One mirror operation at a time per mirror: across this app's threads, and across UAM instances through an OS
		/// lock on `<mirror>/lock`, which the system releases if the process ends.
		class MirrorLock
		{
		  public:
			MirrorLock(std::string key, const fs::path& lock_file) : m_key(std::move(key))
			{
				{
					std::lock_guard lock(g_busy_mutex);
					if (!g_busy_mirrors.insert(m_key).second) return;
				}
				std::error_code error;
				fs::create_directories(lock_file.parent_path(), error);
				m_file = std::make_unique<uam::platform::ExclusiveFileLock>(lock_file);
				m_held = m_file->Held();
				if (!m_held) Release();
			}
			~MirrorLock()
			{
				if (m_held) Release();
			}
			MirrorLock(const MirrorLock&) = delete;
			MirrorLock& operator=(const MirrorLock&) = delete;
			bool Held() const { return m_held; }

		  private:
			void Release()
			{
				m_file.reset();
				std::lock_guard lock(g_busy_mutex);
				g_busy_mirrors.erase(m_key);
			}

			std::string m_key;
			bool m_held = false;
			std::unique_ptr<uam::platform::ExclusiveFileLock> m_file;
		};

		struct Checkout
		{
			std::string url, root_url, uuid, svn_path;
			long long revision = 0;
		};

		struct RevisionMapEntry
		{
			long long revision = 0;
			std::string path, commit, published_from;
		};

		/// Removes the lock files a Git process left in the mirror when it was killed or lost its power: Git refuses every
		/// later step that needs one, however often it is retried. A lock is only taken away when no running process names
		/// this mirror, so one still in use stays.
		void RemoveStaleGitLocks(const fs::path& home)
		{
			std::vector<fs::path> locks;
			const auto collect = [&locks](auto files)
			{
				std::error_code error;
				for (const decltype(files) end{}; files != end; files.increment(error))
				{
					if (error) return;
					std::error_code status_error;
					if (files->path().extension() == ".lock" && fs::is_regular_file(files->symlink_status(status_error))) locks.push_back(files->path());
				}
			};
			std::error_code error;
			collect(fs::directory_iterator(home, error));
			collect(fs::directory_iterator(home / "mirror.git", error));
			collect(fs::recursive_directory_iterator(home / "mirror.git" / "refs", error));
			if (locks.empty() || uam::platform::RunningCommandLineContains(uam::paths::Utf8PathString(home.filename()) + "/mirror.git")) return;
			for (const auto& lock : locks) fs::remove(lock, error);
		}

		/// The part of `path` up to and including the first name Git refuses to hold at any depth because its own files use
		/// it, or empty: `.git` in any case or with characters macOS ignores in names, and its Windows forms (`git~1`, dots,
		/// spaces or a `:` stream after either, or behind a backslash). Git applies the Windows forms on every system. With
		/// `link`, the names Git refuses for a symbolic link only: `.gitmodules` in the same forms.
		std::string GitOwnPath(const std::string& path, bool link = false)
		{
			for (std::size_t start = 0; start < path.size();)
			{
				const std::size_t end = std::min(path.find('/', start), path.size());
				std::string name;
				for (std::size_t index = start; index < end; ++index)
				{
					const std::string_view ignored = std::string_view(path).substr(index, 3);
					const auto third = ignored.size() == 3 ? static_cast<unsigned char>(ignored[2]) : 0;
					if (ignored == "\xEF\xBB\xBF" || (ignored.starts_with("\xE2\x80") && ((third >= 0x8C && third <= 0x8F) || (third >= 0xAA && third <= 0xAE))) ||
					    (ignored.starts_with("\xE2\x81") && third >= 0xAA && third <= 0xAF))
						index += 2;
					else name += path[index] >= 'A' && path[index] <= 'Z' ? static_cast<char>(path[index] - 'A' + 'a') : path[index];
				}
				for (std::size_t part = 0; part <= name.size();)
				{
					const std::size_t part_end = std::min(name.find('\\', part), name.size());
					std::string item = name.substr(part, part_end - part);
					item = item.substr(0, item.find(':'));
					while (item.ends_with('.') || item.ends_with(' ')) item.pop_back();
					if (link ? item == ".gitmodules" || item.starts_with("gitmod~") || item.starts_with("gi7eba~") : item == ".git" || item == "git~1") return path.substr(0, end);
					part = part_end + 1;
				}
				start = end + 1;
			}
			return {};
		}

		std::string LeftOutWarning(const std::vector<SvnGitMirrorLeftOut>& left_out)
		{
			constexpr std::size_t kNamed = 10;
			if (left_out.empty()) return {};
			const bool one = left_out.size() == 1;
			std::string text = "Left out of the Git mirror: ";
			for (std::size_t index = 0; index < std::min(left_out.size(), kNamed); ++index)
				text += (index == 0 ? "" : ", ") + left_out[index].path + " (SVN r" + std::to_string(left_out[index].revision) + ")";
			if (left_out.size() > kNamed) text += " and " + std::to_string(left_out.size() - kNamed) + " more";
			text += std::string(". Git keeps ") + (one ? "that name" : "those names") + " for its own files, so " + (one ? "it stays" : "they stay") + " in SVN only.";
			// Only a folder with its own `.git` could follow either system.
			if (std::none_of(left_out.begin(), left_out.end(), [](const SvnGitMirrorLeftOut& item) { return !GitOwnPath(item.path).empty(); })) return text;
			return text + " With both Git's and SVN's own files there, UAM cannot tell which of the two " + (one ? "that folder" : "those folders") + " should follow, so it keeps following SVN.";
		}

		/// svn's errors for a working copy an interrupted svn left locked or unfinished; `svn cleanup` clears them.
		bool NeedsCleanup(const std::string& error)
		{
			return error.find("E155004") != std::string::npos || error.find("E155037") != std::string::npos || error.find("E155032") != std::string::npos || error.find("E200033") != std::string::npos;
		}

		class Mirror
		{
		  public:
			Mirror(const SvnGitMirrorScope& scope, const SvnGitMirrorRunner& run) : m_scope(scope), m_run([&run](SvnGitMirrorCommand command, std::string& output)
			{
				// The mirror asks this about SVN's rules, which tell upper and lower case apart on every disk.
				if (command.git && std::ranges::find(command.args, "check-ignore") != command.args.end()) command.args.insert(command.args.begin(), {"-c", "core.ignorecase=false"});
				return run(command, output);
			}) {}

			Checkout Identify()
			{
				std::string xml;
				if (!Svn(m_scope.checkout, {"info", "--xml", "--", Peg(PathArgument(m_scope.checkout))}, xml))
					throw MirrorError{"The workspace folder is not an SVN working copy UAM can read."};
				const auto entries = XmlElements(xml, "entry");
				if (entries.empty()) throw MirrorError{"The workspace folder is not an SVN working copy UAM can read."};
				Checkout checkout;
				checkout.url = XmlChildText(entries.front().body, "url");
				checkout.root_url = XmlChildText(entries.front().body, "root");
				checkout.uuid = XmlChildText(entries.front().body, "uuid");
				const std::string relative = XmlChildText(entries.front().body, "relative-url");
				if (!ParseRevision(XmlAttribute(entries.front().tag, "revision"), checkout.revision) || checkout.root_url.empty() || checkout.uuid.empty() || !relative.starts_with("^/"))
					throw MirrorError{"The workspace folder is not an SVN working copy UAM can read."};
				checkout.svn_path = PercentDecode(relative.substr(2));
				while (checkout.svn_path.ends_with('/')) checkout.svn_path.pop_back();
				if (m_scope.svn_path) checkout.svn_path = *m_scope.svn_path;
				return checkout;
			}

			/// Points at the mirror of the checkout's repository without changing anything in it, for reads.
			void Locate(const Checkout& checkout)
			{
				m_checkout = checkout;
				Locate(SvnGitMirrorDirectory(m_scope.data_root, checkout.root_url, checkout.uuid) / "mirror.git");
			}
			void Locate(const fs::path& mirror_git)
			{
				m_home = mirror_git.parent_path();
				m_git_dir = mirror_git;
			}

			/// Binds the mirror for the checkout's repository, creating the bare repository on first use. The settings that
			/// keep Git from rewriting content are applied every time, in case something changed them.
			void Bind(const Checkout& checkout)
			{
				Locate(checkout);
				RemoveStaleGitLocks(m_home);
				std::error_code error;
				if (!fs::exists(m_git_dir / "HEAD", error))
				{
					fs::create_directories(m_home, error);
					std::string output;
					if (error || !Git(m_home, {"init", "-q", "--bare", PathArgument(m_git_dir)}, output))
						throw MirrorError{"UAM could not create the Git mirror of this SVN repository."};
				}
				GitOrThrow({"config", "core.autocrlf", "false"});
				GitOrThrow({"config", "core.symlinks", "true"});
				// Chat repositories borrow the mirror's objects (a shared clone), so Git must never prune them here.
				GitOrThrow({"config", "gc.auto", "0"});
				WriteExactAttributes(m_git_dir);
				if (!fs::exists(StatePath(), error)) ReplaceFile(StatePath(), Json{{"paths", Json::object()}}.dump(1));
				// Git reads this file for every path of the mirror, while SVN's ignore rules belong to one path (ExcludeFile).
				const fs::path shared = m_git_dir / "info" / "exclude";
				if (std::string text; ReadFileBytes(shared, text) && !text.empty()) ReplaceFile(shared, {});
			}

			// ----- Paths of the mirror.

			fs::path StatePath() const { return m_home / kStateFile; }
			fs::path RevisionMapPath() const { return m_home / kRevisionMapFile; }
			fs::path JournalPath() const { return m_home / kPublishJournalFile; }
			fs::path Bridge(const std::string& svn_path) const { return m_home / "bridges" / HashName(svn_path); }
			fs::path Index(const std::string& svn_path) const { return m_home / ("index-" + HashName(svn_path)); }
			/// Present while the bridge is being moved between revisions; a later operation that finds it restages in full.
			fs::path MovingMarker(const std::string& svn_path) const { return m_home / ("moving-" + HashName(svn_path)); }
			/// SVN's ignore rules for one path, as Git exclude lines.
			static fs::path ExcludeFile(const fs::path& home, const std::string& svn_path) { return home / ("exclude-" + HashName(svn_path)); }
			/// The upstream ref of a path: its plain name, or the one apart when the mirror already has a path above or below it.
			/// A path keeps the ref it has, so what chats noted of it stays true.
			std::string Ref(const std::string& svn_path)
			{
				if (const auto found = m_upstream_refs.find(svn_path); found != m_upstream_refs.end()) return found->second;
				const std::string plain = SvnPathToGitRef(kUpstreamPrefix, svn_path), apart = SvnPathToGitRef(kUpstreamPrefix, svn_path, true);
				const auto refs = SplitWhitespace(GitOrThrow({"for-each-ref", "--format=%(refname)", std::string(kUpstreamPrefix)}));
				const bool free = std::none_of(refs.begin(), refs.end(), [&](const std::string& ref) { return ref == apart || ref.starts_with(plain + "/") || plain.starts_with(ref + "/"); });
				return m_upstream_refs.emplace(svn_path, free ? plain : apart).first->second;
			}
			std::string Url(const std::string& svn_path) const
			{
				std::string url = NormalizedRootUrl(m_checkout.root_url);
				if (!svn_path.empty()) url += "/" + PercentEncode(svn_path, true);
				return url;
			}

			// ----- Commands.

			static std::string PathArgument(const fs::path& path) { return uam::paths::Utf8PathString(path); }
			/// A trailing @ stops SVN reading an @ in a name as a peg revision.
			static std::string Peg(const std::string& path) { return path + "@"; }

			/// `changes_repository`: a commit or copy, which is never stopped once started (a stop midway would leave an
			/// unconfirmed revision); a stop that comes first means it never starts.
			bool Svn(const fs::path& directory, std::vector<std::string> args, std::string& output, bool long_running = false, bool changes_repository = false)
			{
				std::vector<std::string> argv{args.front(), "--non-interactive"};
				if (!m_scope.svn_config.empty())
				{
					argv.push_back("--config-dir");
					argv.push_back(PathArgument(m_scope.svn_config));
				}
				argv.insert(argv.end(), args.begin() + 1, args.end());
				// A commit or copy runs to its end: no time limit, no inactivity stop and no caller stop.
				if (changes_repository)
				{
					if (m_scope.stop.stop_requested()) throw StoppedError();
					return m_run(SvnGitMirrorCommand{false, directory, std::move(argv), {}, true, 0, {}}, output);
				}
				ThrowIfStopped();
				const bool ok = m_run(SvnGitMirrorCommand{false, directory, std::move(argv), {}, long_running, long_running ? m_scope.inactivity_timeout_ms : 0, StopToken()}, output);
				if (!ok) ThrowIfStopped();
				return ok;
			}

			/// Also checked after a command fails: one the stop ended says nothing about the mirror or SVN.
			void ThrowIfStopped() const
			{
				if (!m_finishing_step && m_scope.stop.stop_requested()) throw StoppedError();
			}

			std::stop_token StopToken() const { return m_finishing_step ? std::stop_token{} : m_scope.stop; }

			/// While one exists, a stop waits: undoing a step that wrote nothing, or an SVN commit and the record of it, is
			/// finished first, so a stop never leaves a revision unrecorded. No further commit to SVN starts meanwhile.
			struct FinishStep
			{
				explicit FinishStep(Mirror& owner) : mirror(owner) { mirror.m_finishing_step = true; }
				~FinishStep() { mirror.m_finishing_step = false; }
				FinishStep(const FinishStep&) = delete;
				FinishStep& operator=(const FinishStep&) = delete;
				Mirror& mirror;
			};

			/// `svn propget` fails with W200017 when no path has the property (svn 1.15 also with -R): that means no values.
			std::string Propget(const fs::path& directory, std::vector<std::string> args)
			{
				std::string output;
				if (Svn(directory, args, output)) return output;
				if (output.find("W200017") != std::string::npos) return {};
				return SvnOrThrow(directory, std::move(args));
			}

			/// In a bridge, a checkout an interrupted svn left locked or unfinished is cleaned up and the command retried once.
			std::string SvnOrThrow(const fs::path& directory, std::vector<std::string> args, bool long_running = false)
			{
				std::string output;
				if (Svn(directory, args, output, long_running)) return output;
				std::string ignored;
				ThrowIfStopped();
				if (directory.parent_path() == m_home / "bridges" && NeedsCleanup(output) && Svn(directory, {"cleanup", "--", "."}, ignored, true) && Svn(directory, args, output, long_running)) return output;
				ThrowIfStopped();
				throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", Detail("svn", args.front(), output)};
			}

			/// Every commit is read exactly as it will be published (`HEAD/none` is a path that cannot exist).
			bool Git(const fs::path& directory, std::vector<std::string> args, std::string& output, std::vector<std::pair<std::string, std::string>> environment = {})
			{
				std::vector<std::string> argv{"--literal-pathspecs", "--no-replace-objects"};
				argv.insert(argv.end(), args.begin(), args.end());
				environment.emplace_back("GIT_GRAFT_FILE", PathArgument(m_git_dir / "HEAD" / "none"));
				ThrowIfStopped();
				const bool ok = m_run(SvnGitMirrorCommand{true, directory, std::move(argv), std::move(environment), false, 0, StopToken()}, output);
				if (!ok) ThrowIfStopped();
				return ok;
			}

			/// Git against the bare mirror only (refs, objects, configuration).
			std::string GitOrThrow(std::vector<std::string> args, std::vector<std::pair<std::string, std::string>> environment = {})
			{
				std::string output;
				args.insert(args.begin(), "--git-dir=" + PathArgument(m_git_dir));
				const std::string step = args.size() > 1 ? args[1] : std::string{};
				if (!Git(m_home, std::move(args), output, std::move(environment))) throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason.", Detail("git", step, output)};
				return output;
			}

			/// Git with the bridge as work tree and the bridge's own index.
			std::string BridgeGit(const std::string& svn_path, std::vector<std::string> args)
			{
				std::string output;
				const std::string step = args.empty() ? std::string{} : args.front();
				args.insert(args.begin(), {"--git-dir=" + PathArgument(m_git_dir), "--work-tree=" + PathArgument(Bridge(svn_path))});
				if (!Git(Bridge(svn_path), std::move(args), output, {{"GIT_INDEX_FILE", PathArgument(Index(svn_path))}}))
					throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason.", Detail("git", step, output)};
				return output;
			}

			/// Brings the chat branch's commits into the mirror, as `ref` when given. What UAM shows, checks and publishes is
			/// then read from the mirror alone.
			void FetchChatBranch(const fs::path& repository, const std::string& branch, const std::string& ref = {})
			{
				GitOrThrow({"fetch", "-q", "--no-tags", "--no-write-fetch-head", "--", PathArgument(repository), ref.empty() ? "refs/heads/" + branch : "+refs/heads/" + branch + ":" + ref});
			}

			std::optional<std::string> Tip(const std::string& ref)
			{
				std::string output;
				if (!Git(m_home, {"--git-dir=" + PathArgument(m_git_dir), "rev-parse", "--verify", "-q", ref + "^{commit}"}, output)) return std::nullopt;
				const std::string commit = Trim(output);
				return commit.empty() ? std::nullopt : std::optional(commit);
			}

			// ----- Records.

			/// The state file, rebuilt from the revision map (the authority) when it cannot be read.
			Json State()
			{
				std::string text;
				Json state = ReadFileBytes(StatePath(), text) ? Json::parse(text, nullptr, false) : Json();
				if (!state.is_discarded() && state.is_object() && state.contains("paths") && state["paths"].is_object()) return state;
				state = Json{{"paths", Json::object()}};
				for (const auto& entry : RevisionMap())
				{
					Json& path = state["paths"][entry.path];
					if (!path.is_object() || path.value("last_rev", -1LL) < entry.revision) path["last_rev"] = entry.revision;
				}
				SaveState(state);
				return state;
			}

			void SaveState(const Json& state) { ReplaceFile(StatePath(), state.dump(1)); }

			long long LastRevision(const std::string& svn_path)
			{
				const Json state = State();
				const auto found = state["paths"].find(svn_path);
				return found == state["paths"].end() ? -1 : found->value("last_rev", -1LL);
			}

			void SetPathState(const std::string& svn_path, const std::string& key, const Json& value)
			{
				Json state = State();
				state["paths"][svn_path][key] = value;
				SaveState(state);
			}

			void SetLastRevision(const std::string& svn_path, long long revision) { SetPathState(svn_path, "last_rev", revision); }

			std::vector<RevisionMapEntry> RevisionMap()
			{
				std::vector<RevisionMapEntry> entries;
				std::string text;
				if (!ReadFileBytes(RevisionMapPath(), text)) return entries;
				std::istringstream lines(text);
				for (std::string line; std::getline(lines, line);)
				{
					if (Trim(line).empty()) continue;
					const Json value = Json::parse(line, nullptr, false);
					// Only a stop mid-append leaves a partial line; that line moved no ref, so it is skipped.
					if (value.is_discarded() || !value.is_object()) continue;
					RevisionMapEntry entry;
					entry.revision = value.value("rev", 0LL);
					entry.path = value.value("path", std::string{});
					entry.commit = value.value("commit", std::string{});
					if (value.contains("published_from") && value["published_from"].is_string()) entry.published_from = value["published_from"].get<std::string>();
					entries.push_back(std::move(entry));
				}
				return entries;
			}

			std::vector<RevisionMapEntry> PathEntries(const std::string& svn_path)
			{
				std::vector<RevisionMapEntry> entries;
				for (auto& entry : RevisionMap())
					if (entry.path == svn_path) entries.push_back(std::move(entry));
				return entries;
			}

			void MapRevision(long long revision, const std::string& svn_path, const std::string& commit, const std::string& published_from)
			{
				Json line{{"rev", revision}, {"path", svn_path}, {"commit", commit}, {"published_from", published_from.empty() ? Json(nullptr) : Json(published_from)}};
				AppendSyncedLine(RevisionMapPath(), line.dump());
			}

			/// The revision map is the authority. A ref one step behind its last entry, or missing when the path has only its
			/// first entry, is the trace of a stop between the map line and the ref and is moved forward; anything else means
			/// something outside UAM moved the ref, and nothing is pulled or published.
			void Reconcile(const std::string& svn_path)
			{
				const auto entries = PathEntries(svn_path);
				if (entries.empty()) return;
				const std::string ref = Ref(svn_path);
				const auto tip = Tip(ref);
				const RevisionMapEntry& last = entries.back();
				if (tip != last.commit)
				{
					std::string parent;
					std::string output;
					if (Git(m_home, {"--git-dir=" + PathArgument(m_git_dir), "rev-parse", "-q", "--verify", last.commit + "^"}, output)) parent = Trim(output);
					const std::string previous = entries.size() > 1 ? entries[entries.size() - 2].commit : std::string{};
					if (tip && !previous.empty() && *tip == previous && parent == previous) GitOrThrow({"update-ref", ref, last.commit, *tip});
					else if (!tip && entries.size() == 1) GitOrThrow({"update-ref", ref, last.commit, ""});
					else throw MirrorError{"The mirror of " + DisplayPath(svn_path) + " was changed outside UAM, so nothing was pulled or published."};
				}
				if (LastRevision(svn_path) < last.revision) SetLastRevision(svn_path, last.revision);
			}

			static std::string DisplayPath(const std::string& svn_path) { return svn_path.empty() ? "the repository root" : svn_path; }

			// ----- Staging SVN's exact versioned content.

			std::string BridgeRelative(const std::string& svn_path, const std::string& name) { return SvnNameBelow(Bridge(svn_path), name); }

			/// Every versioned file under `folder` ("." for all), from SVN's own record rather than ignore rules: a committed
			/// file matching an ignore pattern is included and unversioned or ignored files are not.
			std::vector<std::string> VersionedFiles(const std::string& svn_path, const std::string& folder = ".")
			{
				// "." needs no peg; a folder name might contain '@'.
				const std::string xml = SvnOrThrow(Bridge(svn_path), {"info", "-R", "--xml", "--", folder == "." ? folder : Peg(folder)});
				std::vector<std::string> files;
				for (const auto& entry : XmlElements(xml, "entry"))
				{
					if (XmlAttribute(entry.tag, "kind") != "file" || XmlChildText(entry.body, "schedule") == "delete") continue;
					files.push_back(BridgeRelative(svn_path, XmlAttribute(entry.tag, "path")));
				}
				std::sort(files.begin(), files.end());
				return files;
			}

			/// Paths below the bridge carrying `property`, with its value: the whole tree (`propget` lists only the paths
			/// that have it), or just `targets`.
			std::map<std::string, std::string> Properties(const std::string& svn_path, const std::string& property, const std::vector<std::string>* targets = nullptr)
			{
				std::map<std::string, std::string> values;
				const auto read = [&](std::vector<std::string> args)
				{
					const std::string xml = SvnOrThrow(Bridge(svn_path), std::move(args));
					for (const auto& target : XmlElements(xml, "target"))
						for (const auto& found : XmlElements(target.body, "property"))
							if (XmlAttribute(found.tag, "name") == property) values[BridgeRelative(svn_path, XmlAttribute(target.tag, "path"))] = XmlText(found.body);
				};
				if (targets == nullptr)
				{
					const std::string xml = Propget(Bridge(svn_path), {"propget", "-R", "--xml", property, "--", "."});
					for (const auto& target : XmlElements(xml, "target"))
						for (const auto& found : XmlElements(target.body, "property"))
							if (XmlAttribute(found.tag, "name") == property) values[BridgeRelative(svn_path, XmlAttribute(target.tag, "path"))] = XmlText(found.body);
					return values;
				}
				for (std::size_t first = 0; first < targets->size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"proplist", "-v", "--xml", "--"};
					for (std::size_t index = first; index < std::min(targets->size(), first + kArgumentChunk); ++index) args.push_back(Peg((*targets)[index]));
					read(std::move(args));
				}
				return values;
			}

			/// svn:keywords files as the repository stores them (`$Id$`), so Git does not see them change on every revision.
			/// Contracted locally in one pass and checked against SVN's checksum of the stored text; only a file that does
			/// not match (an unknown or custom keyword, or literal keyword-like text) is fetched with `svn cat`. Returns the
			/// keyword files, which now hold exactly the stored text even where svn, contracting it, calls them modified.
			void ContractKeywords(const std::string& svn_path, const std::vector<std::string>* files = nullptr)
			{
				std::vector<std::string> paths;
				std::set<std::string> unknown;
				for (const auto& [path, keywords] : Properties(svn_path, "svn:keywords", files))
				{
					if (Trim(keywords).empty()) continue;
					const fs::path file = Bridge(svn_path) / uam::paths::PathFromUtf8(path);
					std::error_code error;
					if (!fs::is_regular_file(fs::symlink_status(file, error))) continue;
					std::string text, original;
					if (!ReadFileBytes(file, text)) throw MirrorError{NotStaged(path)};
					original = text;
					paths.push_back(path);
					if (!ContractKeywordText(text, keywords)) unknown.insert(path);
					else if (text != original && !RewriteCheckedOutFile(file, text)) throw MirrorError{NotStaged(path)};
				}
				// SVN's checksum of each file's stored text decides, read from XML (UTF-8 on every platform). It also catches
				// a file whose committed text already held keyword-like text before svn:keywords was set, which a working-copy
				// `svn cat -r BASE` would contract too; such a file is read from the repository at its revision instead.
				for (std::size_t first = 0; first < paths.size(); first += kArgumentChunk)
				{
					const std::size_t last = std::min(paths.size(), first + kArgumentChunk);
					std::vector<std::string> args{"info", "--xml", "--"};
					for (std::size_t index = first; index < last; ++index) args.push_back(Peg(paths[index]));
					std::map<std::string, std::pair<std::string, std::string>> recorded;
					const std::string xml = SvnOrThrow(Bridge(svn_path), std::move(args));
					for (const auto& entry : XmlElements(xml, "entry"))
					{
						// The name as asked, whether svn echoes the trailing peg '@' or not.
						std::string key = BridgeRelative(svn_path, XmlAttribute(entry.tag, "path"));
						if (key.ends_with('@') && !recorded.contains(key)) key.pop_back();
						recorded[key] = {XmlChildText(entry.body, "checksum"), XmlAttribute(entry.tag, "revision")};
					}
					for (std::size_t index = first; index < last; ++index)
					{
						const std::string& path = paths[index];
						const fs::path file = Bridge(svn_path) / uam::paths::PathFromUtf8(path);
						// Without SVN's record of the file (no entry, revision or checksum), the stored text is read instead.
						const auto found = recorded.find(path);
						const bool known = found != recorded.end() && !found->second.second.empty();
						std::string text;
						if (known && !unknown.contains(path) && ReadFileBytes(file, text) && Sha1Hex(text) == found->second.first) continue;
						const std::string revision = known ? found->second.second : std::to_string(BridgeRevision(svn_path));
						const std::string stored = SvnOrThrow(m_home, {"cat", "--ignore-keywords", "--", Peg(Url(svn_path.empty() ? path : svn_path + "/" + path)) + revision});
						if (!RewriteCheckedOutFile(file, stored)) throw MirrorError{NotStaged(path)};
					}
				}
			}

			static std::string NotStaged(const std::string& path) { return "UAM could not stage " + path + " in the SVN mirror."; }

			/// Stages the files' bytes exactly as they are on disk: no attributes, line-ending conversion or filters, which a
			/// committed `.gitattributes` would otherwise apply. `executable` holds the files with svn:executable: the disk
			/// cannot tell everywhere, as on Windows, where every file reads as executable.
			void AddToIndex(const std::string& svn_path, const std::vector<std::string>& files, const std::map<std::string, std::string>& executable)
			{
				const fs::path bridge = Bridge(svn_path);
				for (std::size_t first = 0; first < files.size(); first += kArgumentChunk)
				{
					const std::size_t last = std::min(files.size(), first + kArgumentChunk);
					std::vector<std::string> modes, hashes, batch;
					const std::vector<std::string> command{"hash-object", "-w", "--no-filters", "--"};
					const auto flush = [&]()
					{
						if (batch.empty()) return;
						std::vector<std::string> args = command;
						args.insert(args.end(), batch.begin(), batch.end());
						for (auto& hash : SplitWhitespace(BridgeGit(svn_path, std::move(args)))) hashes.push_back(std::move(hash));
						batch.clear();
					};
					for (std::size_t index = first; index < last; ++index)
					{
						const fs::path file = bridge / uam::paths::PathFromUtf8(files[index]);
						std::error_code error;
						const auto status = fs::symlink_status(file, error);
						if (fs::is_symlink(status))
						{
							// A link's blob is its target text, as Git stores links; its stand-in file is hashed at once.
							flush();
							const fs::path target_file = m_home / "link-target.txt";
							if (!WriteFileBytes(target_file, PathArgument(fs::read_symlink(file, error)))) throw MirrorError{NotStaged(files[index])};
							modes.push_back("120000");
							batch.push_back(PathArgument(target_file));
							flush();
							continue;
						}
						modes.push_back(executable.contains(files[index]) ? "100755" : "100644");
						batch.push_back(files[index]);
					}
					flush();
					if (hashes.size() != modes.size()) throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason."};
					std::vector<std::string> args{"update-index", "--add"};
					for (std::size_t index = 0; index < modes.size(); ++index)
					{
						args.push_back("--cacheinfo");
						args.push_back(modes[index] + "," + hashes[index] + "," + files[first + index]);
					}
					BridgeGit(svn_path, std::move(args));
				}
			}

			void RemoveFromIndex(const std::string& svn_path, const std::vector<std::string>& paths)
			{
				for (std::size_t first = 0; first < paths.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"rm", "--cached", "-r", "-q", "--ignore-unmatch", "--"};
					args.insert(args.end(), paths.begin() + static_cast<std::ptrdiff_t>(first), paths.begin() + static_cast<std::ptrdiff_t>(std::min(paths.size(), first + kArgumentChunk)));
					BridgeGit(svn_path, std::move(args));
				}
			}

			static std::map<std::string, long long> LeftOutPaths(const Json& state, const std::string& svn_path)
			{
				std::map<std::string, long long> paths;
				const auto found = state["paths"].find(svn_path);
				if (found == state["paths"].end() || !found->is_object() || !found->contains("left_out") || !(*found)["left_out"].is_object()) return paths;
				for (const auto& [path, revision] : (*found)["left_out"].items())
					if (revision.is_number_integer()) paths[path] = revision.get<long long>();
				return paths;
			}

			/// The mirror's record of paths left out that no result has named yet, repository-relative: a step that fails, or a
			/// publish, may meet one first, and the next Pull still has to say so.
			static constexpr const char* kUntoldLeftOut = "left_out_untold";

			/// Takes what Git cannot hold out of `files`, the files being staged at `revision`, and records it: Git would
			/// otherwise refuse the whole step, however often it is retried. A link named `.gitmodules` is one of those too,
			/// though a file of that name is not. `removed` are paths SVN no longer has; without
			/// it `files` is the whole path. A start commit, which is no step of the path's own history, records nothing.
			void LeaveOutGitPaths(const std::string& svn_path, std::vector<std::string>& files, long long revision, const std::vector<std::string>* removed, bool record = true)
			{
				const auto known = LeftOutPaths(State(), svn_path);
				std::map<std::string, long long> paths = removed == nullptr ? std::map<std::string, long long>{} : known;
				if (removed != nullptr)
					for (const auto& gone : *removed)
						std::erase_if(paths, [&](const auto& entry) { return entry.first == gone || entry.first.starts_with(gone + "/"); });
				const std::size_t told = m_left_out.size();
				std::erase_if(files, [&](const std::string& file)
				{
					std::string own = GitOwnPath(file);
					std::error_code error;
					if (own.empty() && !GitOwnPath(file, true).empty() && fs::is_symlink(fs::symlink_status(Bridge(svn_path) / uam::paths::PathFromUtf8(file), error))) own = file;
					if (own.empty()) return false;
					const auto before = known.find(own);
					if (paths.emplace(own, before == known.end() ? revision : before->second).second && before == known.end())
						m_left_out[svn_path.empty() ? own : svn_path + "/" + own] = revision;
					return true;
				});
				if (!record || paths == known) return;
				Json state = State();
				if (m_left_out.size() != told)
					for (const auto& [path, first] : m_left_out) state[kUntoldLeftOut][path] = first;
				state["paths"][svn_path]["left_out"] = paths;
				SaveState(state);
			}

			/// The index holds exactly SVN's versioned files of the bridge, which is at `revision`; returns the tree.
			std::string StageWholeTree(const std::string& svn_path, long long revision, bool record = true)
			{
				ContractKeywords(svn_path);
				BridgeGit(svn_path, {"read-tree", "--empty"});
				std::vector<std::string> files = VersionedFiles(svn_path);
				LeaveOutGitPaths(svn_path, files, revision, nullptr, record);
				AddToIndex(svn_path, files, Properties(svn_path, "svn:executable"));
				return Trim(BridgeGit(svn_path, {"write-tree"}));
			}

			/// SVN never ignores a versioned folder, whatever its name, while Git leaves out everything new below a folder its
			/// rules match. One exception line for each folder of the upstream tree that holds a file `excludes` matches,
			/// parents first; for a folder that was not ignored itself the line changes nothing.
			std::vector<std::string> VersionedFolderExceptions(const std::string& svn_path, const fs::path& excludes)
			{
				BridgeGit(svn_path, {"read-tree", Ref(svn_path)});
				std::istringstream files(BridgeGit(svn_path, {"ls-files", "-z", "-c", "-i", "--exclude-from=" + PathArgument(excludes)}));
				std::set<std::string> folders;
				for (std::string file; std::getline(files, file, '\0');)
					for (std::size_t end = file.find('/'); end != std::string::npos; end = file.find('/', end + 1)) folders.insert(file.substr(0, end));
				std::vector<std::string> lines;
				for (const auto& folder : folders) lines.push_back("!/" + GlobEscape(folder) + "/");
				return lines;
			}

			/// svn:ignore, svn:global-ignores (own and inherited) and the client's list as the path's exclude file, which the
			/// path's chats copy and which is never published. Also records whether the path has externals. SVN's properties
			/// hold one pattern per line, spaces included.
			void WriteExcludes(const std::string& svn_path)
			{
				std::vector<std::string> lines{"# Written by UAM from SVN's ignore rules; change them in SVN, not here.", ".svn/"};
				for (auto& line : SvnIgnoreRulesAsGitExcludes(Bridge(svn_path), m_scope.svn_config, [&](std::vector<std::string> args) { return Propget(Bridge(svn_path), std::move(args)); }))
					lines.push_back(std::move(line));
				std::string text;
				for (const auto& line : lines) text += line + "\n";
				// Git reads the rules from a file of their own, so the path's file is only ever replaced by the finished list.
				const fs::path rules = m_home / "exclude.rules";
				if (!WriteFileBytes(rules, text)) throw MirrorError{"UAM could not write the SVN mirror's records."};
				for (const auto& line : VersionedFolderExceptions(svn_path, rules)) text += line + "\n";
				ReplaceFile(ExcludeFile(m_home, svn_path), text);
				SetPathState(svn_path, "externals", !Properties(svn_path, "svn:externals").empty());
				SetPathState(svn_path, "rules_current", true);
			}

			/// Writes the rules unless they already match the last revision recorded: a stop can come between the two.
			void EnsureExcludes(const std::string& svn_path)
			{
				const Json state = State();
				const auto found = state["paths"].find(svn_path);
				std::error_code error;
				if (found == state["paths"].end() || !found->value("rules_current", false) || !fs::exists(ExcludeFile(m_home, svn_path), error)) WriteExcludes(svn_path);
			}

			// ----- Revisions.

			struct RevisionInfo
			{
				std::string author, date, message;
				std::map<std::string, std::string> properties;
			};

			/// A revision's own record, asked through the mirrored path: the person may not be allowed to read the repository
			/// root, and `svn log` of the path is empty for a revision that did not change it. SVN leaves out what the person may
			/// not see, such as the message of a revision that also changed a folder they cannot read.
			RevisionInfo ReadRevision(const std::string& svn_path, long long revision)
			{
				const std::string xml = SvnOrThrow(m_home, {"proplist", "--revprop", "-v", "--xml", "-r", std::to_string(revision), "--", Url(svn_path)});
				RevisionInfo info;
				for (const auto& property : XmlElements(xml, "property")) info.properties[XmlAttribute(property.tag, "name")] = XmlPropertyValue(property);
				const auto value = [&](const std::string& name) { return info.properties.contains(name) ? info.properties[name] : std::string{}; };
				info.author = value("svn:author");
				info.date = value("svn:date");
				info.message = value("svn:log");
				return info;
			}

			/// One Git commit per SVN revision, authored as the SVN user at the revision's date, with the SVN message and
			/// trailers naming the revision and path.
			std::string CommitRevision(const std::string& svn_path, long long revision, const std::string& tree, const std::optional<std::string>& parent)
			{
				return CommitRevision(svn_path, revision, tree, parent, ReadRevision(svn_path, revision));
			}

			std::string CommitRevision(const std::string& svn_path, long long revision, const std::string& tree, const std::optional<std::string>& parent, const RevisionInfo& info)
			{
				std::string message = info.message;
				while (message.ends_with('\n') || message.ends_with('\r')) message.pop_back();
				message += "\n\nUAM-SVN-Revision: " + std::to_string(revision) + "\nUAM-SVN-Path: " + svn_path + "\n";
				const fs::path message_file = m_home / "commit-message.txt";
				if (!WriteFileBytes(message_file, message)) throw MirrorError{"UAM could not write the SVN mirror's records."};
				const std::string author = info.author.empty() ? "unknown" : info.author;
				const std::string email = author + "@" + m_checkout.uuid;
				std::vector<std::pair<std::string, std::string>> environment{{"GIT_AUTHOR_NAME", author}, {"GIT_AUTHOR_EMAIL", email}, {"GIT_COMMITTER_NAME", author}, {"GIT_COMMITTER_EMAIL", email}};
				if (!info.date.empty())
				{
					environment.emplace_back("GIT_AUTHOR_DATE", info.date);
					environment.emplace_back("GIT_COMMITTER_DATE", info.date);
				}
				std::vector<std::string> args{"commit-tree", tree, "-F", PathArgument(message_file)};
				if (parent)
				{
					args.push_back("-p");
					args.push_back(*parent);
				}
				return Trim(GitOrThrow(std::move(args), std::move(environment)));
			}

			/// svn's answers for a path that is not there at the revision asked for.
			static bool PathMissing(const std::string& output) { return Contains(output, "W170000") || Contains(output, "E170000") || Contains(output, "E160013"); }

			struct Head
			{
				long long revision = 0;
				/// False when SVN no longer has the path at HEAD.
				bool exists = true;
			};

			/// HEAD, asked through the path: the person may not be allowed to read the repository root.
			Head HeadOf(const std::string& svn_path)
			{
				Head head;
				std::string output;
				if (Svn(m_home, {"info", "--show-item", "revision", "--", Peg(Url(svn_path))}, output))
				{
					if (!ParseRevision(output, head.revision)) throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", "svn info: no head revision"};
					return head;
				}
				if (!PathMissing(output)) throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", Detail("svn", "info", output)};
				// HEAD's own record names its number without needing the path.
				head.exists = false;
				const std::string xml = SvnOrThrow(m_home, {"proplist", "--revprop", "--xml", "-r", "HEAD", "--", Url(svn_path)});
				const auto entries = XmlElements(xml, "revprops");
				if (entries.empty() || !ParseRevision(XmlAttribute(entries.front().tag, "rev"), head.revision)) throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", "svn proplist: no head revision"};
				return head;
			}

			/// The newest revision the path can be read at: HEAD, or for a path deleted since, its last revision after `known`,
			/// one it is known to have been there at. `gone` says which.
			long long NewestRevision(const std::string& svn_path, long long known, bool* gone = nullptr)
			{
				const Head head = HeadOf(svn_path);
				if (gone != nullptr) *gone = !head.exists;
				if (head.exists) return head.revision;
				long long missing = head.revision;
				while (missing - known > 1)
				{
					const long long middle = known + (missing - known) / 2;
					std::string output;
					if (Svn(m_home, {"info", "--show-item", "kind", "--", Peg(Url(svn_path)) + std::to_string(middle)}, output)) known = middle;
					else if (PathMissing(output)) missing = middle;
					else throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", Detail("svn", "info", output)};
				}
				return known;
			}

			/// Revisions in `first..last` that changed the path, oldest first, from the copy that made it when it was deleted
			/// and made again in that range: SVN's log would otherwise go on with the revisions of whatever was copied. With
			/// `follow_copies` it does, which finds a commit made before the path was renamed away and back.
			std::vector<long long> RevisionsOnPath(const std::string& svn_path, long long first, long long last, bool follow_copies = false)
			{
				std::vector<long long> revisions;
				if (first > last) return revisions;
				std::vector<std::string> args{"log", "-q", "--xml", "-r", std::to_string(first) + ":" + std::to_string(last), "--", Peg(Url(svn_path)) + std::to_string(last)};
				if (!follow_copies) args.insert(args.begin() + 1, "--stop-on-copy");
				const std::string xml = SvnOrThrow(m_home, std::move(args));
				for (const auto& entry : XmlElements(xml, "logentry"))
				{
					long long revision = 0;
					if (ParseRevision(XmlAttribute(entry.tag, "revision"), revision)) revisions.push_back(revision);
				}
				return revisions;
			}

			long long BridgeRevision(const std::string& svn_path)
			{
				long long revision = 0;
				ParseRevision(SvnOrThrow(Bridge(svn_path), {"info", "--show-item", "revision", "--", "."}), revision);
				return revision;
			}

			/// Moves the bridge to `revision` with the marker set, so a stop midway is restaged in full by the next operation.
			void MoveBridge(const std::string& svn_path, long long revision)
			{
				if (!WriteSynced(MovingMarker(svn_path), std::to_string(revision), false)) throw MirrorError{"UAM could not write the SVN mirror's records."};
				// The only local differences here are stored texts svn calls modified (ContractKeywords), so SVN's new text wins.
				const std::vector<std::string> update{"update", "--ignore-externals", "--accept", "theirs-full", "-r", std::to_string(revision), "--", "."};
				try
				{
					SvnOrThrow(Bridge(svn_path), update, true);
				}
				catch (const MirrorError& error)
				{
					// SVN deleted or replaced such a file, which svn leaves as a tree conflict: without the difference there is none.
					if (error.stopped || (!Contains(error.detail, "E155027") && !Contains(error.detail, "W195024"))) throw;
					CleanBridge(svn_path);
					SvnOrThrow(Bridge(svn_path), update, true);
					ContractKeywords(svn_path);
				}
			}

			void ClearMoving(const std::string& svn_path)
			{
				std::error_code error;
				fs::remove(MovingMarker(svn_path), error);
			}

			/// After an operation stopped while moving the bridge: clean up, return it to the last mapped revision and
			/// restage its index in full from SVN's record. Returns the revision a correcting commit was made for, if any.
			/// `opening` a mirror for a new chat needs no server, so there that check waits while SVN cannot be reached.
			std::optional<long long> SettleBridge(const std::string& svn_path, bool opening = false)
			{
				std::error_code error;
				const auto entries = PathEntries(svn_path);
				if (entries.empty()) return std::nullopt;
				if (fs::exists(MovingMarker(svn_path), error))
				{
					try
					{
						CleanBridge(svn_path);
						SvnOrThrow(Bridge(svn_path), {"update", "--ignore-externals", "--accept", "postpone", "-r", std::to_string(entries.back().revision), "--", "."}, true);
					}
					catch (const MirrorError& failure)
					{
						if (failure.stopped) throw;
						// Throws while SVN cannot be reached, so the old checkout is only given up when a new one can take its place.
						HeadOf(svn_path);
						CheckOutBridge(svn_path, entries.back().revision);
					}
					StageWholeTree(svn_path, entries.back().revision);
					ClearMoving(svn_path);
				}
				const auto remade = CorrectRemadePath(svn_path, opening);
				const auto modes = CorrectExecutableBits(svn_path);
				return remade ? remade : modes;
			}

			/// Adds a commit that gives the mirror `tree`, SVN's files at its last mapped revision `last`, on top of `parent`.
			void CorrectMirror(const std::string& svn_path, long long last, const std::string& tree, const std::string& parent)
			{
				const std::string commit = CommitRevision(svn_path, last, tree, parent, RevisionInfo{"UAM", {}, "Correct the mirror to SVN's files at r" + std::to_string(last), {}});
				MapRevision(last, svn_path, commit, {});
				GitOrThrow({"update-ref", Ref(svn_path), commit, parent});
			}

			/// Mirrors from before the executable bit came from svn:executable hold every file as executable on Windows, so what
			/// a chat commits there would not match SVN. Checked once per path, from the bridge alone.
			std::optional<long long> CorrectExecutableBits(const std::string& svn_path)
			{
				const auto entries = PathEntries(svn_path);
				const Json state = State();
				if (const auto found = state["paths"].find(svn_path); found != state["paths"].end() && found->value("modes_checked", false)) return std::nullopt;
				// Not while this path's own publish is unsettled: its bridge holds that commit's changes.
				if (const auto journal = ReadJournal(); journal && journal->value("path", std::string{}) == svn_path) return std::nullopt;
				const std::string& parent = entries.back().commit;
				const auto executable = Properties(svn_path, "svn:executable");
				BridgeGit(svn_path, {"read-tree", parent});
				// `<mode> <hash> <stage>\t<path>`
				std::istringstream files(BridgeGit(svn_path, {"ls-files", "-s", "-z"}));
				std::vector<std::string> wrong;
				for (std::string file; std::getline(files, file, '\0');)
				{
					const std::size_t tab = file.find('\t');
					if (tab == std::string::npos || !file.starts_with("100")) continue;
					const std::string path = file.substr(tab + 1), mode = executable.contains(path) ? "100755" : "100644";
					if (!file.starts_with(mode)) wrong.push_back(mode + "," + file.substr(7, file.find(' ', 7) - 7) + "," + path);
				}
				for (std::size_t first = 0; first < wrong.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"update-index"};
					for (std::size_t index = first; index < std::min(wrong.size(), first + kArgumentChunk); ++index) args.insert(args.end(), {"--cacheinfo", wrong[index]});
					BridgeGit(svn_path, std::move(args));
				}
				if (!wrong.empty()) CorrectMirror(svn_path, entries.back().revision, Trim(BridgeGit(svn_path, {"write-tree"})), parent);
				SetPathState(svn_path, "modes_checked", true);
				return wrong.empty() ? std::nullopt : std::optional(entries.back().revision);
			}

			/// Mirrors from before Pull compared a path that was deleted and made again with what the mirror held can still carry
			/// the deleted path's files. Checked once per path: when the path was made again after the mirror started, its last
			/// revision is staged in full, and where SVN's files differ a correcting commit follows. Returns its revision.
			std::optional<long long> CorrectRemadePath(const std::string& svn_path, bool opening)
			{
				const auto entries = PathEntries(svn_path);
				const Json state = State();
				const auto found = state["paths"].find(svn_path);
				if (entries.empty() || (found != state["paths"].end() && found->value("remade_checked", false))) return std::nullopt;
				// Not while this path's own publish is unsettled; another path's has a private checkout of its own.
				if (const auto journal = ReadJournal(); journal && journal->value("path", std::string{}) == svn_path) return std::nullopt;
				const long long last = entries.back().revision;
				std::optional<long long> corrected;
				if (entries.size() > 1)
				{
					const std::vector<std::string> log{"log", "-q", "--xml", "--stop-on-copy", "--limit", "1", "-r", "1:" + std::to_string(last), "--", Peg(Url(svn_path)) + std::to_string(last)};
					std::string xml;
					if (!opening) xml = SvnOrThrow(m_home, log);
					else if (!Svn(m_home, log, xml)) return std::nullopt;
					const auto first = XmlElements(xml, "logentry");
					long long made = 0;
					if (!first.empty() && ParseRevision(XmlAttribute(first.front().tag, "revision"), made) && made > entries.front().revision)
					{
						const std::string parent = entries.back().commit;
						MoveBridge(svn_path, last);
						const std::string tree = StageWholeTree(svn_path, last);
						if (tree != TreeOf(parent))
						{
							CorrectMirror(svn_path, last, tree, parent);
							corrected = last;
						}
						ClearMoving(svn_path);
					}
				}
				SetPathState(svn_path, "remade_checked", true);
				return corrected;
			}

			/// A fresh private checkout of `svn_path` at `revision`, in place of whatever is there. Links are removed, never followed.
			void CheckOutBridge(const std::string& svn_path, long long revision)
			{
				const fs::path bridge = Bridge(svn_path);
				if (!uam::paths::RemoveTreeWithoutFollowingLinksNoThrow(bridge)) throw MirrorError{"UAM could not replace the SVN mirror's private checkout."};
				std::error_code error;
				fs::create_directories(bridge.parent_path(), error);
				// A relative destination: svn reads an '@' in a checkout destination as a peg revision.
				SvnOrThrow(bridge.parent_path(), {"checkout", "--ignore-externals", Peg(Url(svn_path)) + std::to_string(revision), "--", PathArgument(bridge.filename())}, true);
			}

			/// Starts mirroring `svn_path` at `revision`: a private checkout of exactly that revision, one commit without a
			/// parent, the first revision-map line, the upstream ref, the state file and the ignore rules, in that order.
			/// A checkout an earlier attempt left behind is cleaned up and completed rather than fetched again.
			std::string Attach(const std::string& svn_path, long long revision, const std::optional<std::string>& origin = std::nullopt)
			{
				const fs::path bridge = Bridge(svn_path);
				std::error_code error;
				std::string url;
				const bool resumable = fs::exists(bridge / ".svn", error) && Svn(bridge, {"cleanup", "--", "."}, url, true) &&
				    Svn(bridge, {"info", "--show-item", "url", "--", "."}, url) && PercentDecode(Trim(url)) == PercentDecode(Url(svn_path));
				if (resumable) SvnOrThrow(bridge, {"update", "--ignore-externals", "-r", std::to_string(revision), "--", "."}, true);
				else CheckOutBridge(svn_path, revision);
				fs::remove(Index(svn_path), error);
				const std::string tree = StageWholeTree(svn_path, revision);
				// A server-side copy changes no content, so a new branch starts at the commit it was copied from.
				const std::string commit = origin && TreeOf(*origin) == tree ? *origin : CommitRevision(svn_path, revision, tree, origin);
				MapRevision(revision, svn_path, commit, {});
				GitOrThrow({"update-ref", Ref(svn_path), commit, ""});
				SetLastRevision(svn_path, revision);
				SetPathState(svn_path, "remade_checked", true);
				SetPathState(svn_path, "modes_checked", true);
				WriteExcludes(svn_path);
				return commit;
			}

			/// A starting commit for a workspace whose revision the path's history does not cover, held by its own ref and
			/// kept out of the revision map. The bridge returns to the path's last mapped revision afterwards.
			std::string StartCommit(const std::string& svn_path, long long revision)
			{
				const std::string ref = std::string(kStartPrefix) + Ref(svn_path).substr(kUpstreamPrefix.size()) + "/r" + std::to_string(revision);
				if (const auto existing = Tip(ref)) return *existing;
				const auto entries = PathEntries(svn_path);
				// A publish that was stopped, and is settled by the next Pull or Publish, may have left its changes here.
				std::error_code error;
				if (fs::exists(JournalPath(), error))
				{
					RequirePublishEnded();
					CleanBridge(svn_path);
				}
				MoveBridge(svn_path, revision);
				const std::string tree = StageWholeTree(svn_path, revision, false);
				const std::string commit = CommitRevision(svn_path, revision, tree, std::nullopt);
				GitOrThrow({"update-ref", ref, commit, ""});
				MoveBridge(svn_path, entries.back().revision);
				StageWholeTree(svn_path, entries.back().revision);
				ClearMoving(svn_path);
				return commit;
			}

			struct Staged
			{
				std::string tree;
				/// A folder was added or deleted or its properties changed, so the ignore rules or externals may have too.
				bool folders_changed = false;
			};

			/// Moves the bridge from `previous` to `revision` and stages exactly the paths SVN's summary of that change
			/// names. The summary compares the path as it was with the path as it is, not with the history of what it is now:
			/// after a delete and a new copy those are two different things. The summary is XML (UTF-8 on every platform) and does not depend on what an earlier, interrupted update
			/// already printed or applied.
			Staged StageRevision(const std::string& svn_path, long long previous, long long revision, const std::string& parent)
			{
				const fs::path bridge = Bridge(svn_path);
				const std::string xml = SvnOrThrow(m_home, {"diff", "--summarize", "--xml", "--old=" + Peg(Url(svn_path)) + std::to_string(previous), "--new=" + Peg(Url(svn_path)) + std::to_string(revision)}, true);
				// The bridge's index matches the parent commit unless a stop came between staging and the map line.
				BridgeGit(svn_path, {"read-tree", parent});
				MoveBridge(svn_path, revision);
				const std::string prefix = PercentDecode(Url(svn_path));
				Staged staged;
				std::vector<std::string> present, removed;
				for (const auto& entry : XmlElements(xml, "path"))
				{
					const std::string url = PercentDecode(XmlText(entry.body));
					if (url != prefix && !url.starts_with(prefix + "/")) continue;
					const std::string path = url == prefix ? std::string{} : url.substr(prefix.size() + 1);
					const std::string item = XmlAttribute(entry.tag, "item"), kind = XmlAttribute(entry.tag, "kind");
					if (kind == "dir")
					{
						staged.folders_changed = true;
						if (path.empty()) continue;
						if (item == "deleted" || item == "replaced") removed.push_back(path);
						if (item == "replaced")
							for (auto& file : VersionedFiles(svn_path, path)) present.push_back(std::move(file));
						continue;
					}
					std::error_code error;
					if (item != "deleted" && fs::exists(fs::symlink_status(bridge / uam::paths::PathFromUtf8(path), error))) present.push_back(path);
					else removed.push_back(path);
				}
				std::sort(present.begin(), present.end());
				present.erase(std::unique(present.begin(), present.end()), present.end());
				LeaveOutGitPaths(svn_path, present, revision, &removed);
				RemoveFromIndex(svn_path, removed);
				ContractKeywords(svn_path, &present);
				AddToIndex(svn_path, present, Properties(svn_path, "svn:executable", &present));
				staged.tree = Trim(BridgeGit(svn_path, {"write-tree"}));
				return staged;
			}

			/// Imports up to `up_to` (HEAD when negative). A revision published from a Git commit becomes that same commit
			/// when SVN holds exactly its tree on top of the previous upstream commit, so the branch and the mirror share ids.
			/// The caller brings the ignore rules up to date afterwards; until then they are recorded as out of date.
			std::vector<long long> PullPath(const std::string& svn_path, long long up_to = -1)
			{
				std::vector<long long> imported;
				if (const auto corrected = SettleBridge(svn_path)) imported.push_back(*corrected);
				const long long last = LastRevision(svn_path);
				// A publish waiting for this Pull is settled once its revision is mapped.
				const auto journal = ReadJournal();
				const long long waiting = journal && journal->value("state", std::string{}) == "awaiting-pull" && journal->value("path", std::string{}) == svn_path ? journal->value("rev", 0LL) : -1;
				bool gone = false;
				long long head = NewestRevision(svn_path, std::max({last, up_to, waiting}), &gone);
				if (up_to >= 0) head = std::min(head, up_to);
				else if (gone) m_gone_after = head;
				// An earlier Pull recorded it but did not get to its last steps.
				if (waiting >= 0 && waiting <= last) WriteJournal(std::nullopt);
				if (head <= last)
				{
					ForgetUnpulledPublishes(svn_path);
					return imported;
				}
				long long previous = PathEntries(svn_path).back().revision;
				for (const long long revision : RevisionsOnPath(svn_path, last + 1, head))
				{
					const std::string parent = Tip(Ref(svn_path)).value_or("");
					const Staged staged = StageRevision(svn_path, previous, revision, parent);
					previous = revision;
					const RevisionInfo info = ReadRevision(svn_path, revision);
					const std::string published = PublishedFrom(info);
					std::string commit;
					if (!published.empty() && Tip(published).has_value() && ParentOf(published) == parent && TreeOf(published) == staged.tree) commit = published;
					else commit = CommitRevision(svn_path, revision, staged.tree, parent, info);
					if (staged.folders_changed) SetPathState(svn_path, "rules_current", false);
					MapRevision(revision, svn_path, commit, published);
					GitOrThrow({"update-ref", Ref(svn_path), commit, parent});
					ClearMoving(svn_path);
					SetLastRevision(svn_path, revision);
					imported.push_back(revision);
				}
				SetLastRevision(svn_path, head);
				if (waiting > last && waiting <= head) WriteJournal(std::nullopt);
				ForgetUnpulledPublishes(svn_path);
				return imported;
			}

			/// The commit mapped to the newest revision of the path at or below `revision`, or a start commit of its own.
			std::string WorkspaceStart(const std::string& svn_path, long long revision)
			{
				const auto entries = PathEntries(svn_path);
				if (!entries.empty() && entries.front().revision <= revision && LastRevision(svn_path) >= revision)
				{
					std::string commit;
					for (const auto& entry : entries)
						if (entry.revision <= revision) commit = entry.commit;
					return commit;
				}
				return StartCommit(svn_path, revision);
			}

			// ----- Publish (Git to SVN): the journal, recovery, checks and replay.

			std::optional<Json> ReadJournal()
			{
				std::string text;
				if (!ReadFileBytes(JournalPath(), text)) return std::nullopt;
				Json journal = Json::parse(text, nullptr, false);
				if (journal.is_discarded() || !journal.is_object()) throw MirrorError{"UAM could not read the SVN mirror's records."};
				return journal;
			}

			void WriteJournal(const std::optional<Json>& journal)
			{
				if (journal)
				{
					ReplaceFile(JournalPath(), journal->dump());
					return;
				}
				std::error_code error;
				fs::remove(JournalPath(), error);
				if (error) throw MirrorError{"UAM could not write the SVN mirror's records."};
			}

			/// Notes the commit of a journal another action is about to replace, so nobody rolls it back before its path's next Pull.
			void KeepUnpulledPublish(const Json& journal)
			{
				const std::string commit = journal.value("commit", std::string{});
				if (!CommitId(commit)) return;
				Json state = State();
				Json& commits = state["paths"][journal.value("path", std::string{})][kUnpulledPublishes];
				if (!commits.is_array()) commits = Json::array();
				if (std::find(commits.begin(), commits.end(), Json(commit)) != commits.end()) return;
				commits.push_back(commit);
				SaveState(state);
			}

			void ForgetUnpulledPublishes(const std::string& svn_path)
			{
				Json state = State();
				const auto found = state["paths"].find(svn_path);
				if (found != state["paths"].end() && found->erase(kUnpulledPublishes) > 0) SaveState(state);
			}

			std::string TreeOf(const std::string& commit) { return Trim(GitOrThrow({"rev-parse", "--verify", commit + "^{tree}"})); }

			std::string ParentOf(const std::string& commit)
			{
				std::string output;
				if (!Git(m_home, {"--git-dir=" + PathArgument(m_git_dir), "rev-parse", "-q", "--verify", commit + "^"}, output)) return {};
				return Trim(output);
			}

			std::string Subject(const std::string& commit) { return "\"" + Trim(GitOrThrow({"log", "-1", "--format=%s", commit})) + "\""; }

			std::string MergeBase(const std::string& first, const std::string& second)
			{
				std::string output;
				if (!Git(m_home, {"--git-dir=" + PathArgument(m_git_dir), "merge-base", first, second}, output)) return {};
				return Trim(output);
			}

			/// `git rebase` as the chat runs it after a Pull. A chat from its own start commit shares none with the upstream, so
			/// a plain rebase would replay that commit, someone else's revision, as the chat's work.
			std::string RebaseCommand(const std::string& upstream_ref, const std::string& tip)
			{
				const std::string upstream = SvnGitMirrorUpstreamName(upstream_ref);
				if (MergeBase(upstream_ref, tip).empty())
				{
					const auto starts = SplitWhitespace(GitOrThrow({"for-each-ref", "--format=%(objectname)", std::string(kStartPrefix)}));
					for (const auto& root : SplitWhitespace(GitOrThrow({"rev-list", "--max-parents=0", tip})))
						if (std::find(starts.begin(), starts.end(), root) != starts.end()) return "git rebase --onto " + upstream + " " + root;
				}
				return "git rebase " + upstream;
			}

			static bool CommitId(std::string_view text)
			{
				return (text.size() == 40 || text.size() == 64) && std::all_of(text.begin(), text.end(), [](char ch) { return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f'); });
			}

			/// The last line of a log message when it is `<label><value>`.
			static std::string TrailerValue(std::string message, std::string_view label)
			{
				while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
				const std::size_t line = message.rfind('\n');
				const std::string last = message.substr(line == std::string::npos ? 0 : line + 1);
				return last.starts_with(label) ? Trim(last.substr(label.size())) : std::string{};
			}

			/// The Git commit a revision was published from: its revision property, or the trailer line UAM writes when the
			/// server refuses the property.
			static std::string PublishedFrom(const RevisionInfo& info)
			{
				std::string commit;
				if (const auto found = info.properties.find(std::string(kCommitProperty)); found != info.properties.end()) commit = Trim(found->second);
				else commit = TrailerValue(info.message, kCommitTrailer);
				return CommitId(commit) ? commit : std::string{};
			}

			std::set<std::string> PublishedCommits()
			{
				std::set<std::string> commits;
				for (const auto& entry : RevisionMap())
					if (!entry.published_from.empty()) commits.insert(entry.published_from);
				return commits;
			}

			/// `update-index --refresh` exits 1 when an entry needs updating; only the refreshed stat data matters here.
			void RefreshIndex(const std::string& svn_path)
			{
				std::string output;
				Git(Bridge(svn_path), {"--git-dir=" + PathArgument(m_git_dir), "--work-tree=" + PathArgument(Bridge(svn_path)), "update-index", "-q", "--refresh"}, output, {{"GIT_INDEX_FILE", PathArgument(Index(svn_path))}});
			}

			/// Removes every link in the bridge, the link itself and never what it points to, without entering one. svn's
			/// commands reach through a link that covers a versioned folder, however `svn status` reports that folder; the
			/// links SVN has come back with `svn revert`.
			void RemoveBridgeLinks(const fs::path& bridge)
			{
				std::vector<fs::path> folders{bridge};
				while (!folders.empty())
				{
					const fs::path folder = std::move(folders.back());
					folders.pop_back();
					std::error_code error;
					for (fs::directory_iterator items(folder, error), end; !error && items != end; items.increment(error))
					{
						const fs::path item = items->path();
						std::error_code status_error;
						if (uam::paths::IsLinkOrReparsePointNoThrow(item))
						{
							if (!uam::paths::RemoveFileNoThrow(item)) throw MirrorError{"UAM could not remove a link from the SVN mirror's private checkout."};
						}
						else if (fs::is_directory(fs::symlink_status(item, status_error)) && item != bridge / ".svn") folders.push_back(item);
					}
					if (error) throw MirrorError{"UAM could not read the SVN mirror's private checkout."};
				}
			}

			/// Undoes what a stopped or refused publish left in the bridge. Links go before any svn command runs; cleanup
			/// comes next, because a checkout an interrupted svn left behind refuses revert.
			void CleanBridge(const std::string& svn_path)
			{
				const fs::path bridge = Bridge(svn_path);
				RemoveBridgeLinks(bridge);
				SvnOrThrow(bridge, {"cleanup", "--", "."});
				SvnOrThrow(bridge, {"revert", "-q", "-R", "--", "."});
				SvnOrThrow(bridge, {"cleanup", "--remove-unversioned", "--remove-ignored", "--", "."});
			}

			/// Returns the bridge to `parent`'s tree at `base_revision`, or at the last revision checked. A bridge svn cannot
			/// clean any more, for example one holding a file name svn cannot read, is replaced by a fresh checkout.
			void ResetBridge(const std::string& svn_path, const std::string& parent, std::optional<long long> base_revision = std::nullopt)
			{
				const fs::path bridge = Bridge(svn_path);
				const auto require_clean = [&]()
				{
					ContractKeywords(svn_path);
					const auto left = Status(svn_path, {"--", "."});
					if (!std::all_of(left.begin(), left.end(), [&](const StatusEntry& entry) { return Untouched(svn_path, entry, parent); }))
						throw MirrorError{"The mirror's private SVN checkout could not be returned to its last revision; the diagnostic log has the reason."};
				};
				try
				{
					CleanBridge(svn_path);
					// A stop after the commit leaves a mixed-revision checkout; return it to the revision the journal recorded.
					if (base_revision) SvnOrThrow(bridge, {"update", "-q", "--ignore-externals", "-r", std::to_string(*base_revision), "--", "."});
					require_clean();
				}
				catch (const MirrorError&)
				{
					ThrowIfStopped();
					// Throws while SVN cannot be reached, so the old checkout is only given up when a new one can take its place.
					HeadOf(svn_path);
					CheckOutBridge(svn_path, base_revision.value_or(LastRevision(svn_path)));
					require_clean();
				}
				BridgeGit(svn_path, {"read-tree", parent});
				RefreshIndex(svn_path);
			}

			/// The `svn commit` of a publish UAM did not see the end of may still be running: its checkout stays as it is until
			/// then. It is known by the message file it was given. (Windows has no such check.)
			void RequirePublishEnded()
			{
				if (uam::platform::RunningCommandLineContains(uam::paths::Utf8PathString(m_home.filename()) + "/" + kPublishMessage))
					throw MirrorError{"An earlier publish to SVN is still running; try again when it has finished."};
			}

			/// Settles an interrupted publish from SVN's own record of it, before any pull, publish or branch copy. A publish
			/// waiting for a Pull is left for that Pull, unless SVN no longer has its path and `wanted` is another one: a later
			/// Pull of that path finds the commit by SVN's record of it. One of another path that cannot be settled now, for example because the
			/// person may no longer read that path, never holds up `wanted`: its private checkout is marked for a full clean-up
			/// and the next Pull of that path finds the commit by SVN's record of it, as it finds any other revision.
			void Recover(const std::string& wanted)
			{
				const auto journal = ReadJournal();
				if (!journal) return;
				if (journal->value("state", std::string{}) == "awaiting-pull")
				{
					const std::string waiting = journal->value("path", std::string{});
					std::string output;
					if (waiting != wanted && !Svn(m_home, {"info", "--show-item", "kind", "--", Peg(Url(waiting))}, output) && PathMissing(output))
					{
						KeepUnpulledPublish(*journal);
						WriteJournal(std::nullopt);
					}
					return;
				}
				// Before anything gives the journal up: it is what keeps that commit's checkout untouched.
				RequirePublishEnded();
				try
				{
					SettlePublish(*journal);
				}
				catch (const MirrorError& error)
				{
					const std::string svn_path = journal->value("path", std::string{});
					if (error.stopped || svn_path == wanted) throw;
					if (!WriteSynced(MovingMarker(svn_path), std::to_string(journal->value("base_rev", 0LL)), false)) throw MirrorError{"UAM could not write the SVN mirror's records."};
					KeepUnpulledPublish(*journal);
					WriteJournal(std::nullopt);
				}
			}

			void SettlePublish(Json journal)
			{
				const std::string svn_path = journal.value("path", std::string{}), commit = journal.value("commit", std::string{}), parent = journal.value("parent", std::string{});
				const long long base = journal.value("base_rev", 0LL);
				if (PathEntries(svn_path).empty() || !CommitId(commit) || !CommitId(parent)) throw MirrorError{"UAM could not read the SVN mirror's records."};
				const long long head = NewestRevision(svn_path, base);
				const auto candidates = RevisionsOnPath(svn_path, base + 1, head);
				std::optional<long long> own;
				for (const long long revision : RevisionsOnPath(svn_path, base + 1, head, true))
					if (PublishedFrom(ReadRevision(svn_path, revision)) == commit)
					{
						own = revision;
						break;
					}
				ResetBridge(svn_path, parent, base);
				if (!own)
				{
					WriteJournal(std::nullopt);
					return;
				}
				// Someone else's revision came first, or the path was renamed away and back since: a Pull brings the result in.
				if (candidates.empty() || candidates.front() != *own)
				{
					journal["state"] = "awaiting-pull";
					journal["rev"] = *own;
					WriteJournal(journal);
					return;
				}
				Reconcile(svn_path);
				PullPath(svn_path, *own);
				// The stop may have come after the publish recorded its revision; then nothing was new, so bring the bridge
				// up to what the mirror has recorded rather than leaving it behind the ref.
				const long long last = LastRevision(svn_path);
				if (BridgeRevision(svn_path) < last) ResetBridge(svn_path, Tip(Ref(svn_path)).value_or(parent), last);
				WriteJournal(std::nullopt);
			}

			/// A path whose publish waits for a Pull takes no other publish until then. Other paths go on, and their publish takes
			/// the journal over: the path that waits is still refused then, because SVN has a newer revision of it than was pulled,
			/// and its Pull finds the commit by SVN's record of it.
			void RequireNoJournal(const std::string& target)
			{
				const auto journal = ReadJournal();
				if (!journal) return;
				if (journal->value("state", std::string{}) != "awaiting-pull") throw MirrorError{"A publish to SVN was interrupted; UAM settles it before anything else is published."};
				if (journal->value("path", std::string{}) != target) return;
				throw MirrorError{"SVN has newer revisions on " + DisplayPath(target) + "; pull " + DisplayPath(target) + ", rebase and publish again."};
			}

			struct Change
			{
				char status = 0;
				std::string path, old_mode, new_mode;
			};

			std::vector<Change> ChangedPaths(const std::string& parent, const std::string& commit)
			{
				const std::string raw = GitOrThrow({"diff-tree", "-r", "--no-renames", "--raw", "-z", parent, commit});
				std::vector<Change> changes;
				std::size_t position = 0;
				while (position < raw.size())
				{
					const std::size_t header_end = raw.find('\0', position);
					if (header_end == std::string::npos) break;
					const std::size_t path_end = raw.find('\0', header_end + 1);
					if (path_end == std::string::npos) break;
					const auto fields = SplitWhitespace(raw.substr(position + (raw[position] == ':' ? 1 : 0), header_end - position - (raw[position] == ':' ? 1 : 0)));
					if (fields.size() >= 5 && !fields[4].empty()) changes.push_back({fields[4][0], raw.substr(header_end + 1, path_end - header_end - 1), fields[0], fields[1]});
					position = path_end + 1;
				}
				return changes;
			}

			static std::string ParentFolder(const std::string& path) { const std::size_t slash = path.rfind('/'); return slash == std::string::npos ? std::string{} : path.substr(0, slash); }
			static std::string NameOf(const std::string& path) { return path.substr(path.rfind('/') + 1); }

			/// The renames between two commits as Git pairs them, new path to old path. Empty files all look the same to Git, so
			/// one counts as renamed only when it keeps its name.
			std::map<std::string, std::string> Renames(const std::string& parent, const std::string& commit)
			{
				std::istringstream fields(GitOrThrow({"diff-tree", "-r", "-M", "-l1000", "--diff-filter=R", "--raw", "-z", parent, commit}));
				std::map<std::string, std::string> renames;
				for (std::string header, from, to; std::getline(fields, header, '\0') && std::getline(fields, from, '\0') && std::getline(fields, to, '\0');)
				{
					const auto parts = SplitWhitespace(header);
					const bool empty = parts.size() > 2 && (parts[2] == "e69de29bb2d1d6434b8b29ae775ad8c2e48c5391" || parts[2] == "473a0f4c3be8a93681a267e3b1e9a7dcda1185436fe141f7749120a303721813");
					if (!empty || NameOf(from) == NameOf(to)) renames[to] = from;
				}
				return renames;
			}

			/// The folders those renames moved, new path to old path. Git records files only, so a folder counts as moved when the
			/// commit leaves no file in it and more than half of its files went to one folder that is new.
			std::map<std::string, std::string> RenamedFolders(const std::map<std::string, std::string>& renames, const std::string& parent, const std::string& commit)
			{
				std::map<std::pair<std::string, std::string>, std::size_t> moves;
				std::set<std::string> sources, targets;
				for (const auto& [to, from] : renames)
					for (std::string old_folder = ParentFolder(from), new_folder = ParentFolder(to); !old_folder.empty() && !new_folder.empty() && old_folder != new_folder; old_folder = ParentFolder(old_folder), new_folder = ParentFolder(new_folder))
					{
						++moves[{old_folder, new_folder}];
						sources.insert(old_folder);
						targets.insert(new_folder);
						if (NameOf(old_folder) != NameOf(new_folder)) break;
					}
				const auto list = [&](const std::string& mode, const std::string& tree, const std::set<std::string>& folders)
				{
					std::set<std::string> found;
					for (auto next = folders.begin(); next != folders.end();)
					{
						std::vector<std::string> args{"ls-tree", mode, "-z", "--name-only", "--full-tree", tree, "--"};
						for (std::size_t count = 0; count < kArgumentChunk && next != folders.end(); ++count) args.push_back(*next++);
						std::istringstream names(GitOrThrow(std::move(args)));
						for (std::string name; std::getline(names, name, '\0');) found.insert(name);
					}
					return found;
				};
				for (const auto& kept : list("-d", commit, sources)) sources.erase(kept);
				for (const auto& existing : list("-d", parent, targets)) targets.erase(existing);
				std::map<std::string, std::size_t> files_in;
				for (const auto& file : list("-r", parent, sources))
					for (std::string folder = ParentFolder(file); !folder.empty(); folder = ParentFolder(folder)) ++files_in[folder];
				std::vector<std::pair<std::size_t, std::pair<std::string, std::string>>> ranked;
				for (const auto& [move, files] : moves)
					if (sources.contains(move.first) && targets.contains(move.second) && files * 2 > files_in[move.first]) ranked.emplace_back(files, move);
				std::stable_sort(ranked.begin(), ranked.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
				std::map<std::string, std::string> renamed;
				for (const auto& [files, move] : ranked)
					if (sources.contains(move.first) && renamed.emplace(move.second, move.first).second) sources.erase(move.first);
				return renamed;
			}

			using PropertyValues = std::map<std::string, std::string>;

			/// Every property of versioned paths of the private checkout, also of one a commit has just removed from disk.
			std::map<std::string, PropertyValues> AllProperties(const std::string& svn_path, const std::vector<std::string>& paths)
			{
				std::map<std::string, PropertyValues> values;
				for (std::size_t first = 0; first < paths.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"proplist", "-v", "--xml", "--"};
					for (std::size_t index = first; index < std::min(paths.size(), first + kArgumentChunk); ++index) args.push_back(Peg(paths[index]));
					const std::string xml = SvnOrThrow(Bridge(svn_path), std::move(args));
					for (const auto& target : XmlElements(xml, "target"))
						for (const auto& found : XmlElements(target.body, "property")) values[BridgeRelative(svn_path, XmlAttribute(target.tag, "path"))][XmlAttribute(found.tag, "name")] = XmlPropertyValue(found);
				}
				return values;
			}

			/// The properties an original file of the branch has: SVN's own, or for one the private checkout does not hold, those
			/// a new file would get.
			PropertyValues FileProperties(const std::string& rules_path, const std::string& path)
			{
				std::error_code error;
				if (!fs::is_regular_file(Bridge(rules_path) / uam::paths::PathFromUtf8(path), error)) return AutoProperties(rules_path, path);
				return AllProperties(rules_path, {path})[path];
			}

			/// The properties SVN gives a new file as it is added: the client's auto-props (when enabled), then the
			/// svn:auto-props inherited by and set on its nearest versioned folder. Read once per folder.
			std::map<std::string, std::string> AutoProperties(const std::string& rules_path, const std::string& path)
			{
				// A folder the branch adds is not in the bridge yet; its nearest versioned ancestor decides. A link that a commit of
				// the branch replaces with a folder is no folder yet either.
				std::string folder;
				for (std::size_t slash = path.find('/'); slash != std::string::npos; slash = path.find('/', slash + 1))
				{
					std::error_code error;
					if (!fs::is_directory(fs::symlink_status(Bridge(rules_path) / uam::paths::PathFromUtf8(path.substr(0, slash)), error))) break;
					folder = path.substr(0, slash);
				}
				auto cached = m_auto_props.find(rules_path + "\n" + folder);
				if (cached == m_auto_props.end())
				{
					std::string rules = ClientAutoProps(m_scope.svn_config);
					const std::string xml = Propget(Bridge(rules_path), {"propget", "--show-inherited-props", "--xml", "svn:auto-props", "--", folder.empty() ? std::string(".") : Peg(folder)});
					for (const auto& target : XmlElements(xml, "target"))
					{
						for (const auto& value : XmlElements(target.body, "inherited_property")) rules += XmlText(value.body) + "\n";
						for (const auto& value : XmlElements(target.body, "property")) rules += XmlText(value.body) + "\n";
					}
					cached = m_auto_props.emplace(rules_path + "\n" + folder, rules).first;
				}
				std::map<std::string, std::string> properties;
				ApplyAutoProps(cached->second, path.substr(path.rfind('/') == std::string::npos ? 0 : path.rfind('/') + 1), properties);
				return properties;
			}

			/// Content SVN would rewrite as it stores it, refused up front so it is never mistaken for someone else's change.
			std::string NormalFormProblem(const std::map<std::string, std::string>& properties, const std::string& commit, const std::string& path)
			{
				const auto keywords = properties.find("svn:keywords");
				const auto eol = properties.find("svn:eol-style");
				if (keywords == properties.end() && eol == properties.end()) return {};
				const std::string blob = GitOrThrow({"cat-file", "blob", commit + ":" + path});
				if (keywords != properties.end())
				{
					static const std::map<std::string, std::vector<std::string>> kNames{{"Id", {"Id"}}, {"Header", {"Header"}},
					    {"Date", {"Date", "LastChangedDate"}}, {"LastChangedDate", {"Date", "LastChangedDate"}},
					    {"Rev", {"Rev", "Revision", "LastChangedRevision"}}, {"Revision", {"Rev", "Revision", "LastChangedRevision"}},
					    {"LastChangedRevision", {"Rev", "Revision", "LastChangedRevision"}}, {"Author", {"Author", "LastChangedBy"}},
					    {"LastChangedBy", {"Author", "LastChangedBy"}}, {"URL", {"URL", "HeadURL"}}, {"HeadURL", {"URL", "HeadURL"}}};
					std::set<std::string> names;
					for (const auto& keyword : SplitWhitespace(keywords->second))
					{
						const auto found = kNames.find(keyword);
						if (found != kNames.end()) names.insert(found->second.begin(), found->second.end());
					}
					for (const auto& name : names)
						if (std::regex_search(blob, std::regex("\\$" + name + "::? [^$\\n]*\\$")))
							return path + " contains an expanded $" + name + "$ keyword; change it back to $" + name + "$ before publishing.";
				}
				if (eol != properties.end())
				{
					const std::string style = Trim(eol->second);
					if ((style == "native" || style == "LF") && blob.find('\r') != std::string::npos)
						return path + " has Windows line endings, but SVN stores it with Unix ones; convert it before publishing.";
					if (style == "CRLF")
						for (std::size_t index = 0; index < blob.size(); ++index)
							if (blob[index] == '\n' && (index == 0 || blob[index - 1] != '\r'))
								return path + " has Unix line endings, but SVN stores it with Windows ones; convert it before publishing.";
				}
				return {};
			}

			static bool ValidUtf8(const std::string& text)
			{
				try
				{
					(void)Json(text).dump();
					return true;
				}
				catch (const Json::exception&)
				{
					return false;
				}
			}

			static std::string IgnoredMessage(const std::string& path) { return path + " is ignored by SVN and would not be published; remove it from the branch."; }

			/// Refuses the whole branch, before anything is written, for anything SVN cannot record as the agent committed it.
			std::vector<std::string> Preflight(const std::string& rules_path, const std::string& branch_name, const std::string& tip, const std::string& base)
			{
				std::vector<std::string> commits = SplitWhitespace(GitOrThrow({"rev-list", "--reverse", "--topo-order", base + ".." + tip}));
				const auto already = PublishedCommits();
				std::vector<std::string> added;
				// The properties of files the branch itself adds or renames, as SVN will hold them once those commits are in.
				std::map<std::string, PropertyValues> own;
				// Folders the branch itself renamed, new path to the path SVN has now, whose auto-props go with them.
				std::map<std::string, std::string> moved;
				const auto original = [&](const std::string& path)
				{
					for (std::string folder = ParentFolder(path); !folder.empty(); folder = ParentFolder(folder))
						if (const auto found = moved.find(folder); found != moved.end()) return found->second + path.substr(folder.size());
					return path;
				};
				for (const auto& commit : commits)
				{
					const std::string subject = Subject(commit);
					if (already.contains(commit)) throw MirrorError{subject + " is already in SVN; rebase " + branch_name + " onto the pulled revisions first."};
					const auto parents = SplitWhitespace(GitOrThrow({"rev-list", "--parents", "-n", "1", commit}));
					if (parents.size() < 2) throw MirrorError{subject + " has no parent commit; make it on the pulled revisions."};
					if (parents.size() > 2) throw MirrorError{subject + " is a merge; publish a linear branch."};
					const auto changes = ChangedPaths(parents[1], commit);
					if (changes.empty()) throw MirrorError{subject + " changes no files, and SVN cannot record an empty commit."};
					// A file replaced by a folder of the same name (or back) in one commit.
					for (const auto& removed : changes)
						for (const auto& added : changes)
							if (removed.status == 'D' && added.status == 'A' && (added.path.starts_with(removed.path + "/") || removed.path.starts_with(added.path + "/")))
								throw MirrorError{subject + " replaces " + (added.path.starts_with(removed.path + "/") ? removed.path : added.path) + " with a folder of the same name or back, which UAM does not publish yet; split it into two commits."};
					for (const auto& change : changes)
					{
						if (change.old_mode == "160000" || change.new_mode == "160000") throw MirrorError{subject + " adds a Git submodule, which SVN cannot hold."};
						const std::string wrapped = "/" + change.path + "/";
						if (wrapped.find("/.svn/") != std::string::npos) throw MirrorError{subject + " writes inside a .svn folder."};
						if (std::any_of(change.path.begin(), change.path.end(), [](char ch) { return static_cast<unsigned char>(ch) < 32 || ch == 127; }))
							throw MirrorError{subject + " has a file name with a control character, which SVN cannot store."};
						if (!ValidUtf8(change.path)) throw MirrorError{subject + " has a file name that is not valid UTF-8, which SVN cannot store."};
						if (change.status == 'T') throw MirrorError{subject + " changes a file into a link or back, which UAM does not publish yet."};
						if (change.status == 'A') added.push_back(change.path);
					}
					const auto properties_of = [&](const std::string& path) { const auto found = own.find(path); return found != own.end() ? found->second : FileProperties(rules_path, path); };
					const auto renames = Renames(parents[1], commit);
					std::map<std::string, PropertyValues> renamed;
					for (const auto& [to, from] : renames) renamed[to] = properties_of(from);
					auto folders = RenamedFolders(renames, parents[1], commit);
					for (auto& folder : folders) folder.second = moved.contains(folder.second) ? moved[folder.second] : original(folder.second);
					for (const auto& [to, from] : folders) moved[to] = from;
					for (const auto& change : changes)
						if (change.status == 'A') own[change.path] = renames.contains(change.path) ? renamed[change.path] : AutoProperties(rules_path, original(change.path));
					for (const auto& change : changes)
						if (change.status == 'A' || change.status == 'M')
							if (std::string problem = NormalFormProblem(properties_of(change.path), commit, change.path); !problem.empty()) throw MirrorError{problem};
				}
				// Git's copy of SVN's rules catches files forced in with `git add -f`; SVN itself checks again before each commit.
				// Only those rules count: the folder is empty, so no committed `.gitignore` is read and a link that one commit
				// removes does not stand in the way of a folder a later one adds. The person's own exclude file is replaced.
				// check-ignore exits 1 when nothing matches, so only its output decides.
				if (!added.empty()) EnsureExcludes(rules_path);
				const fs::path empty = m_home / "empty";
				std::error_code error;
				fs::create_directories(empty, error);
				for (std::size_t first = 0; first < added.size(); first += kArgumentChunk)
				{
					// check-ignore refuses the --literal-pathspecs option; `./` keeps a name starting with ':' a plain path.
					std::vector<std::string> args{"-c", "core.quotePath=false", "-c", "core.excludesFile=" + PathArgument(ExcludeFile(m_home, rules_path)), "--git-dir=" + PathArgument(m_git_dir), "--work-tree=" + PathArgument(empty), "check-ignore", "--no-index", "--"};
					for (std::size_t index = first; index < std::min(added.size(), first + kArgumentChunk); ++index) args.push_back("./" + added[index]);
					std::string output;
					if (m_run(SvnGitMirrorCommand{true, empty, std::move(args), {}}, output))
					{
						if (const auto lines = SplitLines(output); !lines.empty())
						{
							// Git still quotes a name holding `"` or a backslash; control characters were refused above.
							const std::string& line = lines.front();
							const bool quoted = line.size() > 1 && line.front() == '"';
							std::string name;
							for (std::size_t index = quoted ? 1 : 0; index < line.size() - (quoted ? 1 : 0); ++index)
							{
								if (quoted && line[index] == '\\') ++index;
								name += line[index];
							}
							throw MirrorError{IgnoredMessage(name.starts_with("./") ? name.substr(2) : name)};
						}
					}
					// Exit 1 with nothing on standard error means no path matched.
					else if (!Trim(output).empty()) throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason."};
				}
				return commits;
			}

			/// Runs one svn command on many paths, none read as an option or a peg revision.
			void TargetsCommand(const std::string& svn_path, std::vector<std::string> args, const std::vector<std::string>& paths)
			{
				AddTargets(args, paths);
				SvnOrThrow(Bridge(svn_path), std::move(args));
			}

			/// The paths as arguments, or through a --targets file when they would not fit on a Windows command line: svn reads
			/// that file in the client's own code page there.
			void AddTargets(std::vector<std::string>& args, const std::vector<std::string>& paths)
			{
				constexpr std::size_t kCommandLine = 16000;
				std::size_t length = 0;
				for (const auto& path : paths) length += path.size() + 4;
				if (length <= kCommandLine)
				{
					args.push_back("--");
					for (const auto& path : paths) args.push_back(Peg(path));
					return;
				}
				// svn drops the spaces a line starts with, so each starts with "./".
				std::string text;
				for (const auto& path : paths) text += "./" + Peg(path) + "\n";
				const fs::path targets = m_home / "targets.txt";
				if (!WriteFileBytes(targets, text)) throw MirrorError{"UAM could not write the SVN mirror's records."};
				args.insert(args.end(), {"--targets", PathArgument(targets)});
			}

			struct StatusEntry
			{
				std::string path, item, properties;
			};

			/// `svn status` of the bridge as XML, which is UTF-8 on every platform and gives each name exactly.
			std::vector<StatusEntry> Status(const std::string& svn_path, std::vector<std::string> args)
			{
				args.insert(args.begin(), {"status", "--xml"});
				std::vector<StatusEntry> entries;
				const std::string xml = SvnOrThrow(Bridge(svn_path), std::move(args));
				for (const auto& entry : XmlElements(xml, "entry"))
					for (const auto& status : XmlElements(entry.body, "wc-status"))
						entries.push_back({BridgeRelative(svn_path, XmlAttribute(entry.tag, "path")), XmlAttribute(status.tag, "item"), XmlAttribute(status.tag, "props")});
				return entries;
			}

			/// Gives renamed files and folders the properties their old paths had, as `svn move` would; Git knows none of them.
			/// svn:executable follows the Git mode and svn:special the kind of file, so those two are not copied.
			void CopyProperties(const std::string& target, const std::map<std::string, std::string>& renames, const std::map<std::string, PropertyValues>& properties)
			{
				std::map<std::pair<std::string, std::string>, std::vector<std::string>> values;
				for (const auto& [to, from] : renames)
					if (const auto found = properties.find(from); found != properties.end())
						for (const auto& property : found->second)
							if (property.first != "svn:executable" && property.first != "svn:special") values[property].push_back(to);
				for (const auto& [property, paths] : values)
				{
					const fs::path value_file = m_home / "property-value.txt";
					if (!WriteFileBytes(value_file, property.second)) throw MirrorError{"UAM could not write the SVN mirror's records."};
					std::vector<std::string> args{"propset", "-q", "--force", property.first, "-F", PathArgument(value_file)};
					// svn takes an encoding only for its own properties, which are text; any other value is bytes.
					if (property.first.starts_with("svn:")) args.insert(args.end(), {"--encoding", "UTF-8"});
					TargetsCommand(target, std::move(args), paths);
				}
			}

			/// SVN also calls a file modified whose stored text it would write differently today, such as keyword text committed
			/// before `svn:keywords` was set: its text is still exactly `commit`'s.
			bool Untouched(const std::string& svn_path, const StatusEntry& entry, const std::string& commit)
			{
				std::string text;
				return entry.item == "modified" && entry.properties != "modified" && ReadFileBytes(Bridge(svn_path) / uam::paths::PathFromUtf8(entry.path), text) && text == GitOrThrow({"cat-file", "blob", commit + ":" + entry.path});
			}

			/// The paths `svn commit` sends. They must be the Git commit's own changes, no more and no less, or nothing is written.
			std::vector<std::string> RequireSameChanges(const std::string& target, const std::string& commit, const std::vector<Change>& changes, const std::set<std::string>& new_folders)
			{
				std::map<std::string, const Change*> expected;
				for (const auto& change : changes) expected[change.path] = &change;
				std::set<std::string> added, deleted, modified;
				const auto unexpected = [&](const std::string& item) { return MirrorError{"SVN would record other changes than " + Subject(commit) + " makes, so it was not published.", "svn status: unexpected " + item}; };
				for (const auto& entry : Status(target, {"--", "."}))
				{
					const auto found = expected.find(entry.path);
					const char git = found == expected.end() ? '\0' : found->second->status;
					if (entry.item == "added")
					{
						if (git != 'A' && !new_folders.contains(entry.path)) throw unexpected(entry.item);
						added.insert(entry.path);
					}
					else if (entry.item == "deleted")
					{
						// SVN lists a folder the commit emptied as well as, or instead of, the files in it.
						const std::string inside = entry.path + "/";
						if (git != 'D' && std::none_of(changes.begin(), changes.end(), [&](const Change& change) { return change.status == 'D' && change.path.starts_with(inside); })) throw unexpected(entry.item);
						deleted.insert(entry.path);
					}
					else if (entry.item == "replaced") throw unexpected(entry.item);
					else if (entry.item == "modified" || entry.properties == "modified")
					{
						if (git == 'M') modified.insert(entry.path);
						else if (!Untouched(target, entry, commit)) throw unexpected(entry.item);
					}
				}
				for (const auto& change : changes)
				{
					bool listed = change.status == 'A' ? added.contains(change.path) : change.status == 'D' ? deleted.contains(change.path) : modified.contains(change.path) || change.old_mode != change.new_mode;
					for (std::size_t slash = change.path.find('/'); !listed && change.status == 'D' && slash != std::string::npos; slash = change.path.find('/', slash + 1)) listed = deleted.contains(change.path.substr(0, slash));
					if (!listed) throw MirrorError{"SVN would not record every change " + Subject(commit) + " makes, so it was not published.", "svn status: a change is missing"};
				}
				std::vector<std::string> paths(added.begin(), added.end());
				paths.insert(paths.end(), deleted.begin(), deleted.end());
				paths.insert(paths.end(), modified.begin(), modified.end());
				// Without a target `svn commit` would send the whole checkout.
				if (paths.empty()) throw MirrorError{"SVN would not record every change " + Subject(commit) + " makes, so it was not published.", "svn status: nothing to commit"};
				return paths;
			}

			/// Moves the bridge from the parent's tree to the commit's and schedules the matching SVN operations. Returns the
			/// paths to commit.
			std::vector<std::string> ApplyCommit(const std::string& target, const std::string& parent, const std::string& commit)
			{
				const fs::path bridge = Bridge(target);
				const auto changes = ChangedPaths(parent, commit);
				// Git never shows an SVN folder that holds no files, so a commit can add a file or link with its name. SVN would
				// refuse that only after the link had covered the folder; the checks before publishing cannot tell, because an
				// earlier commit of the same branch may still delete the folder.
				for (const auto& change : changes)
				{
					std::error_code error;
					if (change.status == 'A' && fs::is_directory(fs::symlink_status(bridge / uam::paths::PathFromUtf8(change.path), error)))
						throw MirrorError{Subject(commit) + " adds " + change.path + ", but SVN has a folder of that name that Git does not show; use another name, or delete the folder in SVN first."};
				}
				const auto renames = Renames(parent, commit);
				auto folder_renames = RenamedFolders(renames, parent, commit);
				std::vector<std::string> sources;
				for (const auto& moved : {renames, folder_renames})
					for (const auto& rename : moved) sources.push_back(rename.second);
				const auto properties = AllProperties(target, sources);
				RefreshIndex(target);
				BridgeGit(target, {"read-tree", "-m", "-u", parent, commit});
				std::vector<std::string> added, deleted;
				std::set<std::string> folder_set;
				for (const auto& change : changes)
				{
					if (change.status == 'A')
					{
						added.push_back(change.path);
						for (std::size_t slash = change.path.find('/'); slash != std::string::npos; slash = change.path.find('/', slash + 1)) folder_set.insert(change.path.substr(0, slash));
					}
					if (change.status == 'D') deleted.push_back(change.path);
				}
				std::set<std::string> new_folders;
				// New folders top down, each checked first: SVN reports nothing about ignored files in an unversioned folder.
				std::vector<std::string> folders(folder_set.begin(), folder_set.end());
				std::stable_sort(folders.begin(), folders.end(), [](const std::string& a, const std::string& b) { return std::count(a.begin(), a.end(), '/') < std::count(b.begin(), b.end(), '/'); });
				for (const auto& folder : folders)
				{
					const std::string status = SvnOrThrow(bridge, {"status", "--no-ignore", "--depth", "empty", "--", Peg(folder)});
					if (status.starts_with("I")) throw MirrorError{IgnoredMessage(folder)};
					if (!status.starts_with("?")) continue;
					SvnOrThrow(bridge, {"add", "-q", "--depth", "empty", "--", Peg(folder)});
					new_folders.insert(folder);
				}
				// An explicit `svn add` adds an ignored file without complaint, so SVN's own status decides first.
				for (std::size_t first = 0; first < added.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"--no-ignore", "--"};
					for (std::size_t index = first; index < std::min(added.size(), first + kArgumentChunk); ++index) args.push_back(Peg(added[index]));
					for (const auto& entry : Status(target, std::move(args)))
						if (entry.item == "ignored") throw MirrorError{IgnoredMessage(entry.path)};
				}
				// A renamed file keeps its own properties, as with `svn move`; auto-props are for new files.
				std::vector<std::string> renamed;
				for (const auto& rename : renames) renamed.push_back(rename.first);
				std::erase_if(added, [&](const std::string& path) { return renames.contains(path); });
				// Folders first, so that new files get the auto-props of a renamed folder. A folder the rename moved into an
				// existing one leaves that one's properties alone.
				std::erase_if(folder_renames, [&](const auto& rename) { return !new_folders.contains(rename.first); });
				CopyProperties(target, folder_renames, properties);
				if (!added.empty()) TargetsCommand(target, {"add", "-q"}, added);
				if (!renamed.empty()) TargetsCommand(target, {"add", "-q", "--no-auto-props"}, renamed);
				if (!deleted.empty()) TargetsCommand(target, {"rm", "-q", "--force"}, deleted);
				// svn marks binary content with a media type of its own even without auto-props.
				for (const auto& marked : Properties(target, "svn:mime-type", &renamed))
					if (const auto old = properties.find(renames.at(marked.first)); old == properties.end() || !old->second.contains("svn:mime-type")) SvnOrThrow(bridge, {"propdel", "-q", "svn:mime-type", "--", Peg(marked.first)});
				CopyProperties(target, renames, properties);
				// Auto-props can mark a new file executable that the commit adds without the bit.
				std::vector<std::string> plain;
				for (const auto& change : changes)
					if (change.status == 'A' && change.new_mode == "100644" && !renames.contains(change.path)) plain.push_back(change.path);
				for (const auto& marked : Properties(target, "svn:executable", &plain)) SvnOrThrow(bridge, {"propdel", "-q", "svn:executable", "--", Peg(marked.first)});
				for (const auto& change : changes)
				{
					if ((change.status != 'A' && change.status != 'M') || change.old_mode == change.new_mode || change.old_mode == "120000" || change.new_mode == "120000") continue;
					if (change.new_mode == "100755") SvnOrThrow(bridge, {"propset", "-q", "svn:executable", "*", "--", Peg(change.path)});
					else if (change.old_mode == "100755") SvnOrThrow(bridge, {"propdel", "-q", "svn:executable", "--", Peg(change.path)});
				}
				// Git cannot hold an empty folder, so a versioned folder the commit emptied is gone from disk: delete it in SVN.
				std::vector<std::string> emptied;
				for (const auto& entry : Status(target, {"--", "."}))
				{
					std::error_code error;
					if (entry.item == "missing" && !fs::exists(fs::symlink_status(bridge / uam::paths::PathFromUtf8(entry.path), error))) emptied.push_back(entry.path);
				}
				if (!emptied.empty()) TargetsCommand(target, {"rm", "-q", "--force"}, emptied);
				return RequireSameChanges(target, commit, changes, new_folders);
			}

			/// svn lists the paths it sends first, and a path can hold the same words, so only the last whole line counts.
			static std::optional<long long> CommittedRevision(const std::string& output)
			{
				static const std::regex kCommitted("Committed revision ([0-9]+)\\.");
				std::optional<long long> committed;
				for (const auto& line : SplitLines(output))
				{
					std::smatch match;
					long long revision = 0;
					if (std::regex_match(line, match, kCommitted) && ParseRevision(match[1].str(), revision)) committed = revision;
				}
				return committed;
			}

			static bool Contains(const std::string& text, std::string_view code) { return text.find(code) != std::string::npos; }

			/// Runs `args` once with the revision property, and again with the trailer line instead when a hook blocked the
			/// first (David, 2026-11-23); a successful retry records that this server refuses the property.
			bool CommitWithFallback(const fs::path& directory, const std::function<std::vector<std::string>(bool property)>& args, std::string& output)
			{
				Json state = State();
				const bool property = !state.value("revprops_refused", false);
				if (Svn(directory, args(property), output, false, true)) return true;
				if (!property || !Contains(output, kHookBlockedCode)) return false;
				const std::string first_failure = output;
				if (!Svn(directory, args(false), output, false, true))
				{
					output = first_failure;
					return false;
				}
				state = State();
				state["revprops_refused"] = true;
				SaveState(state);
				return true;
			}

			struct CommitOutcome
			{
				std::optional<long long> revision;
				bool out_of_date = false;
			};

			CommitOutcome CommitToSvn(const std::string& target, const std::string& commit, const std::vector<std::string>& paths)
			{
				std::string message = GitOrThrow({"log", "-1", "--format=%B", commit});
				while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
				const fs::path message_file = m_home / kPublishMessage;
				std::string output;
				const bool ok = CommitWithFallback(Bridge(target), [&](bool property)
				{
					// The trailer is the only change UAM ever makes to a message.
					if (!WriteFileBytes(message_file, property ? message + "\n" : message + "\n" + std::string(kCommitTrailer) + commit + "\n")) throw MirrorError{"UAM could not write the SVN mirror's records."};
					std::vector<std::string> args{"commit", "-F", PathArgument(message_file), "--encoding", "UTF-8"};
					if (property) args.insert(args.end(), {"--with-revprop", std::string(kCommitProperty) + "=" + commit});
					AddTargets(args, paths);
					return args;
				}, output);
				CommitOutcome outcome;
				if (ok) outcome.revision = CommittedRevision(output);
				else outcome.out_of_date = std::any_of(std::begin(kOutOfDateCodes), std::end(kOutOfDateCodes), [&](std::string_view code) { return Contains(output, code); });
				if (ok && !outcome.revision) throw MirrorError{"SVN accepted a commit but UAM could not read its revision; the diagnostic log has the reason."};
				return outcome;
			}

			/// The copy revision of an SVN branch UAM created for `branch` (its property or trailer), or 0.
			long long FindBranchCopy(const std::string& target, const std::string& branch)
			{
				std::string xml;
				if (!Svn(m_home, {"log", "--xml", "--with-all-revprops", "--stop-on-copy", "-r", "HEAD:0", "--", Peg(Url(target)) + "HEAD"}, xml)) return 0;
				const auto entries = XmlElements(xml, "logentry");
				if (entries.empty()) return 0;
				long long revision = 0;
				ParseRevision(XmlAttribute(entries.back().tag, "revision"), revision);
				const RevisionInfo info = ReadRevision(target, revision);
				const auto found = info.properties.find(std::string(kBranchProperty));
				const std::string recorded = found != info.properties.end() ? Trim(found->second) : TrailerValue(info.message, "UAM-Git-Branch: ");
				return recorded == branch ? revision : 0;
			}

			static void ValidateSvnPath(const std::string& path)
			{
				const std::string wrapped = "/" + path + "/";
				if (path.empty() || path.front() == '/' || path.back() == '/' || wrapped.find("//") != std::string::npos || wrapped.find("/./") != std::string::npos || wrapped.find("/../") != std::string::npos ||
				    std::any_of(path.begin(), path.end(), [](char ch) { return static_cast<unsigned char>(ch) < 32 || ch == 127 || ch == '\\'; }))
					throw MirrorError{"That SVN branch path is not one UAM can create."};
			}

			void Publish(const Checkout& checkout, const SvnGitPublishRequest& request, SvnGitPublishResult& result)
			{
				const std::string& source = checkout.svn_path;
				if (PathEntries(source).empty()) throw MirrorError{"Turn on SVN through Git for this workspace before publishing."};
				const std::string target = request.new_svn_path.empty() ? source : request.new_svn_path;
				Recover(target);
				Reconcile(source);
				SettleBridge(source);
				const std::string& branch = request.branch;
				if (!request.source_repository.empty()) FetchChatBranch(request.source_repository, branch, request.source);
				// A chat publishes from the commit the person or the card approved, fetched under a ref of that chat's own.
				const std::string source_ref = request.source.empty() ? "refs/heads/" + branch : request.source;
				const std::optional<std::string> tip = source_ref.empty() || source_ref.front() == '-' || branch.empty() || branch.front() == '-' ? std::nullopt : Tip(source_ref);
				if (!tip) throw MirrorError{"The branch " + branch + " is not in the mirror."};
				if (target != source) ValidateSvnPath(target);
				const bool attached = !PathEntries(target).empty();
				if (attached)
				{
					Reconcile(target);
					SettleBridge(target);
				}
				RequireNoJournal(target);
				const bool ask = SvnGitPublishNeedsApproval(request.approval);
				if (ask && !request.approve) throw MirrorError{"Publishing to SVN waits for your approval, so nothing was written."};
				result.svn_path = target;
				result.git_dir = m_git_dir;
				result.upstream_ref = Ref(target);

				std::string base;
				long long from_revision = 0;
				if (attached)
				{
					base = Tip(Ref(target)).value_or("");
					if (MergeBase(base, *tip) != base) throw MirrorError{branch + " does not contain the latest pulled SVN revision of " + DisplayPath(target) + "; rebase it onto the pulled revisions first."};
				}
				else
				{
					// #520's default in this mode: copy the revision the branch starts from (interim reading for David).
					base = MergeBase(Tip(Ref(source)).value_or(""), *tip);
					for (const auto& entry : PathEntries(source))
						if (!base.empty() && entry.commit == base) from_revision = entry.revision;
					if (from_revision == 0) throw MirrorError{branch + " does not start from a pulled SVN revision of " + DisplayPath(source) + "; rebase it onto the pulled revisions first."};
				}
				const std::vector<std::string> commits = Preflight(attached ? target : source, branch, *tip, base);
				// The approved identity is the exact commit list and the SVN path, decided here in the mirror under its lock and
				// before anything is written to SVN: refs and settings in a chat's own repository never decide it.
				std::vector<std::string> approved = commits;
				if (request.expected_commits)
				{
					// The whole list shown (the dialog, or the preview behind the card) must still be the branch's whole list; an
					// agent's card may then approve publishing only its first few.
					const bool matches = *request.expected_commits == commits && request.publish_first <= commits.size();
					if (matches && request.publish_first > 0) approved.resize(request.publish_first);
					else if (!matches)
					{
						result.changed = true;
						throw MirrorError{"The commits or the SVN path changed since they were shown, so nothing was published; review them again.",
						    "publish: " + std::to_string(request.expected_commits->size()) + " commits shown, " + std::to_string(commits.size()) + " on the branch"};
					}
				}
				if (request.expected_svn_path && *request.expected_svn_path != target)
				{
					result.changed = true;
					throw MirrorError{"The commits or the SVN path changed since they were shown, so nothing was published; review them again."};
				}
				if (attached)
				{
					long long changed = 0;
					std::string output;
					const bool read = Svn(m_home, {"info", "--show-item", "last-changed-revision", "--", Peg(Url(target))}, output);
					if (!read && PathMissing(output)) throw MirrorError{DisplayPath(target) + " is no longer in SVN, so nothing was published."};
					if (!read || !ParseRevision(output, changed)) throw MirrorError{"SVN refused a read the mirror needs; the diagnostic log has the reason."};
					if (changed > LastRevision(target)) throw MirrorError{"SVN has newer changes on " + DisplayPath(target) + "; pull them and rebase before publishing."};
				}
				else
				{
					std::string kind;
					long long copy_revision = 0;
					if (Svn(m_home, {"info", "--show-item", "kind", "--", Peg(Url(target))}, kind))
					{
						// A branch an interrupted publish already created is attached, never copied twice.
						copy_revision = FindBranchCopy(target, branch);
						if (copy_revision == 0) throw MirrorError{"SVN already has " + target + "; choose another branch name."};
					}
					else
					{
						const std::string message = request.copy_message.empty() ? "Create branch " + target + " from " + DisplayPath(source) + "@" + std::to_string(from_revision) : request.copy_message;
						if (ask && !request.approve(SvnGitPublishStep{true, target, source, from_revision, base, message}))
							throw MirrorError{"Creating " + target + " in SVN was not approved, so nothing was written."};
						const fs::path message_file = m_home / kPublishMessage;
						std::string output;
						const bool ok = CommitWithFallback(m_home, [&](bool property)
						{
							// A file, because Windows drops the line breaks in an argument and the trailer needs a line of its own.
							if (!WriteFileBytes(message_file, property ? message : message + "\nUAM-Git-Branch: " + branch)) throw MirrorError{"UAM could not write the SVN mirror's records."};
							std::vector<std::string> args{"copy", "-F", PathArgument(message_file), "--encoding", "UTF-8"};
							if (property) args.insert(args.end(), {"--with-revprop", std::string(kBranchProperty) + "=" + branch});
							args.insert(args.end(), {"--", Peg(Url(source)) + std::to_string(from_revision), Peg(Url(target))});
							return args;
						}, output);
						if (!ok) throw MirrorError{"SVN refused creating " + target + "; the diagnostic log has SVN's reason."};
						const auto revision = CommittedRevision(output);
						if (!revision) throw MirrorError{"SVN created " + target + " but UAM could not read its revision; the diagnostic log has the reason."};
						copy_revision = *revision;
					}
					result.copy_revision = copy_revision;
					Attach(target, copy_revision, base);
				}

				for (const auto& commit : approved)
				{
					const std::string parent = Tip(Ref(target)).value_or("");
					const std::string subject = Subject(commit);
					if (ask && !request.approve(SvnGitPublishStep{false, target, {}, 0, commit, Trim(GitOrThrow({"log", "-1", "--format=%B", commit}))}))
						throw MirrorError{"Publishing " + subject + " was not approved; it and the commits after it stay on the branch."};
					const long long base_revision = LastRevision(target);
					Json journal{{"path", target}, {"branch", branch}, {"commit", commit}, {"parent", parent}, {"base_rev", base_revision}, {"state", "publishing"}};
					if (const auto waiting = ReadJournal()) KeepUnpulledPublish(*waiting);
					WriteJournal(journal);
					std::vector<std::string> paths;
					try
					{
						paths = ApplyCommit(target, parent, commit);
					}
					catch (const MirrorError&)
					{
						const FinishStep undo(*this);
						ResetBridge(target, parent);
						WriteJournal(std::nullopt);
						throw;
					}
					catch (const std::exception&)
					{
						const FinishStep undo(*this);
						ResetBridge(target, parent);
						WriteJournal(std::nullopt);
						throw MirrorError{"Publishing " + subject + " failed; the diagnostic log has the reason."};
					}
					// From here a stop waits until this commit is recorded, then ends the publish before the next one.
					const FinishStep finish(*this);
					CommitOutcome outcome;
					try
					{
						outcome = CommitToSvn(target, commit, paths);
					}
					catch (const MirrorError& error)
					{
						if (error.stopped)
						{
							// The stop came before `svn commit` started, so SVN has nothing of this commit.
							ResetBridge(target, parent);
							WriteJournal(std::nullopt);
						}
						throw;
					}
					if (!outcome.revision && outcome.out_of_date)
					{
						// SVN refused the whole commit, which is atomic: nothing was written.
						ResetBridge(target, parent);
						WriteJournal(std::nullopt);
						throw MirrorError{"SVN has a newer change to a file in " + subject + "; pull, rebase and publish again."};
					}
					if (!outcome.revision)
					{
						// Any other failure (a dropped connection, a lost reply) may still have committed: the journal stays and
						// SVN's own record decides, as after a stop.
						try
						{
							Recover(target);
						}
						catch (const MirrorError& error)
						{
							throw MirrorError{"UAM could not confirm whether SVN recorded " + subject + "; it checks again before the next pull or publish.", error.detail};
						}
						const auto entries = RevisionMap();
						const auto landed = std::find_if(entries.begin(), entries.end(), [&](const RevisionMapEntry& entry) { return entry.published_from == commit; });
						if (landed != entries.end())
						{
							result.published.emplace_back(commit, landed->revision);
							if (Tip(Ref(target)) != commit) throw MirrorError{"SVN stored " + subject + " differently; rebase onto the pulled revisions and check it."};
							continue;
						}
						if (const auto waiting = ReadJournal(); waiting && waiting->value("commit", std::string{}) == commit)
						{
							result.published.emplace_back(commit, waiting->value("rev", 0LL));
							throw MirrorError{subject + " is in SVN, but SVN also has newer revisions from someone else; pull them, rebase and publish the rest."};
						}
						throw MirrorError{"SVN refused " + subject + "; the diagnostic log has SVN's reason."};
					}
					const long long revision = *outcome.revision;
					// SVN has it, whatever the steps that record it in the mirror do.
					result.published.emplace_back(commit, revision);
					// Publish never brings in anyone else's revision (David, 2026-11-23): one that landed first waits for a Pull,
					// which maps this commit's revision too.
					auto others = RevisionsOnPath(target, base_revision + 1, revision);
					others.erase(std::remove(others.begin(), others.end(), revision), others.end());
					if (!others.empty())
					{
						journal["state"] = "awaiting-pull";
						journal["rev"] = revision;
						WriteJournal(journal);
						throw MirrorError{subject + " is in SVN, but SVN also has newer revisions from someone else; pull them, rebase and publish the rest."};
					}
					PullPath(target, revision);
					WriteJournal(std::nullopt);
					if (Tip(Ref(target)) != commit) throw MirrorError{"SVN stored " + subject + " differently; rebase onto the pulled revisions and check it."};
				}
				// Everything is in SVN and recorded: a stop or failure here only leaves the rules to the next action.
				try
				{
					EnsureExcludes(target);
				}
				catch (const MirrorError&)
				{
				}
			}

			/// `all`: everything the path leaves out, not only what this call came across for the first time.
			SvnGitMirrorResult Result(const std::string& svn_path, bool all = false)
			{
				SvnGitMirrorResult result;
				result.ok = true;
				result.git_dir = m_git_dir;
				result.svn_path = svn_path;
				result.upstream_ref = Ref(svn_path);
				Json state = State();
				const auto found = state["paths"].find(svn_path);
				result.revision = found == state["paths"].end() ? -1 : found->value("last_rev", -1LL);
				result.externals_skipped = found != state["paths"].end() && found->value("externals", false);
				if (all)
					for (const auto& [path, revision] : LeftOutPaths(state, svn_path)) m_left_out[svn_path.empty() ? path : svn_path + "/" + path] = revision;
				if (const auto untold = state.find(kUntoldLeftOut); untold != state.end() && untold->is_object())
				{
					for (const auto& [path, revision] : untold->items())
						if (revision.is_number_integer()) m_left_out[path] = revision.get<long long>();
					state.erase(kUntoldLeftOut);
					SaveState(state);
				}
				for (const auto& [path, revision] : m_left_out) result.left_out.push_back({path, revision});
				result.warning = LeftOutWarning(result.left_out);
				if (m_gone_after) result.warning = DisplayPath(svn_path) + " is no longer in SVN; its last revision there is r" + std::to_string(*m_gone_after) + "." + (result.warning.empty() ? "" : " ") + result.warning;
				return result;
			}

		  private:
			const SvnGitMirrorScope& m_scope;
			const SvnGitMirrorRunner m_run;
			Checkout m_checkout;
			fs::path m_home, m_git_dir;
			std::map<std::string, std::string> m_auto_props, m_upstream_refs;
			/// Repository-relative paths this call left out for the first time, with the revision each was met in.
			std::map<std::string, long long> m_left_out;
			/// The last revision of a path a Pull found deleted from SVN.
			std::optional<long long> m_gone_after;
			bool m_finishing_step = false;
		};

		template <typename Result = SvnGitMirrorResult, typename Operation> Result Guarded(const SvnGitMirrorScope& scope, const SvnGitMirrorRunner& run, Operation operation)
		{
			try
			{
				Mirror mirror(scope, run);
				const Checkout checkout = mirror.Identify();
				const fs::path home = SvnGitMirrorDirectory(scope.data_root, checkout.root_url, checkout.uuid);
				MirrorLock lock(uam::paths::Utf8PathString(home), home / "lock");
				if (!lock.Held()) throw MirrorError{"Another SVN mirror action is running for this repository; try again when it has finished."};
				mirror.Bind(checkout);
				return operation(mirror, checkout);
			}
			catch (const MirrorError& error)
			{
				Result result;
				result.error = error.message;
				result.diagnostic = error.detail;
				result.stopped = error.stopped;
				return result;
			}
			catch (const std::exception& error)
			{
				Result result;
				result.error = "The SVN mirror action failed; the diagnostic log has the reason.";
				result.diagnostic = "unexpected error";
				return result;
			}
		}
	}

	std::string SvnIgnorePatternToGitExclude(std::string_view folder, std::string_view raw, bool recursive)
	{
		std::string pattern(raw);
		if (pattern.empty() || pattern.find('/') != std::string::npos) return {};
		if (pattern.front() == '#' || pattern.front() == '!') pattern.insert(pattern.begin(), '\\');
		// Spaces around a pattern belong to it in SVN; Git drops the ones at the end unless each is escaped.
		const std::size_t text_end = pattern.find_last_not_of(' ') + 1;
		std::string spaces;
		for (std::size_t index = text_end; index < pattern.size(); ++index) spaces += "\\ ";
		pattern.replace(text_end, std::string::npos, spaces);
		const std::string prefix = folder.empty() ? std::string{} : "/" + GlobEscape(folder);
		if (recursive) return folder.empty() ? pattern : prefix + "/**/" + pattern;
		return prefix + "/" + pattern;
	}

	std::vector<std::string> SvnIgnoreRulesAsGitExcludes(const fs::path& working_copy, const fs::path& svn_config, const std::function<std::string(std::vector<std::string>)>& propget)
	{
		std::vector<std::string> lines;
		std::set<std::string> seen;
		const auto add = [&](const std::string& folder, const std::string& value, const bool recursive)
		{
			// One pattern per line, as SVN reads these properties; "*.o *.a" on one line is a single name to it.
			for (const auto& pattern : SplitLines(value))
				if (std::string line = SvnIgnorePatternToGitExclude(folder, pattern, recursive); !line.empty() && seen.insert(line).second) lines.push_back(std::move(line));
		};
		for (const auto& pattern : ClientGlobalIgnores(svn_config)) add("", pattern, true);
		// Values set on folders above the working copy's root apply to all of it.
		const std::string inherited = propget({"propget", "--show-inherited-props", "--xml", "svn:global-ignores", "--", "."});
		for (const auto& target : XmlElements(inherited, "target"))
			for (const auto& value : XmlElements(target.body, "inherited_property")) add("", XmlText(value.body), true);
		for (const auto& [property, recursive] : {std::pair<std::string, bool>{"svn:ignore", false}, {"svn:global-ignores", true}})
		{
			const std::string xml = propget({"propget", "-R", "--xml", property, "--", "."});
			for (const auto& target : XmlElements(xml, "target"))
				for (const auto& found : XmlElements(target.body, "property"))
					if (XmlAttribute(found.tag, "name") == property) add(SvnNameBelow(working_copy, XmlAttribute(target.tag, "path")), XmlText(found.body), recursive);
		}
		return lines;
	}

	std::string SvnPathToGitRef(std::string_view prefix, std::string_view svn_path, const bool apart)
	{
		std::string ref(prefix);
		if (svn_path.empty()) return ref + "/%2F";
		std::size_t start = 0;
		while (start <= svn_path.size())
		{
			const std::size_t end = std::min(svn_path.find('/', start), svn_path.size());
			const std::string name = PercentEncode(svn_path.substr(start, end - start), false);
			ref += "/" + (!apart ? name : end < svn_path.size() ? name + "%2F" : "%2F" + name);
			start = end + 1;
		}
		return ref;
	}

	fs::path SvnGitMirrorDirectory(const fs::path& data_root, std::string_view root_url, std::string_view uuid)
	{
		return data_root / "svn-mirrors" / HashName(NormalizedRootUrl(root_url) + "\n" + std::string(uuid));
	}

	SvnGitMirrorResult OpenSvnGitMirror(const SvnGitMirrorScope& scope, const SvnGitMirrorRunner& run)
	{
		return Guarded(scope, run, [](Mirror& mirror, const Checkout& checkout)
		{
			const std::string& path = checkout.svn_path;
			mirror.Reconcile(path);
			std::string start;
			if (mirror.PathEntries(path).empty()) start = mirror.Attach(path, checkout.revision);
			else
			{
				mirror.SettleBridge(path, true);
				start = mirror.WorkspaceStart(path, checkout.revision);
				mirror.WriteExcludes(path);
			}
			SvnGitMirrorResult result = mirror.Result(path, true);
			result.start_commit = start;
			return result;
		});
	}

	SvnGitMirrorResult PullSvnGitMirror(const SvnGitMirrorScope& scope, const SvnGitMirrorRunner& run)
	{
		return Guarded(scope, run, [](Mirror& mirror, const Checkout& checkout)
		{
			const std::string& path = checkout.svn_path;
			if (mirror.PathEntries(path).empty()) throw MirrorError{"Turn on SVN through Git for this workspace before pulling."};
			// An interrupted publish is settled from SVN's own record before anything else moves.
			mirror.Recover(path);
			mirror.Reconcile(path);
			const auto imported = mirror.PullPath(path);
			mirror.WriteExcludes(path);
			SvnGitMirrorResult result = mirror.Result(path);
			result.imported = imported;
			return result;
		});
	}

	bool SvnGitPublishNeedsApproval(const SvnGitPublishApproval& approval)
	{
		return approval.requester == SvnGitMirrorRequester::Agent && !approval.yolo && !approval.remote_commit_override;
	}

	SvnGitPublishResult PublishSvnGitBranch(const SvnGitMirrorScope& scope, const SvnGitPublishRequest& request, const SvnGitMirrorRunner& run)
	{
		// Revisions already in SVN stay reported when a later step stops the publish.
		SvnGitPublishResult progress;
		SvnGitPublishResult result = Guarded<SvnGitPublishResult>(scope, run, [&](Mirror& mirror, const Checkout& checkout)
		{
			mirror.Publish(checkout, request, progress);
			progress.ok = true;
			progress.revision = mirror.LastRevision(progress.svn_path);
			return progress;
		});
		if (!result.ok)
		{
			result.published = progress.published;
			result.copy_revision = progress.copy_revision;
			result.changed = progress.changed;
			result.svn_path = progress.svn_path;
			result.git_dir = progress.git_dir;
			result.upstream_ref = progress.upstream_ref;
		}
		return result;
	}

	// ----- Chats on the mirror: each chat's own repository is a shared clone of the mirror.

	namespace
	{
		/// Git in `directory` (argv only, no repository configuration hooks), throwing one worded line on failure.
		std::string ChatGit(const SvnGitMirrorRunner& run, const fs::path& directory, std::vector<std::string> args, const std::stop_token& stop = {})
		{
			std::string output;
			const std::string step = args.empty() ? std::string{} : args.front();
			args.insert(args.begin(), "--literal-pathspecs");
			if (!run(SvnGitMirrorCommand{true, directory, std::move(args), {}, false, 0, stop}, output))
			{
				if (stop.stop_requested()) throw StoppedError();
				throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason.", Detail("git", step, output)};
			}
			return output;
		}

		std::string Utf8(const fs::path& path) { return uam::paths::Utf8PathString(path); }

		/// The ignore rules of the chat's own SVN path become the chat repository's, shared by its worktree. A mirror from
		/// before each path had its own file gains one with its next Pull; until then `fallback`, when given, is copied.
		void CopyExcludes(const fs::path& mirror_git_dir, const std::string& svn_path, const fs::path& repository, const fs::path& fallback = {})
		{
			std::string text;
			if (!ReadFileBytes(Mirror::ExcludeFile(mirror_git_dir.parent_path(), svn_path), text) && (fallback.empty() || !ReadFileBytes(fallback, text))) return;
			std::error_code error;
			fs::create_directories(repository / ".git" / "info", error);
			const fs::path exclude = repository / ".git" / "info" / "exclude";
			text = WithSvnExceptionList(std::move(text));
			// What a person or agent added below the list stays when a Pull or Publish brings SVN's current rules.
			if (std::string before; ReadFileBytes(exclude, before))
				if (const std::size_t end = before.find(std::string(kSvnExceptionsEnd) + "\n"); end != std::string::npos) text += before.substr(end + kSvnExceptionsEnd.size() + 1);
			ReplaceFile(exclude, text);
		}

		/// Removes the locks a Pull's own fetch left in the chat repository when it was killed; Git refuses that ref for good
		/// otherwise. Git holds such a lock for moments, so one a minute old has no owner. The chat's other locks stay.
		void RemoveStaleRemoteRefLocks(const fs::path& repository)
		{
			for (const char* remote : {"svn", "svn-start"})
			{
				std::vector<fs::path> locks;
				std::error_code error;
				for (fs::recursive_directory_iterator files(repository / ".git" / "refs" / "remotes" / remote, error), end; !error && files != end; files.increment(error))
				{
					std::error_code file_error;
					if (files->path().extension() != ".lock" || !fs::is_regular_file(files->symlink_status(file_error))) continue;
					const auto written = fs::last_write_time(files->path(), file_error);
					if (!file_error && fs::file_time_type::clock::now() - written > std::chrono::minutes(1)) locks.push_back(files->path());
				}
				for (const auto& lock : locks) fs::remove(lock, error);
			}
		}

		template <typename Result, typename Operation> Result ChatGuarded(Operation operation)
		{
			try
			{
				return operation();
			}
			catch (const MirrorError& error)
			{
				Result result;
				result.error = error.message;
				result.diagnostic = error.detail;
				result.stopped = error.stopped;
				return result;
			}
			catch (const std::exception& error)
			{
				Result result;
				result.error = "The SVN mirror action failed; the diagnostic log has the reason.";
				result.diagnostic = "unexpected error";
				return result;
			}
		}
	}

	namespace
	{
		/// The chat repository's note of the upstream ref it was made on.
		constexpr const char* kChatUpstreamKey = "uam.svnUpstream";

		/// `scope` for a chat: on the SVN path the chat was made on. Chats from before that was noted follow their branch's
		/// Git upstream, which was set when they were made; without either, the checkout's own path stays.
		SvnGitMirrorScope ChatScope(SvnGitMirrorScope scope, const fs::path& repository, const std::string& branch, const SvnGitMirrorRunner& run)
		{
			const std::string prefix = std::string(kUpstreamPrefix) + "/";
			for (const std::string& key : {std::string(kChatUpstreamKey), "branch." + branch + ".merge"})
			{
				std::string ref;
				if (repository.empty() || !run(SvnGitMirrorCommand{true, repository, {"config", "--local", "--get", key}, {}, false, 0, scope.stop}, ref)) continue;
				ref = Trim(ref);
				if (!ref.starts_with(prefix)) continue;
				// An encoded slash only marks the repository root or a ref apart, so runs of slashes count as one.
				std::string path;
				for (const char ch : PercentDecode(ref.substr(prefix.size())))
					if (ch != '/' || (!path.empty() && path.back() != '/')) path.push_back(ch);
				if (SvnPathToGitRef(kUpstreamPrefix, path) != ref && SvnPathToGitRef(kUpstreamPrefix, path, true) != ref) continue;
				scope.svn_path = path;
				break;
			}
			return scope;
		}
	}

	namespace
	{
		/// `repository` as a shared clone of the mirror for a chat on `upstream_ref`. It keeps the mirror as its remote `svn`,
		/// whose fetch brings the upstream and start refs, never branches.
		void CloneMirrorForChat(const SvnGitMirrorRunner& run, const fs::path& mirror_git, const std::string& upstream_ref, const fs::path& repository)
		{
			ChatGit(run, repository.parent_path(), {"clone", "--shared", "--no-checkout", "-q", "-o", "svn", "--", Utf8(mirror_git), Utf8(repository)});
			ChatGit(run, repository, {"config", "remote.svn.fetch", "+refs/uam-svn/upstream/*:refs/remotes/svn/*"});
			ChatGit(run, repository, {"config", "--add", "remote.svn.fetch", "+refs/uam-svn/start/*:refs/remotes/svn-start/*"});
			ChatGit(run, repository, {"config", "core.autocrlf", "false"});
			ChatGit(run, repository, {"config", "core.symlinks", "true"});
			ChatGit(run, repository, {"config", "user.email", "uam@local.invalid"});
			ChatGit(run, repository, {"config", "user.name", "UAM"});
			ChatGit(run, repository, {"config", kChatUpstreamKey, upstream_ref});
			ChatGit(run, repository, {"fetch", "-q", "svn"});
			WriteExactAttributes(repository / ".git");
		}
	}

	std::string SvnGitMirrorRemoteRef(std::string_view upstream_ref) { return "refs/remotes/" + SvnGitMirrorUpstreamName(upstream_ref); }

	std::string SvnGitMirrorUpstreamName(std::string_view upstream_ref) { return upstream_ref.starts_with(kUpstreamPrefix) ? "svn" + std::string(upstream_ref.substr(kUpstreamPrefix.size())) : std::string{}; }

	fs::path SvnGitMirrorChatRepositoryOf(const fs::path& worktree, const SvnGitMirrorRunner& run)
	{
		std::string output;
		if (worktree.empty() || !run(SvnGitMirrorCommand{true, worktree, {"rev-parse", "--path-format=absolute", "--git-common-dir"}}, output)) return {};
		const fs::path common = uam::paths::PathFromUtf8(Trim(output)).lexically_normal();
		return common.filename() == ".git" ? common.parent_path() : fs::path{};
	}

	SvnGitMirrorChatRepository CreateSvnGitMirrorChatRepository(const SvnGitMirrorScope& scope, const fs::path& repository, const SvnGitMirrorRunner& run)
	{
		const SvnGitMirrorResult mirror = OpenSvnGitMirror(scope, run);
		SvnGitMirrorChatRepository created;
		static_cast<SvnGitMirrorResult&>(created) = mirror;
		if (!mirror.ok) return created;
		created.ok = false;
		return ChatGuarded<SvnGitMirrorChatRepository>([&]()
		{
			CloneMirrorForChat(run, mirror.git_dir, mirror.upstream_ref, repository);
			CopyExcludes(mirror.git_dir, mirror.svn_path, repository);
			created.ok = true;
			created.upstream_remote_ref = SvnGitMirrorRemoteRef(mirror.upstream_ref);
			return created;
		});
	}

	SvnGitMirrorChatRepository BranchSvnGitMirrorChatRepository(const SvnGitMirrorScope& workspace, const fs::path& parent, const std::string& parent_branch, const std::string& checkpoint,
	    const fs::path& repository, const SvnGitMirrorRunner& run)
	{
		return ChatGuarded<SvnGitMirrorChatRepository>([&]()
		{
			const fs::path mirror_git = SvnGitMirrorOfChatRepository({workspace.data_root}, parent, run);
			if (mirror_git.empty()) throw MirrorError{"This chat does not work through the SVN mirror."};
			const SvnGitMirrorScope scope = ChatScope(workspace, parent, parent_branch, run);
			SvnGitMirrorChatRepository created;
			created.git_dir = mirror_git;
			Mirror reader(scope, run);
			created.svn_path = scope.svn_path ? *scope.svn_path : reader.Identify().svn_path;
			reader.Locate(mirror_git);
			created.upstream_ref = reader.Ref(created.svn_path);
			created.upstream_remote_ref = SvnGitMirrorRemoteRef(created.upstream_ref);
			created.start_commit = checkpoint;
			CloneMirrorForChat(run, mirror_git, created.upstream_ref, repository);
			CopyExcludes(mirror_git, created.svn_path, repository, parent / ".git" / "info" / "exclude");
			// Any commit of the parent chat, whether or not a branch still names it; protocol 2 serves a commit by its id.
			ChatGit(run, repository, {"-c", "protocol.version=2", "fetch", "-q", "--no-tags", "--", Utf8(parent), checkpoint});
			created.ok = true;
			return created;
		});
	}

	fs::path SvnGitMirrorOfChatRepository(const AppPathsForMirror& paths, const fs::path& repository, const SvnGitMirrorRunner& run)
	{
		std::string output;
		if (!run(SvnGitMirrorCommand{true, repository, {"config", "--get", "remote.svn.url"}}, output)) return {};
		const fs::path mirror = uam::paths::PathFromUtf8(Trim(output)).lexically_normal();
		const fs::path mirrors = (paths.data_root / "svn-mirrors").lexically_normal();
		const fs::path relative = mirror.lexically_relative(mirrors);
		// Only a mirror UAM owns: <data-root>/svn-mirrors/<hash>/mirror.git.
		if (relative.empty() || relative.begin() == relative.end() || *relative.begin() == ".." || mirror.filename() != "mirror.git") return {};
		return mirror;
	}

	bool SvnGitMirrorPublished(const AppPathsForMirror& paths, const fs::path& repository, const std::vector<std::string>& commits, const SvnGitMirrorRunner& run)
	{
		const fs::path mirror = SvnGitMirrorOfChatRepository(paths, repository, run);
		if (mirror.empty()) return false;
		const auto records = [&](const char* file, const char* key)
		{
			std::string text;
			if (!ReadFileBytes(mirror.parent_path() / file, text)) return false;
			std::istringstream lines(text);
			for (std::string line; std::getline(lines, line);)
			{
				const Json value = Json::parse(line, nullptr, false);
				if (value.is_object() && value.contains(key) && value[key].is_string() && std::ranges::find(commits, value[key].get<std::string>()) != commits.end()) return true;
			}
			return false;
		};
		const auto unpulled = [&]()
		{
			std::string text;
			const Json state = ReadFileBytes(mirror.parent_path() / kStateFile, text) ? Json::parse(text, nullptr, false) : Json();
			if (!state.is_object() || !state.contains("paths") || !state["paths"].is_object()) return false;
			for (const auto& path : state["paths"])
				if (path.is_object() && path.contains(kUnpulledPublishes) && path[kUnpulledPublishes].is_array() &&
				    std::ranges::any_of(path[kUnpulledPublishes], [&](const Json& commit) { return commit.is_string() && std::ranges::find(commits, commit.get<std::string>()) != commits.end(); })) return true;
			return false;
		};
		// In the order a commit moves through these files, so one moving meanwhile is still found.
		return records(kPublishJournalFile, "commit") || unpulled() || records(kRevisionMapFile, "published_from");
	}

	bool RefreshSvnGitMirrorChatRepository(const fs::path& repository, const std::optional<std::string>& svn_path, const SvnGitMirrorRunner& run, std::string& error)
	{
		const auto refreshed = ChatGuarded<SvnGitMirrorResult>([&]()
		{
			RemoveStaleRemoteRefLocks(repository);
			// Before the fetch, so a chat made before UAM wrote them has them from its next Pull or Publish on.
			WriteExactAttributes(repository / ".git");
			ChatGit(run, repository, {"fetch", "-q", "--prune", "svn"});
			std::string url;
			if (svn_path && run(SvnGitMirrorCommand{true, repository, {"config", "--get", "remote.svn.url"}}, url)) CopyExcludes(uam::paths::PathFromUtf8(Trim(url)), *svn_path, repository);
			SvnGitMirrorResult result;
			result.ok = true;
			return result;
		});
		error = refreshed.error;
		return refreshed.ok;
	}

	SvnGitMirrorChatState ReadSvnGitMirrorChatState(const SvnGitMirrorScope& workspace, const fs::path& repository, const std::string& branch, const SvnGitMirrorRunner& run)
	{
		// Without the mirror's lock, so a panel refresh never blocks or fails a Pull or Publish: it reads the person's
		// checkout through `svn info`, the mirror's state file and refs and the chat repository's branch, and changes no ref
		// or file of either; the mirror only gains the branch's commits, which Publish would bring in anyway, and a chat made
		// before UAM turned Git's content conversions off gets that rule in its own Git folder.
		return ChatGuarded<SvnGitMirrorChatState>([&]()
		{
			SvnGitMirrorChatState state;
			const fs::path mirror_git = SvnGitMirrorOfChatRepository({workspace.data_root}, repository, run);
			if (mirror_git.empty()) { state.ok = true; return state; }
			const SvnGitMirrorScope scope = ChatScope(workspace, repository, branch, run);
			Mirror reader(scope, run);
			const Checkout checkout = reader.Identify();
			reader.Locate(checkout);
			const fs::path home = SvnGitMirrorDirectory(scope.data_root, checkout.root_url, checkout.uuid);
			if ((home / "mirror.git").lexically_normal() != mirror_git) throw MirrorError{"This chat's SVN mirror is not the one for its workspace's repository."};
			state.mirror = true;
			state.git_dir = mirror_git;
			try
			{
				WriteExactAttributes(repository / ".git");
			}
			catch (const MirrorError&)
			{
				// The next Pull or Publish writes it, or says that it cannot.
			}
			state.svn_path = checkout.svn_path;
			state.branch = branch;
			state.upstream_ref = reader.Ref(checkout.svn_path);
			std::string text;
			const Json records = ReadFileBytes(home / kStateFile, text) ? Json::parse(text, nullptr, false) : Json();
			if (records.is_object() && records.contains("paths") && records["paths"].is_object() && records["paths"].contains(checkout.svn_path) && records["paths"][checkout.svn_path].is_object())
			{
				state.revision = records["paths"][checkout.svn_path].value("last_rev", 0LL);
				for (const auto& [path, revision] : Mirror::LeftOutPaths(records, checkout.svn_path)) state.left_out.push_back({checkout.svn_path.empty() ? path : checkout.svn_path + "/" + path, revision});
			}
			// The list is taken against the mirror's own upstream commit, never the chat repository's remote ref, and the
			// commits are read in the mirror, exactly as they will be published. The fetch moves no ref, so it needs no lock.
			const auto upstream = reader.Tip(state.upstream_ref);
			if (!upstream) throw MirrorError{"The mirror has no revisions of this path yet; pull from SVN first."};
			const std::string tip = Trim(ChatGit(run, repository, {"rev-parse", "--verify", "refs/heads/" + branch}, scope.stop));
			reader.FetchChatBranch(repository, branch);
			std::string output;
			if (!reader.Git(home, {"--git-dir=" + Utf8(mirror_git), "merge-base", "--is-ancestor", *upstream, tip}, output))
			{
				if (!Trim(output).empty()) throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason.", Detail("git", "merge-base", output)};
				// A chat started from its own start commit (its checkout was newer than the mirror), or behind a rewrite.
				state.rebase_required = true;
				state.rebase_command = reader.RebaseCommand(state.upstream_ref, tip);
				state.ok = true;
				return state;
			}
			std::istringstream commits(reader.GitOrThrow({"rev-list", "--reverse", "--topo-order", *upstream + ".." + tip}));
			for (std::string commit; std::getline(commits, commit);)
			{
				commit = Trim(commit);
				if (commit.empty()) continue;
				SvnGitMirrorChatCommit entry;
				entry.commit = commit;
				entry.subject = Trim(reader.GitOrThrow({"log", "-1", "--format=%s", commit}));
				std::istringstream files(reader.GitOrThrow({"diff-tree", "--no-commit-id", "--name-only", "-z", "-r", "--root", commit}));
				for (std::string file; std::getline(files, file, '\0');)
					if (!file.empty()) entry.files.push_back(std::move(file));
				state.commits.push_back(std::move(entry));
			}
			state.ok = true;
			return state;
		});
	}

	SvnGitMirrorResult PullSvnGitMirrorChat(const SvnGitMirrorScope& scope, const fs::path& repository, const std::string& branch, const SvnGitMirrorRunner& run)
	{
		SvnGitMirrorResult pulled = PullSvnGitMirror(ChatScope(scope, repository, branch, run), run);
		if (!pulled.ok) return pulled;
		// The chat sees the new revisions as remote-tracking refs only; its branch and files stay as they are.
		std::string error;
		if (!repository.empty() && !RefreshSvnGitMirrorChatRepository(repository, pulled.svn_path, run, error))
		{
			pulled.ok = false;
			pulled.error = "Pulled from SVN, but the chat could not see the new revisions yet; pull again.";
			if (!pulled.warning.empty()) pulled.error += " " + pulled.warning;
			pulled.diagnostic = error;
		}
		return pulled;
	}

	SvnGitPublishResult PublishSvnGitMirrorChat(const SvnGitMirrorScope& scope, const fs::path& repository, const std::string& chat_id, const std::string& branch,
	    const std::vector<std::string>& expected, const std::string& expected_svn_path, SvnGitPublishRequest request, const SvnGitMirrorRunner& run)
	{
		SvnGitPublishResult result;
		const fs::path mirror_git = SvnGitMirrorOfChatRepository({scope.data_root}, repository, run);
		if (mirror_git.empty())
		{
			result.error = "This chat does not work through the SVN mirror.";
			return result;
		}
		if (expected.empty() || chat_id.empty())
		{
			result.error = "Choose the commits to publish.";
			return result;
		}
		request.branch = branch;
		// The chat's branch goes into the mirror under a ref of this chat's own, so two chats with the same branch name never
		// see each other's commits; the mirror then lists it from there and compares it with what was approved.
		request.source_repository = repository;
		request.source = SvnPathToGitRef("refs/uam-svn/chats", chat_id);
		request.expected_commits = expected;
		request.expected_svn_path = expected_svn_path;
		const SvnGitMirrorScope chat_scope = ChatScope(scope, repository, branch, run);
		result = PublishSvnGitBranch(chat_scope, request, run);
		// Without a note of the chat's path, the publish knows it once it got as far as the checks.
		std::optional<std::string> svn_path = chat_scope.svn_path;
		if (!svn_path && !result.upstream_ref.empty()) svn_path = result.svn_path;
		std::string error;
		RefreshSvnGitMirrorChatRepository(repository, svn_path, run, error);
		return result;
	}

	bool ContractSvnKeywords(std::string& text, const std::string& keywords)
	{
		return ContractKeywordText(text, keywords);
	}
}
