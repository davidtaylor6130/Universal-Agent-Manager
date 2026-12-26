#include "app/svn_branch_service.h"
#include "common/config/svn_layout_lookup.h"
#include "common/models/app_models.h"
#include "common/paths/path_utils.h"
#include "common/platform/platform_services.h"

#include <algorithm>
#include <chrono>
#include <cctype>
#include <regex>
#include <sstream>
#include <string_view>

namespace uam
{
	SvnBranchScope BuildSvnBranchScope(bool enabled, const ChatSession& chat, const std::vector<ChatFolder>& folders, const std::vector<ChatSession>& references)
	{
		SvnBranchScope scope;
		const auto host_of = [](const std::string& id) { return id.empty() || id == "local" ? std::string{} : id; };
		scope.host = host_of(chat.execution_host_id);
		scope.editable = enabled &&
		    !chat.imported_read_only && chat.agent_run_id.empty() && chat.goal_owner_chat_id.empty() && chat.temporary_parent_chat_id.empty() &&
		    chat.workspace_worktree_directory.empty() && chat.workspace_source_directory.empty() && chat.workspace_base_ref.empty() && chat.workspace_isolation_kind.empty();
		for (const auto& folder : folders)
			if (folder.id == chat.folder_id && host_of(folder.execution_host_id) == scope.host) scope.folder = paths::PathFromUtf8(folder.directory);
		scope.directory = chat.workspace_directory.empty() ? scope.folder : paths::PathFromUtf8(chat.workspace_directory);
		for (const auto& other : references)
		{
			// Only chats on the same computer can share a working copy; the same path on another host is another one.
			if (other.id == chat.id || host_of(other.execution_host_id) != scope.host) continue;
			// A snapshot still owns its source even when its active worktree is elsewhere.
			for (const auto* directory : {&other.workspace_directory, &other.workspace_worktree_directory, &other.workspace_source_directory})
				if (!directory->empty()) scope.other_workspaces.push_back(paths::PathFromUtf8(*directory));
			if (other.workspace_directory.empty() && other.workspace_worktree_directory.empty())
				for (const auto& folder : folders)
					if (folder.id == other.folder_id && !folder.directory.empty() && host_of(folder.execution_host_id) == scope.host) scope.other_workspaces.push_back(paths::PathFromUtf8(folder.directory));
		}
		return scope;
	}
	namespace
	{
		constexpr std::size_t kOutputLimit = 128 * 1024;
		/// One line per file and folder, so this is allowed up to what a command's captured output can hold.
		constexpr std::size_t kInventoryLimit = 4 * 1024 * 1024;
		/// A read that visits every file and folder, however large the working copy is.
		constexpr int kTreeTimeoutMs = 120000;
		bool CleanText(const std::string& value)
		{
			return !value.empty() && value.size() <= 4096 && std::none_of(value.begin(), value.end(), [](unsigned char c) { return c < 32 || c == 127; });
		}
		bool RelativePath(const std::string& path)
		{
			if (path == "^/") return true;
			if (!CleanText(path) || !path.starts_with("^/") || path.size() < 2 || path.back() == '/' || path.find('\\') != std::string::npos) return false;
			std::istringstream parts(path.substr(2));
			std::string part;
			while (std::getline(parts, part, '/')) if (part.empty() || part == "." || part == "..") return false;
			return true;
		}
		std::string UrlPath(const std::string& path)
		{
			constexpr char hex[] = "0123456789ABCDEF";
			std::string encoded;
			for (unsigned char c : path)
			{
				if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') encoded += static_cast<char>(c);
				else { encoded += '%'; encoded += hex[c >> 4]; encoded += hex[c & 15]; }
			}
			return encoded;
		}
		bool Overlaps(const std::filesystem::path& a, const std::filesystem::path& b)
		{
			auto prefix = [](const auto& left, auto right)
			{
				// Filesystem identity also handles Windows path casing and existing aliases.
				for (; !right.empty(); right = right.parent_path())
				{
					std::error_code ec;
					if (std::filesystem::equivalent(left, right, ec) && !ec) return true;
					if (right == right.parent_path()) break;
				}
				return false;
			};
			return prefix(a, b) || prefix(b, a);
		}
		/// A remote path as the host spells it, with `/` separators and no trailing one; empty when it is not absolute there.
		std::string RemoteKey(const std::filesystem::path& path)
		{
			std::string key = paths::Utf8PathString(path);
			std::replace(key.begin(), key.end(), '\\', '/');
			while (key.size() > 1 && key.back() == '/' && !(key.size() == 3 && key[1] == ':')) key.pop_back();
			const bool absolute = key.starts_with('/') || (key.size() >= 3 && std::isalpha(static_cast<unsigned char>(key[0])) && key[1] == ':' && key[2] == '/');
			std::istringstream parts(key);
			for (std::string part; std::getline(parts, part, '/');) if (part == "." || part == "..") return {};
			return absolute ? key : std::string{};
		}
		/// RemoteKey for comparisons: a Windows host's drive-letter path compares regardless of letter case, as its file
		/// system does; POSIX paths compare exactly.
		std::string RemoteCompareKey(const std::filesystem::path& path)
		{
			std::string key = RemoteKey(path);
			if (key.size() >= 3 && key[1] == ':')
				for (char& c : key) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
			return key;
		}
		bool RemoteOverlaps(const std::string& a, const std::string& b)
		{
			const auto within = [](const std::string& inner, const std::string& outer) { return inner == outer || inner.starts_with(outer.back() == '/' ? outer : outer + "/"); };
			return within(a, b) || within(b, a);
		}
		constexpr std::string_view kSharedWorkingCopy = "Another chat uses this SVN working copy; use a separate working copy before switching.";
		/// Why another chat's workspace keeps this working copy from switching; empty when it is used only by this chat.
		std::string SharedRefusal(const SvnBranchScope& scope)
		{
			if (!scope.host.empty())
			{
				const std::string directory = RemoteCompareKey(scope.directory);
				for (const auto& other : scope.other_workspaces)
				{
					const std::string key = RemoteCompareKey(other);
					if (key.empty() || RemoteOverlaps(directory, key)) return std::string(kSharedWorkingCopy);
				}
				return {};
			}
			std::error_code ec;
			const auto directory = std::filesystem::canonical(scope.directory, ec);
			if (ec) return std::string(kSharedWorkingCopy);
			for (const auto& other : scope.other_workspaces)
			{
				if (!other.is_absolute()) return std::string(kSharedWorkingCopy);
				const auto resolved = std::filesystem::weakly_canonical(other, ec);
				if (ec || Overlaps(directory, resolved)) return std::string(kSharedWorkingCopy);
			}
			return {};
		}
		/// `exclusive` (switching and creating) also refuses a working copy another chat uses; read-only discovery does not.
		bool VerifyScope(const SvnBranchScope& scope, std::string& error, const bool exclusive = true)
		{
			error = "Choose an editable SVN working-copy root.";
			if (!scope.host.empty())
			{
				// The host's own svn checks the root below (wcroot-abspath); nothing on this computer can be inspected.
				const std::string directory = RemoteKey(scope.directory);
				if (!scope.editable || directory.empty() || RemoteCompareKey(scope.directory) != RemoteCompareKey(scope.folder)) return false;
				if (exclusive && !(error = SharedRefusal(scope)).empty()) return false;
				error.clear();
				return true;
			}
			std::error_code ec;
			if (!scope.editable || !scope.directory.is_absolute() || !scope.folder.is_absolute()) return false;
			const auto directory = std::filesystem::canonical(scope.directory, ec);
			if (ec || !std::filesystem::equivalent(directory, scope.folder, ec) || ec) return false;
			for (auto path = scope.directory.lexically_normal(); !path.empty(); path = path.parent_path())
			{
				if (paths::IsLinkOrReparsePointNoThrow(path)) return false;
				if (path == path.parent_path()) break;
			}
			const auto admin = std::filesystem::symlink_status(directory / ".svn", ec);
			if (ec || !std::filesystem::is_directory(admin) || paths::IsLinkOrReparsePointNoThrow(directory / ".svn")) return false;
			if (exclusive && !(error = SharedRefusal(scope)).empty()) return false;
			error.clear();
			return true;
		}
		bool DecodeText(std::string_view text, std::string& decoded)
		{
			decoded.clear();
			for (std::size_t i = 0; i < text.size(); ++i)
			{
				if (text[i] != '&') { decoded += text[i]; continue; }
				const auto end = text.find(';', i);
				if (end == std::string_view::npos) return false;
				const auto entity = text.substr(i, end - i + 1);
				if (entity == "&amp;") decoded += '&'; else if (entity == "&lt;") decoded += '<'; else if (entity == "&gt;") decoded += '>';
				else if (entity == "&quot;") decoded += '"'; else if (entity == "&apos;") decoded += '\''; else return false;
				i = end;
			}
			return CleanText(decoded);
		}
		bool DecodeName(std::string text, std::string& name)
		{
			return DecodeText(text, name) && name != "." && name != ".." && name.find_first_of("/\\") == std::string::npos;
		}
		/// The first entry's `<wcroot-abspath>` from `svn info --xml`. The XML is UTF-8 everywhere, while Windows svn writes
		/// `--show-item wc-root` in the ANSI code page, which a non-ASCII path cannot be read back from.
		bool WorkingCopyRoot(std::string_view xml, std::string& root)
		{
			const auto start = xml.find("<wcroot-abspath>"), end = xml.find("</wcroot-abspath>");
			return start != std::string_view::npos && end != std::string_view::npos && start + 16 < end && DecodeText(xml.substr(start + 16, end - start - 16), root);
		}
		/// Each directory's name and last-changed revision (`<commit revision>`, empty when svn printed none).
		bool ParseDirectories(const std::string& xml, std::vector<std::pair<std::string, std::string>>& names)
		{
			if (xml.size() > kOutputLimit || xml.find("<!") != std::string::npos || xml.find("<lists>") == std::string::npos || xml.find("</lists>") == std::string::npos) return false;
			std::size_t position = 0, count = 0;
			while ((position = xml.find("<entry", position)) != std::string::npos)
			{
				if (++count > 256) return false;
				const auto tag_end = xml.find('>', position), end = xml.find("</entry>", position);
				if (tag_end == std::string::npos || end == std::string::npos || tag_end >= end) return false;
				const auto next = xml.find("<entry", tag_end);
				if (next != std::string::npos && next < end) return false;
				const auto tag = xml.substr(position, tag_end - position + 1);
				static const std::regex directory_tag(R"(<entry\s+kind="dir"\s*>)");
				static const std::regex file_tag(R"(<entry\s+kind="file"\s*>)");
				if (!std::regex_match(tag, directory_tag) && !std::regex_match(tag, file_tag)) return false;
				const auto start_name = xml.find("<name>", tag_end), end_name = xml.find("</name>", tag_end);
				if (start_name == std::string::npos || end_name == std::string::npos || start_name + 6 >= end_name || end_name >= end) return false;
				std::string name;
				if (!DecodeName(xml.substr(start_name + 6, end_name - start_name - 6), name)) return false;
				std::string revision;
				static const std::regex commit_revision(R"re(<commit\s+revision="(\d{1,20})")re");
				std::smatch match;
				const std::string body = xml.substr(tag_end, end - tag_end);
				if (std::regex_search(body, match, commit_revision)) revision = match[1].str();
				if (std::regex_match(tag, directory_tag)) names.emplace_back(name, revision);
				position = end + 8;
			}
			return true;
		}
		std::vector<std::string> SplitFolder(std::string_view folder)
		{
			std::vector<std::string> parts;
			for (std::size_t start = 0; start < folder.size();)
			{
				const auto end = (std::min)(folder.find('/', start), folder.size()); // parenthesised: Windows headers may define min
				if (end > start) parts.emplace_back(folder.substr(start, end - start));
				start = end + 1;
			}
			return parts;
		}

		std::string JoinFolder(const std::vector<std::string>& parts)
		{
			std::string joined;
			for (const auto& part : parts) joined += "/" + part;
			return joined;
		}

		int HexValue(char c)
		{
			if (c >= '0' && c <= '9') return c - '0';
			if (c >= 'a' && c <= 'f') return c - 'a' + 10;
			if (c >= 'A' && c <= 'F') return c - 'A' + 10;
			return -1;
		}

		/// The working copy's decoded repository path segments (`^/a/b` gives a, b); false for a URL outside the repository.
		bool RepositorySegments(const SvnBranchContext& context, std::vector<std::string>& segments)
		{
			segments.clear();
			if (context.repository.empty() || context.url.empty()) return false;
			if (context.url == context.repository) return true;
			if (!context.url.starts_with(context.repository + "/")) return false;
			const std::string_view encoded = std::string_view(context.url).substr(context.repository.size() + 1);
			std::string decoded;
			for (std::size_t i = 0; i < encoded.size(); ++i)
			{
				if (encoded[i] != '%') { decoded += encoded[i]; continue; }
				if (i + 2 >= encoded.size()) return false;
				const int high = HexValue(encoded[i + 1]), low = HexValue(encoded[i + 2]);
				if (high < 0 || low < 0) return false;
				decoded += static_cast<char>(high * 16 + low);
				i += 2;
			}
			segments = SplitFolder(decoded);
			return !segments.empty() && "^" + JoinFolder(segments) == "^/" + decoded && RelativePath("^" + JoinFolder(segments));
		}

		/// The working copy's folder as `^/...`, decoded. svn leaves characters such as `+`, `(` and `@` unescaped in the URLs
		/// it reports while UrlPath escapes them, so two spellings of one folder are compared this way. Empty when unreadable.
		std::string Location(const SvnBranchContext& context)
		{
			std::vector<std::string> segments;
			if (!RepositorySegments(context, segments)) return {};
			return segments.empty() ? "^/" : "^" + JoinFolder(segments);
		}
		/// The first column of `svn info --show-item <field> --depth infinity` is `value` for every node; `blank` also accepts a
		/// node without one (a file has no depth). An empty `value` only asks that no node is without one.
		bool EveryItem(const std::string& output, std::string_view value, const bool blank)
		{
			std::istringstream lines(output);
			std::size_t count = 0;
			for (std::string line; std::getline(lines, line);)
			{
				if (!line.empty() && line.back() == '\r') line.pop_back();
				if (line.empty()) continue;
				++count;
				const std::string_view item = std::string_view(line).substr(0, line.find(' '));
				if (value.empty() ? item.empty() : item != value && !(blank && item.empty())) return false;
			}
			return count > 0;
		}
		bool Attribute(const std::string& tag, const std::string& name, std::string& value);
		class Probe
		{
		  public:
			explicit Probe(const SvnBranchRunner& runner) : m_runner(runner), m_deadline(std::chrono::steady_clock::now() + std::chrono::seconds(30)) {}
			bool Run(std::vector<std::string> args, std::string& output)
			{
				const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(m_deadline - std::chrono::steady_clock::now()).count();
				output.clear();
				m_failure.clear();
				if (left <= 0) { m_failure = "SVN did not answer in time. Check the connection to the repository, then retry."; return false; }
				return m_runner(args, static_cast<int>(std::min<long long>(left, 10000)), output, m_failure) && output.size() <= kOutputLimit;
			}
			/// A read whose time grows with the working copy: it has its own limit and leaves the shared budget as it was.
			bool RunTree(const std::vector<std::string>& args, std::string& output, const std::size_t limit = kOutputLimit)
			{
				const auto started = std::chrono::steady_clock::now();
				output.clear();
				m_failure.clear();
				const bool ok = m_runner(args, kTreeTimeoutMs, output, m_failure);
				m_deadline += std::chrono::steady_clock::now() - started;
				return ok && output.size() <= limit;
			}
			/// Why the latest command failed, when svn said; empty after a success or a refusal based on its output.
			const std::string& Failure() const { return m_failure; }
			/// The refusal, or, when the command itself failed, `failed` followed by svn's reason.
			std::string Explain(std::string_view refused, std::string_view failed = {}) const
			{
				if (m_failure.empty()) return std::string(refused);
				std::string message(failed.empty() ? refused : failed);
				message += ' ';
				message += m_failure;
				if (message.back() != '.') message += '.';
				return message;
			}
			bool Info(const std::string& field, const std::string& target, std::string& output, const std::string& revision = {})
			{
				std::vector<std::string> args{"info", "--non-interactive", "--show-item", field};
				if (!revision.empty()) { args.push_back("-r"); args.push_back(revision); }
				args.insert(args.end(), {"--", target + "@" + revision});
				if (!Run(args, output)) return false;
				while (!output.empty() && (output.back() == '\n' || output.back() == '\r')) output.pop_back();
				return CleanText(output);
			}
			bool Read(const SvnBranchScope& scope, SvnBranchContext& context)
			{
				// A remote path keeps the host's spelling: normalising it here would turn `/srv/x` into `\srv\x` on Windows.
				context.directory = scope.host.empty() ? paths::Utf8PathString(scope.directory.lexically_normal()) : RemoteKey(scope.directory);
				std::string root, depth;
				if (!Info("depth", context.directory, depth) || depth != "infinity") return false;
				if (!FullDepth(context.directory)) return false;
				std::string info;
				if (!Run({"info", "--non-interactive", "--xml", "--depth", "empty", "--", context.directory + "@"}, info)) return false;
				std::error_code ec;
				if (!WorkingCopyRoot(info, root)) return false;
				if (!scope.host.empty() ? RemoteCompareKey(paths::PathFromUtf8(root)) != RemoteCompareKey(scope.directory) : !std::filesystem::equivalent(paths::PathFromUtf8(root), scope.directory, ec) || ec) return false;
				return Info("url", context.directory, context.url) && Info("repos-root-url", context.directory, context.repository) &&
				    Info("repos-uuid", context.directory, context.uuid) && Info("revision", context.directory, context.revision) && Numeric(context.revision) &&
				    (context.repository.starts_with("https://") || context.repository.starts_with("http://") || context.repository.starts_with("svn://") || context.repository.starts_with("svn+ssh://") || context.repository.starts_with("file://"));
			}
			/// Every folder below the root is present in full; the root's own depth and status miss sparse or excluded children.
			bool FullDepth(const std::string& directory)
			{
				std::string range;
				if (WorkingCopyRange(directory, range) && range.find('P') == std::string::npos) return true;
				// `P` also covers folders this account may not read, which a listing leaves out, so the listing decides. It also
				// serves a computer whose svn comes without svnversion.
				std::string inventory;
				if (!Inventory("depth", directory, inventory) || !EveryItem(inventory, "infinity", true)) return false;
				// An excluded file has a blank depth like every other file. Unlike them it has no last change either, as only an
				// added one does too; the longer XML output, read for those alone, then names the depth of each.
				if (!Inventory("last-changed-revision", directory, inventory)) return false;
				return EveryItem(inventory, {}, false) || (Inventory({}, directory, inventory) && inventory.find("<depth>exclude</depth>") == std::string::npos);
			}
			/// Every file and folder is at `revision`, so the working copy's URL at that revision is what it holds.
			bool SingleRevision(const std::string& directory, const std::string& revision)
			{
				std::string range, inventory;
				if (WorkingCopyRange(directory, range)) return range.substr(0, range.find_first_of("MSP")) == revision;
				return Inventory("revision", directory, inventory) && EveryItem(inventory, revision, false);
			}
			bool Clean(const SvnBranchContext& context)
			{
				std::string output;
				const bool read = RunTree({"status", "--non-interactive", "--xml", "--no-ignore", "--", context.directory + "@"}, output);
				m_half_switched = output.find(R"(wc-locked="true")") != std::string::npos || output.find(R"(item="incomplete")") != std::string::npos || output.find(R"(switched="true")") != std::string::npos;
				if (!read)
				{
					// Too long a list of changes is a changed working copy, not a failed read.
					if (output.size() > kOutputLimit) m_failure.clear();
					return false;
				}
				// Any tracked change, unversioned/ignored path, conflict, external or switched child refuses.
				static const std::regex empty_status(R"(\s*<\?xml[^?]*\?>\s*<status>\s*<target\s+path="[^"<>]*"\s*>\s*</target>\s*</status>\s*)");
				return std::regex_match(output, empty_status);
			}
			/// Clean, or left part way by a switch that was stopped, which switching again completes.
			bool ReadyToSwitch(const SvnBranchContext& context, bool& unfinished)
			{
				unfinished = m_stopped_update = false;
				if (Clean(context)) return true;
				return m_failure.empty() && (unfinished = Unfinished(context));
			}
			/// The latest status shows what a switch that stopped partway leaves: locks, unfinished folders or children at another URL.
			bool HalfSwitched() const { return m_half_switched; }
			/// ReadyToSwitch found what a stopped update leaves beside a folder the person switched on purpose.
			bool StoppedUpdate() const { return m_stopped_update; }
			bool NoExternals(const std::string& target, const std::string& revision = {})
			{
				std::vector<std::string> args{"propget", "--non-interactive", "--xml", "--recursive", "svn:externals"};
				if (!revision.empty()) args.insert(args.end(), {"-r", revision});
				args.insert(args.end(), {"--", target + "@" + revision});
				std::string output;
				static const std::regex empty_properties(R"(\s*<\?xml[^?]*\?>\s*<properties>\s*</properties>\s*)");
				return RunTree(args, output) && std::regex_match(output, empty_properties);
			}
			static bool Numeric(const std::string& value) { return !value.empty() && value.size() <= 20 && std::all_of(value.begin(), value.end(), [](unsigned char c) { return c >= '0' && c <= '9'; }); }
		  private:
			/// How svn leaves a stopped switch after a cleanup: the root is incomplete at its new URL, and what was not reached
			/// still follows the old one. Any change, untracked path, conflict, external, lock or missing file refuses as Clean does.
			bool Unfinished(const SvnBranchContext& context)
			{
				std::string output, root, path, item, props, value;
				if (!RunTree({"status", "--non-interactive", "--xml", "--no-ignore", "--", context.directory + "@"}, output, kInventoryLimit))
				{
					if (output.size() > kInventoryLimit) m_failure.clear();
					return false;
				}
				const auto tag_at = [&](const std::size_t at) { return output.substr(at, output.find('>', at) - at + 1); };
				const auto target = output.find("<target");
				if (target == std::string::npos || !Attribute(tag_at(target), "path", root)) return false;
				bool root_incomplete = false;
				std::vector<std::string> switched;
				for (auto at = output.find("<entry"); at != std::string::npos; at = output.find("<entry", at + 1))
				{
					const auto status = output.find("<wc-status", at), end = output.find("</entry>", at);
					if (status == std::string::npos || end == std::string::npos || status > end || !Attribute(tag_at(at), "path", path)) return false;
					const std::string tag = tag_at(status);
					if (!Attribute(tag, "item", item) || (Attribute(tag, "props", props) && props != "none" && props != "normal")) return false;
					for (const char* other : {"wc-locked", "copied", "tree-conflicted", "file-external", "moved-to", "moved-from"})
						if (Attribute(tag, other, value)) return false;
					if (item != "incomplete" && (item != "normal" || !Attribute(tag, "switched", value) || value != "true")) return false;
					root_incomplete = root_incomplete || (item == "incomplete" && path == root);
					if (Attribute(tag, "switched", value) && value == "true" && path.size() > root.size()) switched.push_back(path.substr(root.size() + 1));
				}
				if (!root_incomplete || switched.empty()) return root_incomplete;
				// A listing too long to be read whole still shows what it holds.
				(void)Inventory("revision", context.directory, output);
				m_failure.clear();
				m_stopped_update = SvnUpdateStopped(output, switched);
				return !m_stopped_update;
			}
			/// svnversion's one-line summary of the whole working copy (`5`, `3:5MSP`): its size does not grow with the copy.
			bool WorkingCopyRange(const std::string& directory, std::string& range)
			{
				static const std::regex pattern(R"((\d{1,20}(?::\d{1,20})?[MSP]*)\s*)");
				std::string output;
				std::smatch match;
				if (!RunTree({"svnversion", "-n", directory}, output) || !std::regex_match(output, match, pattern)) return false;
				range = match[1].str();
				return true;
			}
			/// One `field` of every node, or the full XML output without one.
			bool Inventory(const std::string& field, const std::string& directory, std::string& output)
			{
				std::vector<std::string> args{"info", "--non-interactive"};
				if (field.empty()) args.push_back("--xml"); else args.insert(args.end(), {"--show-item", field});
				args.insert(args.end(), {"--depth", "infinity", "--", directory + "@"});
				if (RunTree(args, output, kInventoryLimit)) return true;
				if (output.size() > kInventoryLimit || m_failure.find(platform::kCapturedCommandOutputLimitError) != std::string::npos)
					m_failure = "This working copy has more files and folders than UAM can check";
				return false;
			}
			const SvnBranchRunner& m_runner;
			std::string m_failure;
			bool m_half_switched = false, m_stopped_update = false;
			std::chrono::steady_clock::time_point m_deadline;
		};
		SvnBranchResult Discover(const SvnBranchScope& scope, const std::string& parent, Probe& probe, const std::vector<SvnRepositoryLayout>* layouts = nullptr)
		{
			SvnBranchResult result;
			if (!VerifyScope(scope, result.error, false)) return result;
			result.switch_refusal = SharedRefusal(scope);
			if (!probe.Read(scope, result.context)) { result.error = probe.Explain("Could not verify the full SVN working-copy root."); return result; }
			if (parent.empty()) { result.ok = true; return result; }
			if (!RelativePath(parent)) { result.error = "Enter an explicit repository folder such as ^/project/lines, without dot segments."; return result; }
			result.context.parent = parent;
			const std::string location = Location(result.context);
			const std::string url = result.context.repository + UrlPath(parent.substr(1));
			std::string uuid, kind, xml;
			if (!probe.Info("repos-uuid", url, uuid) || uuid != result.context.uuid || !probe.Info("kind", url, kind) || kind != "dir" ||
			    !probe.Info("revision", url, result.context.repository_revision, "HEAD") || !Probe::Numeric(result.context.repository_revision) ||
			    !probe.Run({"list", "--non-interactive", "--xml", "--depth", "immediates", "-r", result.context.repository_revision, "--", url + "@" + result.context.repository_revision}, xml))
			{ result.error = probe.Explain("Could not discover directories in that SVN repository folder."); return result; }
			std::vector<std::pair<std::string, std::string>> names;
			if (!ParseDirectories(xml, names)) { result.error = "SVN directory discovery exceeded its supported format or 256-entry limit."; return result; }
			for (const auto& [name, revision] : names)
			{
				const auto path = parent + (parent.back() == '/' ? "" : "/") + name;
				if (!RelativePath(path)) { result.error = "An SVN directory has an unsupported path."; return result; }
				result.branches.push_back({name, path, path == location, revision});
			}
			// The layout's branches folder also offers its main line, so a branch can be left for trunk from the same list.
			// A main line the repository does not have at the pinned revision is simply not offered.
			if (layouts != nullptr)
			{
				const SvnBranchLocations locations = SvnBranchLocationsFor(result.context, *layouts);
				const bool listed = std::any_of(result.branches.begin(), result.branches.end(), [&](const auto& item) { return item.path == locations.main_line; });
				if (locations.ok && parent == locations.branches && !listed)
				{
					const std::string main_url = result.context.repository + UrlPath(locations.main_line.substr(1));
					std::string kind, changed;
					if (probe.Info("kind", main_url, kind, result.context.repository_revision) && kind == "dir" &&
					    probe.Info("last-changed-revision", main_url, changed, result.context.repository_revision) && Probe::Numeric(changed))
						result.branches.push_back({locations.main_line.substr(locations.main_line.rfind('/') + 1), locations.main_line, locations.main_line == location, changed});
				}
			}
			// Newest last-changed revision first (most recently worked on); svn's name order breaks ties.
			std::stable_sort(result.branches.begin(), result.branches.end(), [](const SvnBranchChoice& a, const SvnBranchChoice& b)
			{
				if (a.revision.empty() != b.revision.empty()) return b.revision.empty();
				return a.revision.size() != b.revision.size() ? a.revision.size() > b.revision.size() : a.revision > b.revision;
			});
			result.ok = true;
			return result;
		}
	}
	namespace
	{
		constexpr int kCopyTimeoutMs = 120000;
		/// A switch downloads whatever differs, so this only ends one that hangs.
		constexpr int kSwitchTimeoutMs = 60 * 60 * 1000;
		/// Also the longest a quit waits after stopping a switch.
		constexpr int kCleanupTimeoutMs = 60000;

		/// A command allowed longer than a probe's reads: the commit, the main line's externals and the switch.
		bool RunLong(const SvnBranchRunner& runner, const std::vector<std::string>& args, const int timeout_ms, std::string& output, std::string& failure)
		{
			output.clear();
			failure.clear();
			return runner(args, timeout_ms, output, failure) && output.size() <= kOutputLimit;
		}

		/// The one switch command, for a chosen folder and for a branch just created; `failure` ends with a full stop and
		/// `unlocked` says that a failed one was cleaned up after. Deliberate switch only: no checkout, --force, --ignore-ancestry
		/// or rollback. --quiet, because one line per changed file would pass the output limit on a large switch and end it midway.
		/// switch keeps a destination's "@" suffix as part of the path, so a trailing "/" stops SVN's peg-revision split instead:
		/// on Windows "copy @rev" otherwise loses the space before "@" and names a different folder.
		bool RunSwitch(const SvnBranchRunner& runner, const std::string& target_url, const std::string& revision, const std::string& directory, std::string& failure, bool& unlocked)
		{
			std::string output, ignored;
			unlocked = false;
			if (RunLong(runner, {"switch", "--quiet", "--non-interactive", "--ignore-externals", "--accept", "postpone", "--depth", "infinity", "-r", revision, "--", target_url + "@" + revision, directory + "/"}, kSwitchTimeoutMs, output, failure)) return true;
			if (!failure.empty() && failure.back() != '.') failure += '.';
			// A stopped svn leaves its own lock and unfinished steps behind; cleanup completes and clears them, so the working
			// copy can be used again. When another svn command holds it nothing was switched, and a cleanup would break that lock.
			if (failure.find("E155004") == std::string::npos && failure.find("E155037") == std::string::npos)
				unlocked = RunLong(runner, {"cleanup", "--non-interactive", "--", directory + "@"}, kCleanupTimeoutMs, output, ignored);
			return false;
		}

		/// What brings all of a half-switched working copy to `url`: `here`, choosing a folder in the picker, or else svn itself.
		/// An update after the cleanup would not: children the switch had not reached stay at their old URL, and a commit would
		/// still go there.
		std::string FinishSwitchSteps(SvnBranchContext context, const std::string& url, const bool here)
		{
			context.url = url;
			// svn reads the last "@" of a target as a peg revision, so an address that holds one gets an empty one.
			return (here ? "choose " + Location(context) + " in the branch picker, or the previous folder to go back. Outside UAM, " : std::string{}) +
			    "in the working copy, run svn cleanup and then svn switch \"" + url + (url.find('@') == std::string::npos ? "\"." : "@\".");
		}

		/// Why a working copy `probe` did not find clean stays as it is: svn's reason, the steps for a half-switched one, or `refused`.
		std::string NotClean(const Probe& probe, std::string_view refused, const SvnBranchContext& context, const std::string& url, const bool here = false)
		{
			if (!probe.HalfSwitched()) return probe.Explain(refused, "Could not read the working copy's status.");
			if (probe.StoppedUpdate()) return "An update or a switch of this working copy did not finish. After an update, update again. After a switch, " + FinishSwitchSteps(context, url, here);
			return "This working copy is locked, incomplete or has folders from another branch, as a switch that stopped partway leaves it. Once no other SVN command is using it, " + FinishSwitchSteps(context, url, here);
		}

		/// Where the working copy is after a switch that failed or was not confirmed, read again, and what to do about it.
		/// `unlocked` as RunSwitch left it, for a stop that ends these reads too. `current` stays empty unless the whole working
		/// copy is at one URL.
		std::string AfterSwitch(const SvnBranchRunner& runner, const SvnBranchScope& scope, const SvnBranchContext& before, const std::string& target_url, const bool unlocked, SvnBranchContext& current)
		{
			Probe probe(runner);
			current = {};
			SvnBranchContext found;
			bool unfinished = false;
			const bool read = probe.Read(scope, found), clean = read && probe.ReadyToSwitch(found, unfinished) && !unfinished;
			// Without a cleanup an svn command can still be running here. svn moves the root first, so with the root where it was,
			// locks or switched children are not this switch's either, unless it was to finish an earlier one.
			if (probe.HalfSwitched() && !unfinished && (!unlocked || (found.url == before.url && before.url != target_url))) return NotClean(probe, {}, before, target_url);
			if (probe.HalfSwitched()) return "It stopped partway, so the working copy can hold files from both folders. To finish it, " + FinishSwitchSteps(before, target_url, unfinished);
			if (!read || !probe.Failure().empty()) return "If it stopped partway, " + FinishSwitchSteps(before, target_url, unlocked);
			current = found;
			return "The working copy is " + std::string(current.url == before.url ? "still" : "now") + " on " + Location(current) + (clean ? "." : " and has changes or conflicts to resolve.");
		}
	}
	bool SvnUpdateStopped(const std::string_view revisions, std::vector<std::string> switched)
	{
		// Windows svn writes paths with `\`.
		for (std::string& path : switched) std::ranges::replace(path, '\\', '/');
		std::ranges::sort(switched);
		std::string_view reached;
		std::string folder;
		// The last line counts only when it is whole, because a long listing can be cut off.
		for (std::size_t start = 0, end; (end = revisions.find('\n', start)) != std::string_view::npos; start = end + 1)
		{
			std::string_view line = revisions.substr(start, end - start);
			if (line.ends_with('\r')) line.remove_suffix(1);
			const std::string_view revision = line.substr(0, line.find(' '));
			const std::size_t name = line.find_first_not_of(' ', revision.size());
			if (name == std::string_view::npos) continue;
			std::string path(line.substr(name));
			std::ranges::replace(path, '\\', '/');
			if (folder.empty())
			{
				// The folder itself comes first. svn puts its name before every path below it, except for `.`.
				if (revision.empty()) return false;
				reached = revision;
				folder = path + "/";
				continue;
			}
			// Something added here has no revision yet.
			if (revision.empty() || revision == reached) continue;
			if (path.starts_with(folder)) path.erase(0, folder.size());
			while (!path.empty() && !std::ranges::binary_search(switched, path))
			{
				const std::size_t slash = path.rfind('/');
				path.resize(slash == std::string::npos ? 0 : slash);
			}
			if (path.empty()) return true;
		}
		return false;
	}
	SvnBranchResult DiscoverSvnBranches(const SvnBranchScope& scope, const std::string& parent, const SvnBranchRunner& runner, const std::vector<SvnRepositoryLayout>* layouts)
	{
		Probe probe(runner);
		return Discover(scope, parent, probe, layouts);
	}
	SvnBranchResult SwitchSvnBranch(const SvnBranchScope& scope, const SvnBranchContext& expected, const std::string& path, const SvnBranchRunner& runner, const std::vector<SvnRepositoryLayout>* layouts)
	{
		SvnBranchResult refused;
		if (!VerifyScope(scope, refused.error)) return refused;
		Probe probe(runner);
		auto result = Discover(scope, expected.parent, probe, layouts);
		if (!result.ok) return result;
		result.ok = false;
		if (expected.parent.empty() || result.context != expected) { result.error = "The SVN working copy or repository changed; discover the folders again."; return result; }
		const auto choice = std::find_if(result.branches.begin(), result.branches.end(), [&](const auto& item) { return item.path == path; });
		if (choice == result.branches.end()) { result.error = "Choose a directory from the current SVN discovery."; return result; }
		const auto target = result.context.repository + UrlPath(path.substr(1));
		bool unfinished = false, unlocked = false;
		if (!probe.ReadyToSwitch(result.context, unfinished)) { result.error = NotClean(probe, "Resolve changes, ignored/untracked paths, conflicts, externals and switched children before switching SVN folders.", result.context, target); return result; }
		if (choice->current && !unfinished) { result.ok = true; return result; }
		// Finishing a switch keeps its revision: a second interruption at a newer one would look like a stopped update.
		const std::string revision = choice->current ? result.context.revision : expected.repository_revision;
		std::string uuid, kind, failure;
		if (!probe.NoExternals(expected.directory) || !probe.NoExternals(target, revision))
		{ result.error = probe.Explain("Resolve SVN external definitions before switching folders.", "Could not check SVN external definitions."); return result; }
		if (!probe.Info("repos-uuid", target, uuid, revision) || uuid != expected.uuid ||
		    !probe.Info("kind", target, kind, revision) || kind != "dir")
		{ result.error = probe.Explain("The selected SVN folder no longer belongs to this repository.", "Could not read the selected SVN folder."); return result; }
		SvnBranchContext current;
		if (!VerifyScope(scope, result.error) || !probe.Read(scope, current) || current.url != expected.url || current.revision != expected.revision ||
		    current.uuid != expected.uuid || current.repository != expected.repository || !probe.ReadyToSwitch(current, unfinished))
		{ result.error = probe.Explain("The working copy changed before switching; discover the folders again.", "Could not recheck the working copy before switching."); return result; }
		if (!RunSwitch(runner, target, revision, expected.directory, failure, unlocked))
		{
			result.error = "SVN did not confirm the switch.";
			if (!failure.empty()) result.error += " " + failure;
			result.error += " Nothing was rolled back. " + AfterSwitch(runner, scope, expected, target, unlocked, current);
			return result;
		}
		// A long switch has used up the first probe's time; the confirmation gets its own.
		Probe verify(runner);
		if (!verify.Read(scope, current) || Location(current) != path || current.uuid != expected.uuid || current.repository != expected.repository ||
		    current.revision != revision || !verify.Clean(current))
		{ result.error = verify.Explain("SVN could not confirm the switch finished cleanly; inspect the working copy.") + " " + AfterSwitch(runner, scope, expected, target, true, current); return result; }
		result.context = current;
		result.ok = true;
		result.error.clear();
		return result;
	}

	namespace
	{
		bool DecodeXmlText(std::string_view text, std::string& decoded)
		{
			decoded.clear();
			for (std::size_t i = 0; i < text.size(); ++i)
			{
				if (text[i] != '&') { decoded += text[i]; continue; }
				const auto end = text.find(';', i);
				if (end == std::string_view::npos) return false;
				const auto entity = text.substr(i, end - i + 1);
				if (entity == "&amp;") decoded += '&'; else if (entity == "&lt;") decoded += '<'; else if (entity == "&gt;") decoded += '>';
				else if (entity == "&quot;") decoded += '"'; else if (entity == "&apos;") decoded += '\''; else return false;
				i = end;
			}
			return true;
		}

		/// One attribute of a start tag, decoded; false when it is missing or malformed.
		bool Attribute(const std::string& tag, const std::string& name, std::string& value)
		{
			const std::string key = name + "=\"";
			for (std::size_t at = tag.find(key); at != std::string::npos; at = tag.find(key, at + 1))
			{
				if (at == 0 || !std::isspace(static_cast<unsigned char>(tag[at - 1]))) continue;
				const auto start = at + key.size(), end = tag.find('"', start);
				return end != std::string::npos && DecodeXmlText(std::string_view(tag).substr(start, end - start), value);
			}
			return false;
		}

		/// A one-entry `svn log --xml --verbose` records `target` as added by copying `source` at `revision`; `committed` is that entry's revision.
		bool CopyCommitted(const std::string& xml, const std::string& target, const std::string& source, const std::string& revision, std::string& committed)
		{
			if (xml.size() > kOutputLimit || xml.find("<!") != std::string::npos) return false;
			const auto entry = xml.find("<logentry"), entry_end = entry == std::string::npos ? entry : xml.find('>', entry);
			if (entry_end == std::string::npos || xml.find("<logentry", entry_end) != std::string::npos ||
			    !Attribute(xml.substr(entry, entry_end - entry + 1), "revision", committed) || !Probe::Numeric(committed)) return false;
			std::size_t position = entry_end;
			while ((position = xml.find("<path", position)) != std::string::npos)
			{
				const auto tag_end = xml.find('>', position);
				if (tag_end == std::string::npos) return false;
				const char after = position + 5 < xml.size() ? xml[position + 5] : '\0';
				if (after != '>' && !std::isspace(static_cast<unsigned char>(after))) { position = tag_end; continue; } // <paths>
				const auto close = xml.find("</path>", tag_end);
				if (close == std::string::npos) return false;
				const std::string tag = xml.substr(position, tag_end - position + 1);
				std::string path, action, from_path, from_revision;
				if (DecodeXmlText(std::string_view(xml).substr(tag_end + 1, close - tag_end - 1), path) && path == target &&
				    Attribute(tag, "action", action) && action == "A" && Attribute(tag, "copyfrom-path", from_path) && from_path == source &&
				    Attribute(tag, "copyfrom-rev", from_revision) && from_revision == revision)
					return true;
				position = close;
			}
			return false;
		}

		bool ValidBranchName(const std::string& name)
		{
			if (name.empty() || name.size() > 128 || name.front() == '.' || name.front() == '-' || name.back() == '.' || name.find("..") != std::string::npos) return false;
			return std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isalnum(c) || c == '.' || c == '_' || c == '-'; });
		}

		std::string Revisioned(const std::string& path, const std::string& revision) { return path + " r" + revision; }
	}

	SvnBranchLocations SvnBranchLocationsFor(const SvnBranchContext& context, const std::vector<SvnRepositoryLayout>& layouts)
	{
		SvnBranchLocations locations;
		std::vector<std::string> segments;
		if (!RepositorySegments(context, segments)) return locations;
		SvnRepositoryLayout layout;
		if (const SvnRepositoryLayout* saved = svn_layout::Find(layouts, context.repository, context.uuid)) layout = *saved;
		const auto trunk = SplitFolder(layout.trunk), branches = SplitFolder(layout.branches), tags = SplitFolder(layout.tags);
		if (trunk.empty() || branches.empty()) return locations;
		const auto starts = [&](std::size_t index, const std::vector<std::string>& folder)
		{ return !folder.empty() && index + folder.size() <= segments.size() && std::equal(folder.begin(), folder.end(), segments.begin() + static_cast<std::ptrdiff_t>(index)); };
		// Same reading as the history view: the first trunk, or branches/tags folder followed by a name, ends the project folder.
		std::size_t project = 0;
		for (std::size_t index = 0; index < segments.size(); ++index)
			if (starts(index, trunk) || (starts(index, branches) && index + branches.size() < segments.size()) || (starts(index, tags) && index + tags.size() < segments.size()))
			{ project = index; break; }
		std::vector<std::string> base(segments.begin(), segments.begin() + static_cast<std::ptrdiff_t>(project));
		auto under = [&](const std::vector<std::string>& folder) { auto path = base; path.insert(path.end(), folder.begin(), folder.end()); return "^" + JoinFolder(path); };
		locations.branches = under(branches);
		locations.main_line = under(trunk);
		locations.ok = RelativePath(locations.branches) && RelativePath(locations.main_line);
		if (!locations.ok) locations.branches.clear(), locations.main_line.clear();
		return locations;
	}

	bool SameSvnWorkingCopy(const SvnBranchContext& a, const SvnBranchContext& b)
	{
		return a.directory == b.directory && a.url == b.url && a.repository == b.repository && a.uuid == b.uuid && a.revision == b.revision;
	}

	bool ValidSvnBranchCreate(const SvnBranchCreateRequest& request, std::string& error)
	{
		error.clear();
		if (!ValidBranchName(request.name))
			error = "Name the SVN branch with letters, digits, dots, dashes or underscores, starting with a letter or digit.";
		else if (!CleanText(request.message) || std::all_of(request.message.begin(), request.message.end(), [](unsigned char c) { return std::isspace(c); }))
			error = "Write a one-line commit message for the new SVN branch.";
		return error.empty();
	}

	bool SvnCommandChangesRepository(const std::vector<std::string>& args)
	{
		return !args.empty() && (args.front() == "copy" || args.front() == "switch");
	}

	bool SvnCommandRunsToItsEnd(const std::vector<std::string>& args)
	{
		return !args.empty() && (args.front() == "copy" || args.front() == "log" || args.front() == "cleanup");
	}

	namespace
	{
		/// The revision svn printed for its commit ("Committed revision N."); empty when the client's language differs.
		std::string PrintedRevision(const std::string& output)
		{
			static const std::regex committed(R"(Committed revision (\d+)\.)");
			std::smatch match;
			return std::regex_search(output, match, committed) ? match[1].str() : std::string{};
		}

		/// Paths a later commit deleted or replaced under `base` (a decoded repository path), from `svn log --xml --verbose`, oldest
		/// commit first. What such a commit had added before is left out: the copied revision never had it.
		bool RemovedPaths(const std::string& xml, const std::string& base, std::vector<std::string>& relative)
		{
			if (xml.size() > kOutputLimit || xml.find("<!") != std::string::npos || xml.find("<log") == std::string::npos) return false;
			std::size_t position = 0;
			std::vector<std::string> added;
			const auto within = [](const std::string& path, const std::string& folder) { return path == folder || path.starts_with(folder + "/"); };
			while ((position = xml.find("<path", position)) != std::string::npos)
			{
				const auto tag_end = xml.find('>', position);
				if (tag_end == std::string::npos) return false;
				const char after = position + 5 < xml.size() ? xml[position + 5] : '\0';
				if (after != '>' && !std::isspace(static_cast<unsigned char>(after))) { position = tag_end; continue; } // <paths>
				const auto close = xml.find("</path>", tag_end);
				if (close == std::string::npos) return false;
				std::string path, action;
				if (!DecodeXmlText(std::string_view(xml).substr(tag_end + 1, close - tag_end - 1), path) || !Attribute(xml.substr(position, tag_end - position + 1), "action", action)) return false;
				position = close;
				if (!path.starts_with(base + "/")) continue;
				const bool later = std::any_of(added.begin(), added.end(), [&](const std::string& folder) { return within(path, folder); });
				const bool gone = action == "D" || action == "R";
				if (gone && !later) relative.push_back(path.substr(base.size() + 1));
				if (gone) std::erase_if(added, [&](const std::string& item) { return within(item, path); });
				if (action == "A" || action == "R") added.push_back(path);
			}
			return true;
		}
	}

	SvnBranchCreateResult CreateSvnBranch(const SvnBranchScope& scope, const SvnBranchContext& expected, const SvnBranchCreateRequest& request,
	    const std::vector<SvnRepositoryLayout>& layouts, const SvnBranchRunner& runner)
	{
		SvnBranchCreateResult result;
		const auto refuse = [&](std::string error) { result.error = std::move(error); return result; };
		if (!ValidSvnBranchCreate(request, result.error)) return result;
		// Nothing is committed for a working copy another chat uses, since the new branch would be switched to straight away.
		if (!VerifyScope(scope, result.error)) return result;
		// Each phase has its own time budget, so slow checks never leave the commit or its confirmation without time.
		Probe checks(runner);
		SvnBranchResult found = Discover(scope, {}, checks);
		if (!found.ok) return refuse(found.error);
		const SvnBranchContext working = found.context;
		if (!SameSvnWorkingCopy(working, expected)) return refuse("The SVN working copy changed. Open the branch picker again.");
		const SvnBranchLocations locations = SvnBranchLocationsFor(working, layouts);
		if (!locations.ok) return refuse("UAM cannot place a branch for this repository path. Check the repository's layout in Settings.");
		// The new branch is switched to straight after it is created, so anything that would refuse that switch refuses first.
		bool unfinished = false;
		if (!checks.ReadyToSwitch(working, unfinished) || unfinished) return refuse(NotClean(checks, "Resolve changes, ignored/untracked paths, conflicts, externals and switched children before creating an SVN branch.", working, working.url, unfinished));
		if (!checks.NoExternals(working.directory)) return refuse("Resolve SVN external definitions before creating a branch.");
		std::string head, uuid, kind;
		if (!checks.Info("revision", working.repository, head, "HEAD") || !Probe::Numeric(head)) return refuse("Could not read the SVN repository's newest revision.");
		const std::string branches_url = working.repository + UrlPath(locations.branches.substr(1));
		if (!checks.Info("repos-uuid", branches_url, uuid, head) || uuid != working.uuid || !checks.Info("kind", branches_url, kind, head) || kind != "dir")
			return refuse("This repository has no " + locations.branches + " folder. Set its branches folder in Settings, under SVN repository layouts.");
		const std::string target = locations.branches + "/" + request.name;
		const std::string target_url = working.repository + UrlPath(target.substr(1));
		// Copying onto an existing folder would nest the copy inside it, so the name must be shown absent, not merely unreadable.
		// `--search` keeps the reply to the matching names however large the folder is; it matches regardless of letter case,
		// and a name differing only in case is refused too, since it collides in checkouts on macOS and Windows.
		const auto name_taken = [&](Probe& probe, const std::string& revision, bool& taken)
		{
			std::string listing;
			if (!probe.Run({"list", "--non-interactive", "--search", request.name, "--", branches_url + "@" + revision}, listing)) return false;
			taken = false;
			std::istringstream lines(listing);
			const auto folded = [](std::string value) { for (char& c : value) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c))); return value; };
			for (std::string line; std::getline(lines, line);)
			{
				while (!line.empty() && (line.back() == '\r' || line.back() == '/')) line.pop_back();
				taken = taken || folded(line) == folded(request.name);
			}
			return true;
		};
		bool taken = false;
		if (!name_taken(checks, head, taken)) return refuse("Could not check whether " + target + " exists. Check your access to the repository, then retry.");
		if (taken) return refuse("A branch named " + request.name + " already exists in " + locations.branches + ". Choose another name.");

		std::string source, source_url, source_revision;
		if (request.source == SvnBranchSource::WorkingCopy)
		{
			source = Location(working);
			if (source.empty() || source == "^/") return refuse("A branch cannot be created from the repository root. Copy from the main line instead.");
			source_url = working.url;
			source_revision = working.revision;
			if (!checks.SingleRevision(working.directory, working.revision))
				return refuse("Parts of this working copy are at other revisions. Update it first, or copy from the main line.");
			// A deletion committed from this working copy leaves no trace in it, yet URL@revision still has the file. A later
			// commit's deletion that is also missing on disk is that case; someone else's deletion is still on disk here.
			if (working.revision != head)
			{
				std::string log;
				std::vector<std::string> removed;
				if (!checks.Run({"log", "--non-interactive", "--xml", "--verbose", "--quiet", "-r", std::to_string(std::stoull(working.revision) + 1) + ":" + head, "--", working.url + "@" + head}, log) ||
				    !RemovedPaths(log, source.substr(1), removed))
					return refuse("This working copy is far behind " + source + ". Update it first, or copy from the main line.");
				// A remote working copy cannot be inspected from here, so any later deletion asks for an update first.
				if (!scope.host.empty() && !removed.empty())
					return refuse("A later commit deleted files under " + source + ". Update this working copy first, or copy from the main line.");
				for (const std::string& path : removed)
				{
					std::error_code ec;
					if (!std::filesystem::exists(std::filesystem::symlink_status(paths::PathFromUtf8(working.directory) / paths::PathFromUtf8(path), ec)))
						return refuse("This working copy deleted files in a later commit than its revision. Update it first, or copy from the main line.");
				}
			}
		}
		else
		{
			source = locations.main_line;
			source_url = working.repository + UrlPath(locations.main_line.substr(1));
			source_revision = head;
			if (!checks.Info("repos-uuid", source_url, uuid, head) || uuid != working.uuid || !checks.Info("kind", source_url, kind, head) || kind != "dir")
				return refuse("This repository has no " + locations.main_line + " folder. Set its trunk folder in Settings, under SVN repository layouts.");
			// The working copy's own externals were checked locally; the main line is read from the server, which can be slow.
			std::string properties, failure;
			if (!RunLong(runner, {"propget", "--non-interactive", "--xml", "--recursive", "svn:externals", "-r", head, "--", source_url + "@" + head}, kCopyTimeoutMs, properties, failure))
				return refuse("Could not check external definitions in " + source + ". Check your access to the repository, then retry.");
			static const std::regex empty_properties(R"(\s*<\?xml[^?]*\?>\s*<properties>\s*</properties>\s*)");
			if (!std::regex_match(properties, empty_properties)) return refuse("Resolve SVN external definitions in " + source + " before branching from it.");
		}
		if (target.starts_with(source + "/")) return refuse("A branch cannot be created inside the folder it copies. Check the repository's layout in Settings.");

		// One server-side commit; no --parents, so a missing branches folder can never be created by accident. A stoppable
		// runner must let it finish (SvnCommandRunsToItsEnd).
		std::string output, failure;
		const bool copied = RunLong(runner, {"copy", "--non-interactive", "--force-log", "-m", request.message, "--", source_url + "@" + source_revision, target_url}, kCopyTimeoutMs, output, failure);
		const std::string printed = copied ? PrintedRevision(output) : std::string{};
		// The oldest revision of the new path, however many commits follow it, is the copy that created it. This runs even
		// when the copy reported failure: a server can finish a commit after the client gave up.
		Probe confirm(runner);
		std::string log, committed;
		const bool confirmed = confirm.Run({"log", "--non-interactive", "--xml", "--verbose", "--stop-on-copy", "--limit", "1", "-r", "1:HEAD", "--", target_url + "@HEAD"}, log) &&
		    CopyCommitted(log, target.substr(1), source.substr(1), source_revision, committed) && (printed.empty() || printed == committed);
		if (!confirmed)
		{
			const std::string nested = target + "/" + SplitFolder(source).back();
			result.outcome = SvnBranchCreateOutcome::NeedsInspection;
			if (confirm.Info("kind", working.repository + UrlPath(nested.substr(1)), kind, "HEAD"))
				return refuse(target + " appeared while it was being created, so the copy went inside it as " + nested + ". Inspect the repository.");
			if (copied) return refuse("Created " + target + ", but the repository log does not confirm it was copied from " + Revisioned(source, source_revision) + ". Inspect it before switching.");
			bool exists = true;
			if (name_taken(confirm, "HEAD", exists) && !exists)
			{
				result.outcome = SvnBranchCreateOutcome::NotCreated;
				return refuse("SVN did not create " + target + ". Check the commit message and your access to the repository, then retry.");
			}
			return refuse("SVN did not confirm creating " + target + ". Inspect the repository before retrying.");
		}
		// From here the branch exists; a refusal says so and where the working copy is.
		result.outcome = SvnBranchCreateOutcome::CreatedNotSwitched;
		result.branches = {{request.name, target, false}};
		const std::string created = "Created " + Revisioned(target, committed) + " from " + Revisioned(source, source_revision) + ", but ";

		// The same guarded switch as folder selection, aimed at the commit just made rather than a fresh listing.
		Probe settle(runner);
		SvnBranchContext current;
		std::string scope_error;
		if (!VerifyScope(scope, scope_error) || !settle.Read(scope, current) || !SameSvnWorkingCopy(current, working) || !settle.Clean(current))
			return refuse(created + "the working copy was not switched. " + settle.Explain("It changed meanwhile. Switch to the branch from the picker once it is clean.", "Could not recheck it before switching."));
		bool unlocked = false;
		const auto unconfirmed = [&](const std::string& reason)
		{
			const std::string state = AfterSwitch(runner, scope, working, target_url, unlocked, current);
			if (Location(current) == target)
			{
				result.outcome = SvnBranchCreateOutcome::CreatedAndSwitched;
				result.branches.front().current = true;
			}
			return refuse(created + reason + " Nothing was rolled back. " + state);
		};
		if (!RunSwitch(runner, target_url, committed, working.directory, failure, unlocked))
			return unconfirmed("SVN did not confirm switching to it." + (failure.empty() ? "" : " " + failure));
		unlocked = true;
		Probe verify(runner);
		if (!verify.Read(scope, current) || Location(current) != target || current.uuid != working.uuid ||
		    current.repository != working.repository || current.revision != committed || !verify.Clean(current))
			return unconfirmed("SVN could not confirm that switching to it finished cleanly; inspect the working copy.");
		result.ok = true;
		result.outcome = SvnBranchCreateOutcome::CreatedAndSwitched;
		result.context = current;
		result.branches = {{request.name, target, true}};
		return result;
	}
}
