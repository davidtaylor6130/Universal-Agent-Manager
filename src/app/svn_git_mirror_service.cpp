#include "app/svn_git_mirror_service.h"

#include "common/paths/path_utils.h"
#include "common/platform/svn_git_mirror_platform.h"
#include "common/utils/hash_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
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
		constexpr std::string_view kStartPrefix = "refs/uam-svn/start";
		constexpr std::size_t kArgumentChunk = 200;

		/// One plain line for the person; SVN's and Git's own output stays in the diagnostic log.
		struct MirrorError
		{
			std::string message;
			/// For the diagnostic log only: which step refused and svn's or Git's first line, never shown to the person.
			std::string detail = {};
		};

		std::string FirstLine(std::string_view text)
		{
			std::string line(text.substr(0, std::min(text.find('\n'), text.size())));
			if (line.size() > 300) line.resize(300);
			while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
			return line;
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

		std::string SlashPath(std::string text)
		{
			std::replace(text.begin(), text.end(), '\\', '/');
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

		/// svn's errors for a working copy an interrupted svn left locked or unfinished; `svn cleanup` clears them.
		bool NeedsCleanup(const std::string& error)
		{
			return error.find("E155004") != std::string::npos || error.find("E155037") != std::string::npos || error.find("E155032") != std::string::npos || error.find("E200033") != std::string::npos;
		}

		class Mirror
		{
		  public:
			Mirror(const SvnGitMirrorScope& scope, const SvnGitMirrorRunner& run) : m_scope(scope), m_run(run) {}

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
				return checkout;
			}

			/// Binds the mirror for the checkout's repository, creating the bare repository on first use. The settings that
			/// keep Git from rewriting content are applied every time, in case something changed them.
			void Bind(const Checkout& checkout)
			{
				m_checkout = checkout;
				m_home = SvnGitMirrorDirectory(m_scope.data_root, checkout.root_url, checkout.uuid);
				m_git_dir = m_home / "mirror.git";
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
				if (!fs::exists(StatePath(), error)) ReplaceFile(StatePath(), Json{{"paths", Json::object()}}.dump(1));
			}

			// ----- Paths of the mirror.

			fs::path StatePath() const { return m_home / "state.json"; }
			fs::path RevisionMapPath() const { return m_home / "revmap.jsonl"; }
			fs::path JournalPath() const { return m_home / "publish-journal.json"; }
			fs::path Bridge(const std::string& svn_path) const { return m_home / "bridges" / HashName(svn_path); }
			fs::path Index(const std::string& svn_path) const { return m_home / ("index-" + HashName(svn_path)); }
			/// Present while the bridge is being moved between revisions; a later operation that finds it restages in full.
			fs::path MovingMarker(const std::string& svn_path) const { return m_home / ("moving-" + HashName(svn_path)); }
			std::string Ref(const std::string& svn_path) const { return SvnPathToGitRef(kUpstreamPrefix, svn_path); }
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

			bool Svn(const fs::path& directory, std::vector<std::string> args, std::string& output, bool long_running = false)
			{
				std::vector<std::string> argv{args.front(), "--non-interactive"};
				if (!m_scope.svn_config.empty())
				{
					argv.push_back("--config-dir");
					argv.push_back(PathArgument(m_scope.svn_config));
				}
				argv.insert(argv.end(), args.begin() + 1, args.end());
				ThrowIfStopped();
				return m_run(SvnGitMirrorCommand{false, directory, std::move(argv), {}, long_running, long_running ? m_scope.inactivity_timeout_ms : 0, m_scope.stop}, output);
			}

			/// A stopped action ends with one line; whatever it left in the bridge is cleaned up by the next one.
			void ThrowIfStopped() const
			{
				if (m_scope.stop.stop_requested()) throw MirrorError{"The SVN mirror action was stopped; the next one tidies up after it."};
			}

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
				throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", "svn " + args.front() + ": " + FirstLine(output)};
			}

			bool Git(const fs::path& directory, std::vector<std::string> args, std::string& output, std::vector<std::pair<std::string, std::string>> environment = {})
			{
				std::vector<std::string> argv{"--literal-pathspecs"};
				argv.insert(argv.end(), args.begin(), args.end());
				ThrowIfStopped();
				return m_run(SvnGitMirrorCommand{true, directory, std::move(argv), std::move(environment), false, 0, m_scope.stop}, output);
			}

			/// Git against the bare mirror only (refs, objects, configuration).
			std::string GitOrThrow(std::vector<std::string> args, std::vector<std::pair<std::string, std::string>> environment = {})
			{
				std::string output;
				args.insert(args.begin(), "--git-dir=" + PathArgument(m_git_dir));
				const std::string step = args.size() > 1 ? args[1] : std::string{};
				if (!Git(m_home, std::move(args), output, std::move(environment))) throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason.", "git " + step + ": " + FirstLine(output)};
				return output;
			}

			/// Git with the bridge as work tree and the bridge's own index.
			std::string BridgeGit(const std::string& svn_path, std::vector<std::string> args)
			{
				std::string output;
				const std::string step = args.empty() ? std::string{} : args.front();
				args.insert(args.begin(), {"--git-dir=" + PathArgument(m_git_dir), "--work-tree=" + PathArgument(Bridge(svn_path))});
				if (!Git(Bridge(svn_path), std::move(args), output, {{"GIT_INDEX_FILE", PathArgument(Index(svn_path))}}))
					throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason.", "git " + step + ": " + FirstLine(output)};
				return output;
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

			/// Paths below the bridge, relative and with forward slashes, from svn's absolute or relative names. svn makes a
			/// relative target absolute from its resolved working folder (`/private/var` for `/var` on macOS).
			std::string BridgeRelative(const std::string& svn_path, const std::string& name)
			{
				std::string path = SlashPath(name);
				std::error_code error;
				const fs::path resolved = fs::weakly_canonical(Bridge(svn_path), error);
				for (const fs::path& bridge_path : {Bridge(svn_path), error ? Bridge(svn_path) : resolved})
				{
					const std::string bridge = SlashPath(PathArgument(bridge_path));
					if (path == bridge) return {};
					if (path.starts_with(bridge + "/")) return path.substr(bridge.size() + 1);
				}
				return path;
			}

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
			/// not match (an unknown or custom keyword, or literal keyword-like text) is fetched with `svn cat`.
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
					if (!ReadFileBytes(file, text)) throw MirrorError{"UAM could not stage an SVN file in the mirror."};
					original = text;
					paths.push_back(path);
					if (!ContractKeywordText(text, keywords)) unknown.insert(path);
					else if (text != original && !WriteFileBytes(file, text)) throw MirrorError{"UAM could not stage an SVN file in the mirror."};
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
					for (const auto& entry : XmlElements(SvnOrThrow(Bridge(svn_path), std::move(args)), "entry"))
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
						if (!WriteFileBytes(file, stored)) throw MirrorError{"UAM could not stage an SVN file in the mirror."};
					}
				}
			}

			/// Stages the files' bytes exactly as they are on disk: no attributes, line-ending conversion or filters, which a
			/// committed `.gitattributes` would otherwise apply.
			void AddToIndex(const std::string& svn_path, const std::vector<std::string>& files)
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
							if (!WriteFileBytes(target_file, PathArgument(fs::read_symlink(file, error)))) throw MirrorError{"UAM could not stage an SVN file in the mirror."};
							modes.push_back("120000");
							batch.push_back(PathArgument(target_file));
							flush();
							continue;
						}
						modes.push_back((status.permissions() & fs::perms::owner_exec) != fs::perms::none ? "100755" : "100644");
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

			/// The index holds exactly SVN's versioned files of the bridge; returns the tree.
			std::string StageWholeTree(const std::string& svn_path)
			{
				ContractKeywords(svn_path);
				BridgeGit(svn_path, {"read-tree", "--empty"});
				AddToIndex(svn_path, VersionedFiles(svn_path));
				return Trim(BridgeGit(svn_path, {"write-tree"}));
			}

			/// svn:ignore, svn:global-ignores (own and inherited) and the client's list as `info/exclude`, which every
			/// worktree of the mirror shares and which is never published. Also records whether the path has externals.
			void WriteExcludes(const std::string& svn_path)
			{
				std::vector<std::string> lines{"# Written by UAM from SVN's ignore rules; change them in SVN, not here.", ".svn/"};
				for (const auto& pattern : ClientGlobalIgnores(m_scope.svn_config))
					if (auto line = SvnIgnorePatternToGitExclude("", pattern, true); !line.empty()) lines.push_back(std::move(line));
				// Values set on folders above the mirrored path apply to all of it.
				const std::string inherited = Propget(Bridge(svn_path), {"propget", "--show-inherited-props", "--xml", "svn:global-ignores", "--", "."});
				for (const auto& target : XmlElements(inherited, "target"))
					for (const auto& value : XmlElements(target.body, "inherited_property"))
						for (const auto& pattern : SplitWhitespace(XmlText(value.body)))
							if (auto line = SvnIgnorePatternToGitExclude("", pattern, true); !line.empty()) lines.push_back(std::move(line));
				for (const auto& [property, recursive] : {std::pair<std::string, bool>{"svn:ignore", false}, {"svn:global-ignores", true}})
					for (const auto& [folder, value] : Properties(svn_path, property))
						for (const auto& pattern : SplitWhitespace(value))
							if (auto line = SvnIgnorePatternToGitExclude(folder, pattern, recursive); !line.empty()) lines.push_back(std::move(line));
				std::string text;
				std::set<std::string> seen;
				for (const auto& line : lines)
					if (seen.insert(line).second) text += line + "\n";
				std::error_code error;
				fs::create_directories(m_git_dir / "info", error);
				ReplaceFile(m_git_dir / "info" / "exclude", text);
				SetPathState(svn_path, "externals", !Properties(svn_path, "svn:externals").empty());
			}

			// ----- Revisions.

			struct RevisionInfo
			{
				std::string author, date, message;
				std::map<std::string, std::string> properties;
			};

			RevisionInfo ReadRevision(long long revision)
			{
				const std::string xml = SvnOrThrow(m_home, {"log", "--xml", "--with-all-revprops", "-r", std::to_string(revision), "--", Url("")});
				const auto entries = XmlElements(xml, "logentry");
				if (entries.empty()) throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", "svn log r" + std::to_string(revision) + ": no log entry: " + FirstLine(xml)};
				RevisionInfo info;
				info.author = XmlChildText(entries.front().body, "author");
				info.date = XmlChildText(entries.front().body, "date");
				for (const auto& property : XmlElements(entries.front().body, "property")) info.properties[XmlAttribute(property.tag, "name")] = XmlText(property.body);
				info.message = info.properties.contains("svn:log") ? info.properties["svn:log"] : XmlChildText(entries.front().body, "msg");
				return info;
			}

			/// One Git commit per SVN revision, authored as the SVN user at the revision's date, with the SVN message and
			/// trailers naming the revision and path.
			std::string CommitRevision(const std::string& svn_path, long long revision, const std::string& tree, const std::optional<std::string>& parent)
			{
				const RevisionInfo info = ReadRevision(revision);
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

			long long HeadRevision()
			{
				long long head = 0;
				if (!ParseRevision(SvnOrThrow(m_home, {"info", "--show-item", "revision", "--", Url("")}), head)) throw MirrorError{"SVN refused a step the mirror needs; the diagnostic log has the reason.", "svn info: no head revision"};
				return head;
			}

			/// Revisions in `first..last` that changed the path, oldest first.
			std::vector<long long> RevisionsOnPath(const std::string& svn_path, long long first, long long last)
			{
				std::vector<long long> revisions;
				if (first > last) return revisions;
				const std::string xml = SvnOrThrow(m_home, {"log", "-q", "--xml", "-r", std::to_string(first) + ":" + std::to_string(last), "--", Peg(Url(svn_path)) + std::to_string(last)});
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
				SvnOrThrow(Bridge(svn_path), {"update", "--ignore-externals", "--accept", "postpone", "-r", std::to_string(revision), "--", "."}, true);
			}

			void ClearMoving(const std::string& svn_path)
			{
				std::error_code error;
				fs::remove(MovingMarker(svn_path), error);
			}

			/// After an operation stopped while moving the bridge: clean up, return it to the last mapped revision and
			/// restage its index in full from SVN's record.
			void SettleBridge(const std::string& svn_path)
			{
				std::error_code error;
				if (!fs::exists(MovingMarker(svn_path), error)) return;
				const auto entries = PathEntries(svn_path);
				if (entries.empty()) return;
				std::string ignored;
				Svn(Bridge(svn_path), {"cleanup", "--", "."}, ignored, true);
				SvnOrThrow(Bridge(svn_path), {"update", "--ignore-externals", "--accept", "postpone", "-r", std::to_string(entries.back().revision), "--", "."}, true);
				StageWholeTree(svn_path);
				ClearMoving(svn_path);
			}

			/// Starts mirroring `svn_path` at `revision`: a private checkout of exactly that revision, one commit without a
			/// parent, the first revision-map line, the upstream ref, the state file and the ignore rules, in that order.
			/// A checkout an earlier attempt left behind is cleaned up and completed rather than fetched again.
			std::string Attach(const std::string& svn_path, long long revision)
			{
				const fs::path bridge = Bridge(svn_path);
				std::error_code error;
				std::string url;
				const bool resumable = fs::exists(bridge / ".svn", error) && Svn(bridge, {"cleanup", "--", "."}, url, true) &&
				    Svn(bridge, {"info", "--show-item", "url", "--", "."}, url) && PercentDecode(Trim(url)) == PercentDecode(Url(svn_path));
				if (resumable) SvnOrThrow(bridge, {"update", "--ignore-externals", "-r", std::to_string(revision), "--", "."}, true);
				else
				{
					fs::remove_all(bridge, error);
					fs::create_directories(bridge.parent_path(), error);
					// A relative destination: svn reads an '@' in a checkout destination as a peg revision.
					SvnOrThrow(bridge.parent_path(), {"checkout", "--ignore-externals", Peg(Url(svn_path)) + std::to_string(revision), "--", PathArgument(bridge.filename())}, true);
				}
				fs::remove(Index(svn_path), error);
				const std::string tree = StageWholeTree(svn_path);
				const std::string commit = CommitRevision(svn_path, revision, tree, std::nullopt);
				MapRevision(revision, svn_path, commit, {});
				GitOrThrow({"update-ref", Ref(svn_path), commit, ""});
				SetLastRevision(svn_path, revision);
				WriteExcludes(svn_path);
				return commit;
			}

			/// A starting commit for a workspace whose revision the path's history does not cover, held by its own ref and
			/// kept out of the revision map. The bridge returns to the path's last mapped revision afterwards.
			std::string StartCommit(const std::string& svn_path, long long revision)
			{
				const std::string ref = SvnPathToGitRef(kStartPrefix, svn_path) + "/r" + std::to_string(revision);
				if (const auto existing = Tip(ref)) return *existing;
				const auto entries = PathEntries(svn_path);
				MoveBridge(svn_path, revision);
				const std::string tree = StageWholeTree(svn_path);
				const std::string commit = CommitRevision(svn_path, revision, tree, std::nullopt);
				GitOrThrow({"update-ref", ref, commit, ""});
				MoveBridge(svn_path, entries.back().revision);
				StageWholeTree(svn_path);
				ClearMoving(svn_path);
				return commit;
			}

			struct Staged
			{
				std::string tree;
				/// A folder was added or its properties changed, so the ignore rules or externals may have too.
				bool folders_changed = false;
			};

			/// Moves the bridge from `previous` to `revision` and stages exactly the paths SVN's summary of that change
			/// names. The summary is XML (UTF-8 on every platform) and does not depend on what an earlier, interrupted update
			/// already printed or applied.
			Staged StageRevision(const std::string& svn_path, long long previous, long long revision, const std::string& parent)
			{
				const fs::path bridge = Bridge(svn_path);
				const std::string xml = SvnOrThrow(m_home, {"diff", "--summarize", "--xml", "-r", std::to_string(previous) + ":" + std::to_string(revision), "--", Peg(Url(svn_path)) + std::to_string(revision)}, true);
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
						if (item != "deleted") staged.folders_changed = true;
						if (XmlAttribute(entry.tag, "props") == "modified") staged.folders_changed = true;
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
				RemoveFromIndex(svn_path, removed);
				ContractKeywords(svn_path, &present);
				AddToIndex(svn_path, present);
				staged.tree = Trim(BridgeGit(svn_path, {"write-tree"}));
				return staged;
			}

			std::vector<long long> PullPath(const std::string& svn_path)
			{
				std::vector<long long> imported;
				SettleBridge(svn_path);
				const long long last = LastRevision(svn_path);
				const long long head = HeadRevision();
				if (head <= last) return imported;
				bool folders_changed = false;
				long long previous = PathEntries(svn_path).back().revision;
				for (const long long revision : RevisionsOnPath(svn_path, last + 1, head))
				{
					const std::string parent = Tip(Ref(svn_path)).value_or("");
					const Staged staged = StageRevision(svn_path, previous, revision, parent);
					previous = revision;
					folders_changed = folders_changed || staged.folders_changed;
					const std::string commit = CommitRevision(svn_path, revision, staged.tree, parent);
					MapRevision(revision, svn_path, commit, {});
					GitOrThrow({"update-ref", Ref(svn_path), commit, parent});
					ClearMoving(svn_path);
					SetLastRevision(svn_path, revision);
					imported.push_back(revision);
				}
				SetLastRevision(svn_path, head);
				if (folders_changed) WriteExcludes(svn_path);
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

			/// A publish journal blocks everything until it is settled; one waiting for a Pull of this path is settled by it.
			void RequireNoInterruptedPublish()
			{
				std::string text;
				if (!ReadFileBytes(JournalPath(), text)) return;
				const Json journal = Json::parse(text, nullptr, false);
				if (!journal.is_discarded() && journal.value("state", std::string{}) == "awaiting-pull") return;
				throw MirrorError{"A publish to SVN was interrupted; UAM settles it before pulling."};
			}

			SvnGitMirrorResult Result(const std::string& svn_path)
			{
				SvnGitMirrorResult result;
				result.ok = true;
				result.git_dir = m_git_dir;
				result.svn_path = svn_path;
				result.upstream_ref = Ref(svn_path);
				const Json state = State();
				const auto found = state["paths"].find(svn_path);
				result.revision = found == state["paths"].end() ? -1 : found->value("last_rev", -1LL);
				result.externals_skipped = found != state["paths"].end() && found->value("externals", false);
				return result;
			}

		  private:
			const SvnGitMirrorScope& m_scope;
			const SvnGitMirrorRunner& m_run;
			Checkout m_checkout;
			fs::path m_home, m_git_dir;
		};

		template <typename Operation> SvnGitMirrorResult Guarded(const SvnGitMirrorScope& scope, const SvnGitMirrorRunner& run, Operation operation)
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
				SvnGitMirrorResult result;
				result.error = error.message;
				result.diagnostic = error.detail;
				return result;
			}
			catch (const std::exception& error)
			{
				SvnGitMirrorResult result;
				result.error = "The SVN mirror action failed; the diagnostic log has the reason.";
				result.diagnostic = FirstLine(error.what());
				return result;
			}
		}
	}

	std::string SvnIgnorePatternToGitExclude(std::string_view folder, std::string_view raw, bool recursive)
	{
		std::string pattern = Trim(raw);
		if (pattern.empty() || pattern.find('/') != std::string::npos) return {};
		if (pattern.front() == '#' || pattern.front() == '!') pattern.insert(pattern.begin(), '\\');
		const std::string prefix = folder.empty() ? std::string{} : "/" + GlobEscape(folder);
		if (recursive) return folder.empty() ? pattern : prefix + "/**/" + pattern;
		return prefix + "/" + pattern;
	}

	std::string SvnPathToGitRef(std::string_view prefix, std::string_view svn_path)
	{
		std::string ref(prefix);
		if (svn_path.empty()) return ref + "/%2F";
		std::size_t start = 0;
		while (start <= svn_path.size())
		{
			const std::size_t end = std::min(svn_path.find('/', start), svn_path.size());
			ref += "/" + PercentEncode(svn_path.substr(start, end - start), false);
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
				mirror.SettleBridge(path);
				start = mirror.WorkspaceStart(path, checkout.revision);
				mirror.WriteExcludes(path);
			}
			SvnGitMirrorResult result = mirror.Result(path);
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
			// Refuse before anything moves, the ref repair included.
			mirror.RequireNoInterruptedPublish();
			mirror.Reconcile(path);
			const auto imported = mirror.PullPath(path);
			SvnGitMirrorResult result = mirror.Result(path);
			result.imported = imported;
			return result;
		});
	}
}
