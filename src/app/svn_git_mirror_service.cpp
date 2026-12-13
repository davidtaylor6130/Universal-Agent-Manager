#include "app/svn_git_mirror_service.h"

#include "common/paths/path_utils.h"
#include "common/utils/hash_utils.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <regex>
#include <set>
#include <sstream>
#include <system_error>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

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
		constexpr std::string_view kCommitProperty = "uam:git-commit";
		constexpr std::string_view kBranchProperty = "uam:git-branch";
		/// The one line UAM adds to an SVN log message when the server refuses its revision properties.
		constexpr std::string_view kCommitTrailer = "UAM-Git-Commit: ";
		/// svn's out-of-date errors: SVN refused the commit atomically, so nothing was written.
		constexpr std::string_view kOutOfDateCodes[] = {"E155011", "E160028", "E170004", "E160024", "E155015", "E160020"};
		/// A start-commit or pre-commit hook blocked the commit.
		constexpr std::string_view kHookBlockedCode = "E165001";

		/// One plain line for the person; SVN's and Git's own output stays in the diagnostic log.
		struct MirrorError
		{
			std::string message;
		};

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

		bool ReadFileBytes(const fs::path& path, std::string& out)
		{
			std::ifstream file(path, std::ios::binary);
			if (!file) return false;
			out.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
			return true;
		}

		bool WriteFileBytes(const fs::path& path, std::string_view content)
		{
			std::ofstream file(path, std::ios::binary | std::ios::trunc);
			file.write(content.data(), static_cast<std::streamsize>(content.size()));
			return static_cast<bool>(file.flush());
		}

		/// Write-then-rename, so a reader sees the old or the new file, never a partial one.
		void ReplaceFile(const fs::path& path, std::string_view content)
		{
			const fs::path temporary = path.string() + ".tmp";
			std::error_code error;
			if (!WriteFileBytes(temporary, content)) throw MirrorError{"UAM could not write the SVN mirror's records."};
			fs::rename(temporary, path, error);
			if (error) throw MirrorError{"UAM could not write the SVN mirror's records."};
		}

		/// Appends one line and syncs it before the caller moves any ref that depends on it.
		void AppendSyncedLine(const fs::path& path, const std::string& line)
		{
#ifdef _WIN32
			FILE* file = _wfopen(path.c_str(), L"ab");
#else
			FILE* file = std::fopen(path.c_str(), "ab");
#endif
			if (file == nullptr) throw MirrorError{"UAM could not write the SVN mirror's records."};
			const std::string text = line + "\n";
			const bool written = std::fwrite(text.data(), 1, text.size(), file) == text.size() && std::fflush(file) == 0;
#ifdef _WIN32
			const bool synced = _commit(_fileno(file)) == 0;
#else
			const bool synced = fsync(fileno(file)) == 0;
#endif
			std::fclose(file);
			if (!written || !synced) throw MirrorError{"UAM could not write the SVN mirror's records."};
		}

		std::vector<std::string> SplitWhitespace(std::string_view text)
		{
			std::vector<std::string> words;
			std::istringstream stream{std::string(text)};
			for (std::string word; stream >> word;) words.push_back(word);
			return words;
		}

		fs::path DefaultSvnConfigDirectory()
		{
#ifdef _WIN32
			if (const char* appdata = std::getenv("APPDATA"); appdata != nullptr && *appdata != '\0') return fs::path(appdata) / "Subversion";
#else
			if (const char* home = std::getenv("HOME"); home != nullptr && *home != '\0') return fs::path(home) / ".subversion";
#endif
			return {};
		}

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

		std::mutex g_busy_mutex;
		std::set<std::string> g_busy_mirrors;

		/// One mirror operation at a time per mirror in this app.
		class MirrorLock
		{
		  public:
			explicit MirrorLock(std::string key) : m_key(std::move(key))
			{
				std::lock_guard lock(g_busy_mutex);
				m_held = g_busy_mirrors.insert(m_key).second;
			}
			~MirrorLock()
			{
				if (!m_held) return;
				std::lock_guard lock(g_busy_mutex);
				g_busy_mirrors.erase(m_key);
			}
			MirrorLock(const MirrorLock&) = delete;
			MirrorLock& operator=(const MirrorLock&) = delete;
			bool Held() const { return m_held; }

		  private:
			std::string m_key;
			bool m_held = false;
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

			/// Binds the mirror for the checkout's repository, creating the bare repository on first use.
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
					GitOrThrow({"config", "core.autocrlf", "false"});
					GitOrThrow({"config", "core.symlinks", "true"});
				}
				if (!fs::exists(StatePath(), error)) ReplaceFile(StatePath(), Json{{"paths", Json::object()}}.dump(1));
			}

			// ----- Paths of the mirror.

			fs::path StatePath() const { return m_home / "state.json"; }
			fs::path RevisionMapPath() const { return m_home / "revmap.jsonl"; }
			fs::path JournalPath() const { return m_home / "publish-journal.json"; }
			fs::path Bridge(const std::string& svn_path) const { return m_home / "bridges" / HashName(svn_path); }
			fs::path Index(const std::string& svn_path) const { return m_home / ("index-" + HashName(svn_path)); }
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

			bool Svn(const fs::path& directory, std::vector<std::string> args, std::string& output)
			{
				std::vector<std::string> argv{args.front(), "--non-interactive"};
				if (!m_scope.svn_config.empty())
				{
					argv.push_back("--config-dir");
					argv.push_back(PathArgument(m_scope.svn_config));
				}
				argv.insert(argv.end(), args.begin() + 1, args.end());
				return m_run(SvnGitMirrorCommand{false, directory, std::move(argv), {}}, output);
			}

			std::string SvnOrThrow(const fs::path& directory, std::vector<std::string> args)
			{
				std::string output;
				if (!Svn(directory, std::move(args), output)) throw MirrorError{"SVN refused a read the mirror needs; the diagnostic log has the reason."};
				return output;
			}

			bool Git(const fs::path& directory, std::vector<std::string> args, std::string& output, std::vector<std::pair<std::string, std::string>> environment = {})
			{
				std::vector<std::string> argv{"--literal-pathspecs"};
				argv.insert(argv.end(), args.begin(), args.end());
				return m_run(SvnGitMirrorCommand{true, directory, std::move(argv), std::move(environment)}, output);
			}

			/// Git against the bare mirror only (refs, objects, configuration).
			std::string GitOrThrow(std::vector<std::string> args, std::vector<std::pair<std::string, std::string>> environment = {})
			{
				std::string output;
				args.insert(args.begin(), "--git-dir=" + PathArgument(m_git_dir));
				if (!Git(m_home, std::move(args), output, std::move(environment))) throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason."};
				return output;
			}

			/// Git with the bridge as work tree and the bridge's own index.
			std::string BridgeGit(const std::string& svn_path, std::vector<std::string> args)
			{
				std::string output;
				args.insert(args.begin(), {"--git-dir=" + PathArgument(m_git_dir), "--work-tree=" + PathArgument(Bridge(svn_path))});
				if (!Git(Bridge(svn_path), std::move(args), output, {{"GIT_INDEX_FILE", PathArgument(Index(svn_path))}}))
					throw MirrorError{"Git refused a step of the SVN mirror; the diagnostic log has the reason."};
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

			Json State()
			{
				std::string text;
				if (!ReadFileBytes(StatePath(), text)) throw MirrorError{"UAM could not read the SVN mirror's records."};
				Json state = Json::parse(text, nullptr, false);
				if (state.is_discarded() || !state.is_object() || !state.contains("paths") || !state["paths"].is_object()) throw MirrorError{"UAM could not read the SVN mirror's records."};
				return state;
			}

			void SaveState(const Json& state) { ReplaceFile(StatePath(), state.dump(1)); }

			long long LastRevision(const std::string& svn_path)
			{
				const Json state = State();
				const auto found = state["paths"].find(svn_path);
				return found == state["paths"].end() ? -1 : found->value("last_rev", -1LL);
			}

			void SetLastRevision(const std::string& svn_path, long long revision)
			{
				Json state = State();
				state["paths"][svn_path]["last_rev"] = revision;
				SaveState(state);
			}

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
					// Only a stop mid-append leaves a partial last line; that line moved no ref, so it is skipped.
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

			/// Every versioned file, from SVN's own record rather than ignore rules: a committed file matching an ignore
			/// pattern is included and unversioned or ignored files are not.
			std::vector<std::string> VersionedFiles(const std::string& svn_path)
			{
				const std::string xml = SvnOrThrow(Bridge(svn_path), {"info", "-R", "--xml", "--", "."});
				std::vector<std::string> files;
				for (const auto& entry : XmlElements(xml, "entry"))
				{
					if (XmlAttribute(entry.tag, "kind") != "file" || XmlChildText(entry.body, "schedule") == "delete") continue;
					files.push_back(BridgeRelative(svn_path, XmlAttribute(entry.tag, "path")));
				}
				std::sort(files.begin(), files.end());
				return files;
			}

			/// Paths among `targets` (all, when empty) that carry `property`, with its value.
			std::map<std::string, std::string> Properties(const std::string& svn_path, const std::string& property, const std::vector<std::string>& targets = {})
			{
				std::map<std::string, std::string> values;
				const auto read = [&](std::vector<std::string> args)
				{
					const std::string xml = SvnOrThrow(Bridge(svn_path), std::move(args));
					for (const auto& target : XmlElements(xml, "target"))
						for (const auto& found : XmlElements(target.body, "property"))
							if (XmlAttribute(found.tag, "name") == property) values[BridgeRelative(svn_path, XmlAttribute(target.tag, "path"))] = XmlText(found.body);
				};
				if (targets.empty()) read({"proplist", "-R", "-v", "--xml", "--", "."});
				for (std::size_t first = 0; first < targets.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"proplist", "-v", "--xml", "--"};
					for (std::size_t index = first; index < std::min(targets.size(), first + kArgumentChunk); ++index) args.push_back(Peg(targets[index]));
					read(std::move(args));
				}
				return values;
			}

			/// svn:keywords files as the repository stores them (`$Id$`), so Git does not see them change on every revision.
			/// SVN still treats a contracted file as unmodified.
			void ContractKeywords(const std::string& svn_path, const std::vector<std::string>& files = {})
			{
				for (const auto& [path, keywords] : Properties(svn_path, "svn:keywords", files))
				{
					if (Trim(keywords).empty()) continue;
					const fs::path file = Bridge(svn_path) / uam::paths::PathFromUtf8(path);
					std::error_code error;
					if (!fs::is_regular_file(file, error)) continue;
					const std::string pristine = SvnOrThrow(Bridge(svn_path), {"cat", "--ignore-keywords", "-r", "BASE", "--", Peg(path)});
					std::string current;
					if (ReadFileBytes(file, current) && current == pristine) continue;
					if (!WriteFileBytes(file, pristine)) throw MirrorError{"UAM could not stage an SVN file in the mirror."};
				}
			}

			void AddToIndex(const std::string& svn_path, const std::vector<std::string>& files)
			{
				for (std::size_t first = 0; first < files.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"update-index", "--add", "--"};
					args.insert(args.end(), files.begin() + static_cast<std::ptrdiff_t>(first), files.begin() + static_cast<std::ptrdiff_t>(std::min(files.size(), first + kArgumentChunk)));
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
			/// worktree of the mirror shares and which is never published.
			void WriteExcludes(const std::string& svn_path)
			{
				std::vector<std::string> lines{"# Written by UAM from SVN's ignore rules; change them in SVN, not here.", ".svn/"};
				for (const auto& pattern : ClientGlobalIgnores(m_scope.svn_config))
					if (auto line = SvnIgnorePatternToGitExclude("", pattern, true); !line.empty()) lines.push_back(std::move(line));
				const std::string inherited = SvnOrThrow(Bridge(svn_path), {"propget", "--show-inherited-props", "--xml", "svn:global-ignores", "--", "."});
				for (const auto& target : XmlElements(inherited, "target"))
					for (const auto& value : XmlElements(target.body, "property"))
						for (const auto& pattern : SplitWhitespace(XmlText(value.body)))
							if (auto line = SvnIgnorePatternToGitExclude(BridgeRelative(svn_path, XmlAttribute(target.tag, "path")), pattern, true); !line.empty())
								lines.push_back(std::move(line));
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
				if (entries.empty()) throw MirrorError{"SVN refused a read the mirror needs; the diagnostic log has the reason."};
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
				return CommitRevision(svn_path, revision, tree, parent, ReadRevision(revision));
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

			long long HeadRevision()
			{
				long long head = 0;
				if (!ParseRevision(SvnOrThrow(m_home, {"info", "--show-item", "revision", "--", Url("")}), head)) throw MirrorError{"SVN refused a read the mirror needs; the diagnostic log has the reason."};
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

			/// Starts mirroring `svn_path` at `revision`: a private checkout of exactly that revision, one commit without a
			/// parent, the first revision-map line, the upstream ref, the state file and the ignore rules, in that order.
			std::string Attach(const std::string& svn_path, long long revision, const std::optional<std::string>& origin = std::nullopt)
			{
				const fs::path bridge = Bridge(svn_path);
				std::error_code error;
				// Only an attach that stopped before its first map line leaves a bridge behind; nobody else uses it.
				fs::remove_all(bridge, error);
				fs::remove(Index(svn_path), error);
				fs::create_directories(bridge.parent_path(), error);
				// A relative destination: svn reads an '@' in a checkout destination as a peg revision.
				SvnOrThrow(bridge.parent_path(), {"checkout", "-q", "--ignore-externals", Peg(Url(svn_path)) + std::to_string(revision), "--", PathArgument(bridge.filename())});
				const std::string tree = StageWholeTree(svn_path);
				// A server-side copy changes no content, so a new branch starts at the commit it was copied from.
				const std::string commit = origin && TreeOf(*origin) == tree ? *origin : CommitRevision(svn_path, revision, tree, origin);
				MapRevision(revision, svn_path, commit, {});
				GitOrThrow({"update-ref", Ref(svn_path), commit, ""});
				SetLastRevision(svn_path, revision);
				WriteExcludes(svn_path);
				return commit;
			}

			/// A starting commit for a workspace whose revision the path's history does not cover, held by its own ref and
			/// kept out of the revision map. The bridge returns to the path's last imported revision afterwards.
			std::string StartCommit(const std::string& svn_path, long long revision)
			{
				const std::string ref = SvnPathToGitRef(kStartPrefix, svn_path) + "/r" + std::to_string(revision);
				if (const auto existing = Tip(ref)) return *existing;
				const fs::path bridge = Bridge(svn_path);
				const auto bridge_revision = [&]()
				{
					long long value = 0;
					ParseRevision(SvnOrThrow(bridge, {"info", "--show-item", "revision", "--", "."}), value);
					return value;
				};
				const long long previous = bridge_revision();
				SvnOrThrow(bridge, {"update", "-q", "--ignore-externals", "-r", std::to_string(revision), "--", "."});
				const std::string tree = StageWholeTree(svn_path);
				const std::string commit = CommitRevision(svn_path, revision, tree, std::nullopt);
				SvnOrThrow(bridge, {"update", "-q", "--ignore-externals", "-r", std::to_string(previous), "--", "."});
				StageWholeTree(svn_path);
				GitOrThrow({"update-ref", ref, commit, ""});
				return commit;
			}

			/// Updates the bridge to `revision` and stages only the paths `svn update` reports.
			std::string StageUpdate(const std::string& svn_path, long long revision, const std::string& parent)
			{
				const fs::path bridge = Bridge(svn_path);
				// The bridge's index matches its last commit unless a stop came between staging and the map line.
				BridgeGit(svn_path, {"read-tree", parent});
				const std::string output = SvnOrThrow(bridge, {"update", "--ignore-externals", "--accept", "postpone", "-r", std::to_string(revision), "--", "."});
				std::vector<std::string> present, removed;
				std::istringstream lines(output);
				for (std::string line; std::getline(lines, line);)
				{
					if (!line.empty() && line.back() == '\r') line.pop_back();
					if (line.size() <= 5 || line[4] != ' ' || line.substr(0, 4).find_first_not_of(" ADUCGEBR") != std::string::npos || line.substr(0, 4) == "    ") continue;
					if (line[0] == 'C' || line[1] == 'C' || line[3] == 'C') throw MirrorError{"SVN reported a conflict in the mirror's private checkout; the diagnostic log has the reason."};
					const std::string path = BridgeRelative(svn_path, line.substr(5));
					if (path.empty()) continue;
					std::error_code error;
					const fs::path file = bridge / uam::paths::PathFromUtf8(path);
					const auto status = fs::symlink_status(file, error);
					if (fs::is_directory(status)) continue;
					if (fs::exists(status)) present.push_back(path);
					else removed.push_back(path);
				}
				std::sort(present.begin(), present.end());
				present.erase(std::unique(present.begin(), present.end()), present.end());
				RemoveFromIndex(svn_path, removed);
				ContractKeywords(svn_path, present);
				AddToIndex(svn_path, present);
				return Trim(BridgeGit(svn_path, {"write-tree"}));
			}

			/// Imports up to `up_to` (HEAD when negative). A revision published from a Git commit becomes that same commit
			/// when SVN holds exactly its tree on top of the previous upstream commit, so the branch and the mirror share ids.
			std::vector<long long> PullPath(const std::string& svn_path, long long up_to = -1)
			{
				std::vector<long long> imported;
				const long long last = LastRevision(svn_path);
				const long long head = HeadRevision();
				const long long target = up_to < 0 ? head : std::min(head, up_to);
				if (target <= last) return imported;
				for (const long long revision : RevisionsOnPath(svn_path, last + 1, target))
				{
					const std::string parent = Tip(Ref(svn_path)).value_or("");
					const std::string tree = StageUpdate(svn_path, revision, parent);
					const RevisionInfo info = ReadRevision(revision);
					const std::string published = PublishedFrom(info);
					std::string commit;
					if (!published.empty() && Tip(published).has_value() && ParentOf(published) == parent && TreeOf(published) == tree) commit = published;
					else commit = CommitRevision(svn_path, revision, tree, parent, info);
					MapRevision(revision, svn_path, commit, published);
					GitOrThrow({"update-ref", Ref(svn_path), commit, parent});
					SetLastRevision(svn_path, revision);
					imported.push_back(revision);
				}
				SetLastRevision(svn_path, target);
				WriteExcludes(svn_path);
				// A publish waiting for this Pull is settled once its revision is mapped.
				if (const auto journal = ReadJournal(); journal && journal->value("state", std::string{}) == "awaiting-pull" &&
				    journal->value("path", std::string{}) == svn_path && journal->value("rev", 0LL) <= target)
					WriteJournal(std::nullopt);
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

			long long BridgeRevision(const std::string& svn_path)
			{
				long long revision = 0;
				ParseRevision(SvnOrThrow(Bridge(svn_path), {"info", "--show-item", "revision", "--", "."}), revision);
				return revision;
			}

			/// `update-index --refresh` exits 1 when an entry needs updating; only the refreshed stat data matters here.
			void RefreshIndex(const std::string& svn_path)
			{
				std::string output;
				Git(Bridge(svn_path), {"--git-dir=" + PathArgument(m_git_dir), "--work-tree=" + PathArgument(Bridge(svn_path)), "update-index", "-q", "--refresh"}, output, {{"GIT_INDEX_FILE", PathArgument(Index(svn_path))}});
			}

			/// Returns the bridge to `parent`'s tree. cleanup comes first: a checkout an interrupted svn left behind refuses revert.
			void ResetBridge(const std::string& svn_path, const std::string& parent, std::optional<long long> base_revision = std::nullopt)
			{
				const fs::path bridge = Bridge(svn_path);
				SvnOrThrow(bridge, {"cleanup", "--", "."});
				SvnOrThrow(bridge, {"revert", "-q", "-R", "--", "."});
				SvnOrThrow(bridge, {"cleanup", "--remove-unversioned", "--remove-ignored", "--", "."});
				// A stop after the commit leaves a mixed-revision checkout; return it to the revision the journal recorded.
				if (base_revision) SvnOrThrow(bridge, {"update", "-q", "--ignore-externals", "-r", std::to_string(*base_revision), "--", "."});
				ContractKeywords(svn_path);
				BridgeGit(svn_path, {"read-tree", parent});
				RefreshIndex(svn_path);
				if (!Trim(SvnOrThrow(bridge, {"status", "--", "."})).empty())
					throw MirrorError{"The mirror's private SVN checkout could not be returned to its last revision; the diagnostic log has the reason."};
			}

			/// Settles an interrupted publish from SVN's own record of it, before any pull, publish or branch copy. A publish
			/// waiting for a Pull is left for that Pull.
			void Recover()
			{
				auto journal = ReadJournal();
				if (!journal || journal->value("state", std::string{}) == "awaiting-pull") return;
				const std::string svn_path = journal->value("path", std::string{}), commit = journal->value("commit", std::string{}), parent = journal->value("parent", std::string{});
				const long long base = journal->value("base_rev", 0LL);
				if (PathEntries(svn_path).empty() || !CommitId(commit) || !CommitId(parent)) throw MirrorError{"UAM could not read the SVN mirror's records."};
				const auto candidates = RevisionsOnPath(svn_path, base + 1, HeadRevision());
				std::optional<long long> own;
				for (const long long revision : candidates)
					if (PublishedFrom(ReadRevision(revision)) == commit)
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
				if (std::any_of(candidates.begin(), candidates.end(), [&](long long revision) { return revision < *own; }))
				{
					(*journal)["state"] = "awaiting-pull";
					(*journal)["rev"] = *own;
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

			/// One journal per mirror: while it holds a publish, nothing is written to SVN on any path.
			void RequireNoJournal(const std::string& target)
			{
				const auto journal = ReadJournal();
				if (!journal) return;
				if (journal->value("state", std::string{}) != "awaiting-pull") throw MirrorError{"A publish to SVN was interrupted; UAM settles it before anything else is published."};
				const std::string path = journal->value("path", std::string{});
				if (path != target) throw MirrorError{"SVN has newer revisions on " + DisplayPath(path) + "; pull " + DisplayPath(path) + " first."};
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

			std::map<std::string, std::string> AllProperties(const std::string& svn_path, const std::string& path)
			{
				std::map<std::string, std::string> values;
				const std::string xml = SvnOrThrow(Bridge(svn_path), {"proplist", "-v", "--xml", "--", Peg(path)});
				for (const auto& found : XmlElements(xml, "property")) values[XmlAttribute(found.tag, "name")] = XmlText(found.body);
				return values;
			}

			/// Content SVN would rewrite as it stores it, refused up front so it is never mistaken for someone else's change.
			std::string NormalFormProblem(const std::string& rules_path, const std::string& commit, const std::string& path)
			{
				std::error_code error;
				if (!fs::is_regular_file(Bridge(rules_path) / uam::paths::PathFromUtf8(path), error)) return {};
				const auto properties = AllProperties(rules_path, path);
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

			static std::string IgnoredMessage(const std::string& path) { return path + " is ignored by SVN and would not be published; remove it from the branch."; }

			/// Refuses the whole branch, before anything is written, for anything SVN cannot record as the agent committed it.
			std::vector<std::string> Preflight(const std::string& rules_path, const std::string& branch_name, const std::string& tip, const std::string& base)
			{
				std::vector<std::string> commits = SplitWhitespace(GitOrThrow({"rev-list", "--reverse", "--topo-order", base + ".." + tip}));
				const auto already = PublishedCommits();
				std::vector<std::string> added;
				for (const auto& commit : commits)
				{
					const std::string subject = Subject(commit);
					if (already.contains(commit)) throw MirrorError{subject + " is already in SVN; rebase " + branch_name + " onto the pulled revisions first."};
					const auto parents = SplitWhitespace(GitOrThrow({"rev-list", "--parents", "-n", "1", commit}));
					if (parents.size() != 2) throw MirrorError{subject + " is a merge; publish a linear branch."};
					const auto changes = ChangedPaths(parents[1], commit);
					if (changes.empty()) throw MirrorError{subject + " changes no files, and SVN cannot record an empty commit."};
					for (const auto& change : changes)
					{
						if (change.old_mode == "160000" || change.new_mode == "160000") throw MirrorError{subject + " adds a Git submodule, which SVN cannot hold."};
						const std::string wrapped = "/" + change.path + "/";
						if (wrapped.find("/.svn/") != std::string::npos) throw MirrorError{subject + " writes inside a .svn folder."};
						if (std::any_of(change.path.begin(), change.path.end(), [](char ch) { return static_cast<unsigned char>(ch) < 32 || ch == 127; }))
							throw MirrorError{subject + " has a file name with a control character, which SVN cannot store."};
						if (change.status == 'T') throw MirrorError{subject + " changes a file into a link or back, which UAM does not publish yet."};
						if (change.status == 'A') added.push_back(change.path);
						if (change.status == 'A' || change.status == 'M')
							if (std::string problem = NormalFormProblem(rules_path, commit, change.path); !problem.empty()) throw MirrorError{problem};
					}
				}
				// Git's copy of SVN's rules catches files forced in with `git add -f`; SVN itself checks again before each commit.
				// check-ignore exits 1 when nothing matches, so only its output decides.
				for (std::size_t first = 0; first < added.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"--git-dir=" + PathArgument(m_git_dir), "--work-tree=" + PathArgument(Bridge(rules_path)), "check-ignore", "--no-index", "--"};
					args.insert(args.end(), added.begin() + static_cast<std::ptrdiff_t>(first), added.begin() + static_cast<std::ptrdiff_t>(std::min(added.size(), first + kArgumentChunk)));
					std::string output;
					Git(Bridge(rules_path), std::move(args), output, {{"GIT_INDEX_FILE", PathArgument(Index(rules_path))}});
					std::istringstream lines(output);
					if (std::string line; std::getline(lines, line) && !Trim(line).empty()) throw MirrorError{IgnoredMessage(Trim(line))};
				}
				return commits;
			}

			/// Many paths through a --targets file: no command-line limit, no option or peg-revision reading of names.
			void TargetsCommand(const std::string& svn_path, std::vector<std::string> args, const std::vector<std::string>& paths)
			{
				std::string text;
				for (const auto& path : paths) text += Peg(path) + "\n";
				const fs::path targets = m_home / "targets.txt";
				if (!WriteFileBytes(targets, text)) throw MirrorError{"UAM could not write the SVN mirror's records."};
				args.push_back("--targets");
				args.push_back(PathArgument(targets));
				SvnOrThrow(Bridge(svn_path), std::move(args));
			}

			std::vector<std::pair<char, std::string>> StatusLines(const std::string& output)
			{
				std::vector<std::pair<char, std::string>> lines;
				std::istringstream stream(output);
				for (std::string line; std::getline(stream, line);)
				{
					if (!line.empty() && line.back() == '\r') line.pop_back();
					if (line.size() > 8) lines.emplace_back(line[0], SlashPath(line.substr(8)));
				}
				return lines;
			}

			/// Moves the bridge from the parent's tree to the commit's and schedules the matching SVN operations.
			void ApplyCommit(const std::string& target, const std::string& parent, const std::string& commit)
			{
				const fs::path bridge = Bridge(target);
				const auto changes = ChangedPaths(parent, commit);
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
				// New folders top down, each checked first: SVN reports nothing about ignored files in an unversioned folder.
				std::vector<std::string> folders(folder_set.begin(), folder_set.end());
				std::stable_sort(folders.begin(), folders.end(), [](const std::string& a, const std::string& b) { return std::count(a.begin(), a.end(), '/') < std::count(b.begin(), b.end(), '/'); });
				for (const auto& folder : folders)
				{
					const std::string status = SvnOrThrow(bridge, {"status", "--no-ignore", "--depth", "empty", "--", Peg(folder)});
					if (status.starts_with("I")) throw MirrorError{IgnoredMessage(folder)};
					if (status.starts_with("?")) SvnOrThrow(bridge, {"add", "-q", "--depth", "empty", "--", Peg(folder)});
				}
				// An explicit `svn add` adds an ignored file without complaint, so SVN's own status decides first.
				for (std::size_t first = 0; first < added.size(); first += kArgumentChunk)
				{
					std::vector<std::string> args{"status", "--no-ignore", "--"};
					for (std::size_t index = first; index < std::min(added.size(), first + kArgumentChunk); ++index) args.push_back(Peg(added[index]));
					for (const auto& [code, path] : StatusLines(SvnOrThrow(bridge, std::move(args))))
						if (code == 'I') throw MirrorError{IgnoredMessage(path)};
				}
				if (!added.empty()) TargetsCommand(target, {"add", "-q"}, added);
				if (!deleted.empty()) TargetsCommand(target, {"rm", "-q", "--force"}, deleted);
				for (const auto& change : changes)
				{
					if ((change.status != 'A' && change.status != 'M') || change.old_mode == change.new_mode || change.old_mode == "120000" || change.new_mode == "120000") continue;
					if (change.new_mode == "100755") SvnOrThrow(bridge, {"propset", "-q", "svn:executable", "*", "--", Peg(change.path)});
					else if (change.old_mode == "100755") SvnOrThrow(bridge, {"propdel", "-q", "svn:executable", "--", Peg(change.path)});
				}
				// Git cannot hold an empty folder, so a versioned folder the commit emptied is gone from disk: delete it in SVN.
				std::vector<std::string> emptied;
				for (const auto& [code, path] : StatusLines(SvnOrThrow(bridge, {"status", "--", "."})))
				{
					std::error_code error;
					if (code == '!' && !fs::exists(fs::symlink_status(bridge / uam::paths::PathFromUtf8(path), error))) emptied.push_back(path);
				}
				if (!emptied.empty()) TargetsCommand(target, {"rm", "-q", "--force"}, emptied);
			}

			static std::optional<long long> CommittedRevision(const std::string& output)
			{
				static const std::regex kCommitted("revision ([0-9]+)\\.");
				std::smatch match;
				long long revision = 0;
				if (std::regex_search(output, match, kCommitted) && ParseRevision(match[1].str(), revision)) return revision;
				return std::nullopt;
			}

			static bool Contains(const std::string& text, std::string_view code) { return text.find(code) != std::string::npos; }

			/// Runs `args` once with the revision property, and again with the trailer line instead when a hook blocked the
			/// first (David, 2026-11-23); a successful retry records that this server refuses the property.
			bool CommitWithFallback(const fs::path& directory, const std::function<std::vector<std::string>(bool property)>& args, std::string& output)
			{
				Json state = State();
				const bool property = !state.value("revprops_refused", false);
				if (Svn(directory, args(property), output)) return true;
				if (!property || !Contains(output, kHookBlockedCode)) return false;
				const std::string first_failure = output;
				if (!Svn(directory, args(false), output))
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

			CommitOutcome CommitToSvn(const std::string& target, const std::string& commit)
			{
				std::string message = GitOrThrow({"log", "-1", "--format=%B", commit});
				while (!message.empty() && (message.back() == '\n' || message.back() == '\r')) message.pop_back();
				const fs::path message_file = m_home / "publish-message.txt";
				std::string output;
				const bool ok = CommitWithFallback(Bridge(target), [&](bool property)
				{
					// The trailer is the only change UAM ever makes to a message.
					if (!WriteFileBytes(message_file, property ? message + "\n" : message + "\n" + std::string(kCommitTrailer) + commit + "\n")) throw MirrorError{"UAM could not write the SVN mirror's records."};
					std::vector<std::string> args{"commit", "-F", PathArgument(message_file), "--encoding", "UTF-8"};
					if (property) args.insert(args.end(), {"--with-revprop", std::string(kCommitProperty) + "=" + commit});
					args.insert(args.end(), {"--", "."});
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
				const RevisionInfo info = ReadRevision(revision);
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
				Recover();
				Reconcile(source);
				const std::string& branch = request.branch;
				const std::optional<std::string> tip = branch.empty() || branch.front() == '-' ? std::nullopt : Tip("refs/heads/" + branch);
				if (!tip) throw MirrorError{"The branch " + branch + " is not in the mirror."};
				const std::string target = request.new_svn_path.empty() ? source : request.new_svn_path;
				if (target != source) ValidateSvnPath(target);
				const bool attached = !PathEntries(target).empty();
				if (attached) Reconcile(target);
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
				if (attached)
				{
					long long changed = 0;
					if (!ParseRevision(SvnOrThrow(m_home, {"info", "--show-item", "last-changed-revision", "--", Peg(Url(target))}), changed)) throw MirrorError{"SVN refused a read the mirror needs; the diagnostic log has the reason."};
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
						std::string output;
						const bool ok = CommitWithFallback(m_home, [&](bool property)
						{
							std::vector<std::string> args{"copy", "-m", property ? message : message + "\nUAM-Git-Branch: " + branch};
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

				for (const auto& commit : commits)
				{
					const std::string parent = Tip(Ref(target)).value_or("");
					const std::string subject = Subject(commit);
					if (ask && !request.approve(SvnGitPublishStep{false, target, {}, 0, commit, Trim(GitOrThrow({"log", "-1", "--format=%B", commit}))}))
						throw MirrorError{"Publishing " + subject + " was not approved; it and the commits after it stay on the branch."};
					const long long base_revision = LastRevision(target);
					Json journal{{"path", target}, {"branch", branch}, {"commit", commit}, {"parent", parent}, {"base_rev", base_revision}, {"state", "publishing"}};
					WriteJournal(journal);
					try
					{
						ApplyCommit(target, parent, commit);
					}
					catch (const MirrorError&)
					{
						ResetBridge(target, parent);
						WriteJournal(std::nullopt);
						throw;
					}
					catch (const std::exception&)
					{
						ResetBridge(target, parent);
						WriteJournal(std::nullopt);
						throw MirrorError{"Publishing " + subject + " failed; the diagnostic log has the reason."};
					}
					const CommitOutcome outcome = CommitToSvn(target, commit);
					if (!outcome.revision)
					{
						ResetBridge(target, parent);
						WriteJournal(std::nullopt);
						if (outcome.out_of_date) throw MirrorError{"SVN has a newer change to a file in " + subject + "; pull, rebase and publish again."};
						throw MirrorError{"SVN refused " + subject + "; the diagnostic log has SVN's reason."};
					}
					const long long revision = *outcome.revision;
					// Publish never brings in anyone else's revision (David, 2026-11-23): one that landed first waits for a Pull,
					// which maps this commit's revision too.
					auto others = RevisionsOnPath(target, base_revision + 1, revision);
					others.erase(std::remove(others.begin(), others.end(), revision), others.end());
					if (!others.empty())
					{
						journal["state"] = "awaiting-pull";
						journal["rev"] = revision;
						WriteJournal(journal);
						result.published.emplace_back(commit, revision);
						throw MirrorError{subject + " is in SVN, but SVN also has newer revisions from someone else; pull them, rebase and publish the rest."};
					}
					PullPath(target, revision);
					WriteJournal(std::nullopt);
					result.published.emplace_back(commit, revision);
					if (Tip(Ref(target)) != commit) throw MirrorError{"SVN stored " + subject + " differently; rebase onto the pulled revisions and check it."};
				}
			}

			SvnGitMirrorResult Result(const std::string& svn_path)
			{
				SvnGitMirrorResult result;
				result.ok = true;
				result.git_dir = m_git_dir;
				result.svn_path = svn_path;
				result.upstream_ref = Ref(svn_path);
				result.revision = LastRevision(svn_path);
				return result;
			}

		  private:
			const SvnGitMirrorScope& m_scope;
			const SvnGitMirrorRunner& m_run;
			Checkout m_checkout;
			fs::path m_home, m_git_dir;
		};

		template <typename Result = SvnGitMirrorResult, typename Operation> Result Guarded(const SvnGitMirrorScope& scope, const SvnGitMirrorRunner& run, Operation operation)
		{
			try
			{
				Mirror mirror(scope, run);
				const Checkout checkout = mirror.Identify();
				MirrorLock lock(uam::paths::Utf8PathString(SvnGitMirrorDirectory(scope.data_root, checkout.root_url, checkout.uuid)));
				if (!lock.Held()) throw MirrorError{"Another SVN mirror action is running for this repository; try again when it has finished."};
				mirror.Bind(checkout);
				return operation(mirror, checkout);
			}
			catch (const MirrorError& error)
			{
				Result result;
				result.error = error.message;
				return result;
			}
			catch (const std::exception&)
			{
				Result result;
				result.error = "The SVN mirror action failed; the diagnostic log has the reason.";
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
			mirror.Recover();
			mirror.Reconcile(path);
			const auto imported = mirror.PullPath(path);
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
			result.svn_path = progress.svn_path;
			result.git_dir = progress.git_dir;
			result.upstream_ref = progress.upstream_ref;
		}
		return result;
	}
}
