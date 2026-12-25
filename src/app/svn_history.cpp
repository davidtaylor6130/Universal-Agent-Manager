#include "app/svn_history.h"
#include "app/svn_branch_service.h"

#include "common/platform/platform_services.h"
#include "common/utils/string_utils.h"
#include "common/config/svn_layout_lookup.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <functional>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <system_error>
#include <utility>

namespace uam::svn_history
{
	namespace
	{
		constexpr std::size_t kMaxPathBytes = 4096;

		bool ParseRevision(std::string_view text, long long& revision)
		{
			const auto [end, code] = std::from_chars(text.data(), text.data() + text.size(), revision);
			return code == std::errc{} && end == text.data() + text.size() && revision > 0;
		}

		void AppendUtf8(std::string& out, const std::uint32_t code_point)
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
			else if (code_point < 0x110000)
			{
				out.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
				out.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
				out.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
			}
		}

		/// svn escapes only the five predefined entities and numeric character references.
		std::string Unescape(std::string_view text)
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
				std::uint32_t code_point = 0;
				bool known = true;
				if (name == "lt") out.push_back('<');
				else if (name == "gt") out.push_back('>');
				else if (name == "amp") out.push_back('&');
				else if (name == "quot") out.push_back('"');
				else if (name == "apos") out.push_back('\'');
				else if (name.size() > 1 && name[0] == '#')
				{
					const bool hex = name[1] == 'x' || name[1] == 'X';
					const std::string_view digits = name.substr(hex ? 2 : 1);
					const auto [end, code] = std::from_chars(digits.data(), digits.data() + digits.size(), code_point, hex ? 16 : 10);
					known = !digits.empty() && code == std::errc{} && end == digits.data() + digits.size();
					if (known) AppendUtf8(out, code_point);
				}
				else known = false;
				if (!known)
				{
					out.push_back(text[index++]);
					continue;
				}
				index = semicolon + 1;
			}
			return out;
		}

		/// Value of `name="..."` inside one start tag; empty when absent.
		std::string Attribute(std::string_view tag, std::string_view name)
		{
			for (std::size_t at = tag.find(name); at != std::string_view::npos; at = tag.find(name, at + 1))
			{
				const std::size_t value = at + name.size() + 2;
				if (at == 0 || (tag[at - 1] != ' ' && tag[at - 1] != '\n' && tag[at - 1] != '\t' && tag[at - 1] != '\r') || tag.substr(at + name.size(), 2) != "=\"") continue;
				const std::size_t end = tag.find('"', value);
				return end == std::string_view::npos ? std::string() : Unescape(tag.substr(value, end - value));
			}
			return {};
		}

		/// Text of the first `<name>...</name>` child; empty when absent.
		std::string ElementText(std::string_view block, std::string_view name)
		{
			const std::string open = "<" + std::string(name) + ">";
			const std::size_t start = block.find(open);
			if (start == std::string_view::npos) return {};
			const std::size_t end = block.find("</" + std::string(name) + ">", start);
			if (end == std::string_view::npos) return {};
			// Windows svn writes its XML through a text-mode stream, so a message's line breaks arrive as CRLF.
			std::string text;
			for (const char c : block.substr(start + open.size(), end - start - open.size()))
				if (c != '\r') text.push_back(c);
			return Unescape(text);
		}

		bool OutputLimited(const ProcessExecutionResult& result)
		{
			return result.output_truncated || result.error.find(uam::platform::kCapturedCommandOutputLimitError) != std::string::npos;
		}

		/// Every history, patch, update and origin failure reads the same way as the rest of the panel; each is shown, so logged.
		std::string Failure(const ProcessExecutionResult& result, std::string_view fallback, std::string_view operation)
		{
			LogSvnFailure(result, operation);
			return SvnFailureMessage(result, fallback);
		}

		bool Succeeded(const ProcessExecutionResult& result)
		{
			return result.ok && !result.timed_out && !result.canceled && result.exit_code == 0;
		}

		std::string PercentDecode(std::string_view text)
		{
			const auto hex = [](const char c) { return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1; };
			std::string out;
			for (std::size_t index = 0; index < text.size(); ++index)
			{
				if (text[index] == '%' && index + 2 < text.size() && hex(text[index + 1]) >= 0 && hex(text[index + 2]) >= 0)
				{
					out.push_back(static_cast<char>(hex(text[index + 1]) * 16 + hex(text[index + 2])));
					index += 2;
				}
				else out.push_back(text[index]);
			}
			return out;
		}

		struct WorkingCopy
		{
			std::string revision;
			/// Repository path of the working copy, such as `/branches/feat`; `/` at the repository root.
			std::string path;
			std::string root;
			std::string uuid;
		};

		/// One `svn info --xml` for everything the views need about the working copy; empty fields when it fails.
		WorkingCopy ReadWorkingCopy(const VcsCommandRunner& svn)
		{
			WorkingCopy copy;
			const ProcessExecutionResult result = svn({"info", "--xml", "--non-interactive", "--", "."}, kReadTimeoutMs);
			if (!Succeeded(result)) return copy;
			const std::string_view xml = result.output;
			const std::size_t entry = xml.find("<entry");
			const std::size_t entry_end = entry == std::string_view::npos ? entry : xml.find('>', entry);
			if (entry_end != std::string_view::npos) copy.revision = Attribute(xml.substr(entry, entry_end - entry), "revision");
			const std::string relative = ElementText(xml, "relative-url");
			if (relative.starts_with("^/")) copy.path = PercentDecode(std::string_view(relative).substr(1));
			copy.root = ElementText(xml, "root");
			copy.uuid = ElementText(xml, "uuid");
			return copy;
		}

		/// Percent-encodes every byte outside the URI unreserved set so svn reads the path literally, `@` and `%` included.
		std::string EncodeRepositoryPath(std::string_view path)
		{
			static constexpr char hex[] = "0123456789ABCDEF";
			std::string out;
			for (const char raw : path)
			{
				const unsigned char byte = static_cast<unsigned char>(raw);
				const bool plain = (byte >= 'A' && byte <= 'Z') || (byte >= 'a' && byte <= 'z') || (byte >= '0' && byte <= '9') || byte == '-' || byte == '.' || byte == '_' || byte == '~' || byte == '/';
				if (plain) out.push_back(raw);
				else
				{
					out.push_back('%');
					out.push_back(hex[byte >> 4]);
					out.push_back(hex[byte & 0x0F]);
				}
			}
			return out;
		}

		/// `^/path@revision`, encoded so svn reads every byte of the path literally.
		std::string RepositoryTarget(std::string_view path, std::string_view revision)
		{
			return "^" + EncodeRepositoryPath(path) + "@" + std::string(revision);
		}

		std::string HeadTarget(std::string_view repository_path)
		{
			return RepositoryTarget(repository_path, "HEAD");
		}

		/// An update line is four status columns, a space and the path; `C` in any column is a conflict. The columns
		/// are the same in every locale, unlike the "Summary of conflicts" text.
		bool ReportsConflict(std::string_view output)
		{
			for (std::size_t start = 0; start < output.size();)
			{
				std::size_t end = output.find('\n', start);
				if (end == std::string_view::npos) end = output.size();
				const std::string_view line = output.substr(start, end - start);
				start = end + 1;
				if (line.size() < 6 || line[4] != ' ') continue;
				const std::string_view columns = line.substr(0, 4);
				if (columns.find_first_not_of(" ADUCGERB") == std::string_view::npos && columns.find('C') != std::string_view::npos) return true;
			}
			return false;
		}
	} // namespace

	std::vector<VcsHistoryEntry> ParseLogXml(std::string_view xml, const std::size_t max_paths)
	{
		std::vector<VcsHistoryEntry> entries;
		constexpr std::string_view kEntryEnd = "</logentry>";
		for (std::size_t start = xml.find("<logentry"); start != std::string_view::npos;)
		{
			const std::size_t end = xml.find(kEntryEnd, start);
			if (end == std::string_view::npos) break;
			const std::string_view block = xml.substr(start, end - start);
			start = xml.find("<logentry", end);
			const std::size_t head_end = block.find('>');
			if (head_end == std::string_view::npos) continue;
			VcsHistoryEntry entry;
			entry.revision = Attribute(block.substr(0, head_end), "revision");
			long long revision = 0;
			if (!ParseRevision(entry.revision, revision)) continue;
			entry.author = ElementText(block, "author");
			entry.date = ElementText(block, "date");
			entry.message = ElementText(block, "msg");
			for (std::size_t at = block.find("<path"); at != std::string_view::npos; at = block.find("<path", at + 1))
			{
				const std::size_t tag_end = block.find('>', at);
				// `<paths>` shares the prefix.
				if (tag_end == std::string_view::npos || at + 5 >= block.size() || block[at + 5] == 's') continue;
				const std::size_t close = block.find("</path>", tag_end);
				if (close == std::string_view::npos) break;
				if (entry.paths.size() >= max_paths)
				{
					++entry.paths_omitted;
					continue;
				}
				const std::string_view tag = block.substr(at, tag_end - at);
				entry.paths.push_back({Attribute(tag, "action"), Unescape(block.substr(tag_end + 1, close - tag_end - 1)), Attribute(tag, "kind"), Attribute(tag, "copyfrom-path"), Attribute(tag, "copyfrom-rev")});
			}
			entries.push_back(std::move(entry));
		}
		return entries;
	}

	VcsHistoryPage Log(const VcsCommandRunner& svn, const VcsHistoryRequest& request)
	{
		VcsHistoryPage page;
		const bool newest = request.before.empty();
		long long before = 0;
		if (!newest && !ParseRevision(request.before, before))
		{
			page.error = "The history position is not a revision number.";
			return page;
		}
		const int limit = std::clamp(request.limit, 1, kMaxPageSize);
		const std::string search = uam::strings::Trim(request.search);
		const auto run = [&](const std::string& from, const bool verbose, const int count)
		{
			// One extra entry tells whether another page exists. Revision 0 never changes a path, so it only keeps an empty repository from being an error.
			std::vector<std::string> args = {"log", "--xml", "--non-interactive", "--limit", std::to_string(count + 1), "--revision", from + ":0"};
			if (verbose) args.push_back("--verbose");
			if (!search.empty()) args.insert(args.end(), {"--search", search});
			args.insert(args.end(), {"--", "."});
			return svn(args, kReadTimeoutMs);
		};
		std::string from = newest ? "HEAD" : request.before;
		ProcessExecutionResult result = run(from, true, limit);
		if (newest && !Succeeded(result) && !OutputLimited(result) && !result.canceled && !result.timed_out)
		{
			// The working copy's path may no longer exist at HEAD (a deleted or moved branch); its own history still does.
			const ProcessExecutionResult base = run("BASE", true, limit);
			if (Succeeded(base) || OutputLimited(base))
			{
				from = "BASE";
				result = base;
			}
		}
		const bool limited = OutputLimited(result);
		if (!Succeeded(result) && !limited)
		{
			page.error = Failure(result, "SVN could not read this working copy's history.", "log");
			return page;
		}
		page.entries = ParseLogXml(result.output);
		bool more = page.entries.size() > static_cast<std::size_t>(limit);
		if (limited)
		{
			more = true;
			if (page.entries.empty())
			{
				// One revision's changed paths alone exceed the capture limit: list it without them.
				const ProcessExecutionResult brief = run(from, false, 1);
				if (!Succeeded(brief))
				{
					page.error = Failure(brief, "SVN could not read this working copy's history.", "log");
					return page;
				}
				page.entries = ParseLogXml(brief.output);
				more = page.entries.size() > 1;
				if (more) page.entries.resize(1);
				for (VcsHistoryEntry& entry : page.entries) entry.paths_omitted = 1;
			}
		}
		else if (more) page.entries.resize(static_cast<std::size_t>(limit));
		long long last = 0;
		if (more && !page.entries.empty() && ParseRevision(page.entries.back().revision, last) && last > 1) page.next = std::to_string(last - 1);
		if (newest)
		{
			const WorkingCopy copy = ReadWorkingCopy(svn);
			page.working_revision = copy.revision;
			page.location = copy.path.empty() ? std::string() : "^" + copy.path;
			page.repository_root = copy.root;
			page.repository_uuid = copy.uuid;
		}
		return page;
	}

	std::string RevisionDiff(const VcsCommandRunner& svn, const std::string_view revision, const std::string_view path, std::string& error)
	{
		long long number = 0;
		const bool unsafe_path = path.size() < 2 || path.size() > kMaxPathBytes || path.front() != '/' ||
		    std::ranges::any_of(path, [](const char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; });
		if (!ParseRevision(revision, number) || unsafe_path)
		{
			error = "Select a changed path from a listed revision.";
			return {};
		}
		const std::string target = "^" + EncodeRepositoryPath(path) + "@";
		// A path the revision deleted exists only at the revision before it. `--depth empty` keeps a folder to its own property changes.
		ProcessExecutionResult first;
		for (const long long peg : {number, number - 1})
		{
			if (peg < 1) break;
			const ProcessExecutionResult result = svn({"diff", "--internal-diff", "--non-interactive", "--depth", "empty", "--change", std::to_string(number), "--", target + std::to_string(peg)}, kReadTimeoutMs);
			if (OutputLimited(result))
			{
				error = "This change is too large to show here.";
				return {};
			}
			if (Succeeded(result)) return result.output;
			if (result.canceled || result.timed_out)
			{
				error = Failure(result, "", "diff");
				return {};
			}
			if (peg == number) first = result;
		}
		error = Failure(first, "SVN could not produce this change.", "diff");
		return {};
	}

	namespace
	{
		/// Local runs merge svn's stderr into `output`; the SSH runner keeps it in `error`, so both are read.
		std::string UpdateText(const ProcessExecutionResult& result)
		{
			return result.error.empty() ? result.output : result.output + "\n" + result.error;
		}

		/// `error` may hold svn's own stderr (SSH), but nothing else: a transport or runner message makes the outcome unknown.
		bool OnlySvnDiagnostics(std::string_view text)
		{
			for (std::size_t start = 0; start < text.size();)
			{
				std::size_t end = text.find('\n', start);
				if (end == std::string_view::npos) end = text.size();
				std::string_view line = text.substr(start, end - start);
				start = end + 1;
				if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
				if (!line.empty() && !line.starts_with("svn: ")) return false;
			}
			return true;
		}
		/// Whether svn exited with errors, all of them `code`, rather than being stopped, cut off or failing in another way.
		bool EndedOnlyWith(const ProcessExecutionResult& result, std::string_view code)
		{
			if (Succeeded(result) || result.timed_out || result.canceled || OutputLimited(result) || result.exit_code != 1) return false;
			bool found = false;
			const std::string text = UpdateText(result);
			const std::string_view all = text;
			for (std::size_t at = all.find("svn: E"); at != std::string_view::npos; at = all.find("svn: E", at + 1))
			{
				if (!all.substr(at + 5).starts_with(code)) return false;
				found = true;
			}
			return found;
		}

		/// `svn merge` merges a source in steps when some of its revisions are already merged. A step that ends in conflicts is
		/// recorded and ends the command with E155015; the revisions after it stay eligible for the next merge.
		bool MergeStoppedAtConflicts(const ProcessExecutionResult& result)
		{
			return EndedOnlyWith(result, "E155015");
		}
	} // namespace

	bool UpdateFinished(const ProcessExecutionResult& result)
	{
		// Externals are processed after the working copy itself, so an E205011 alone means only externals were left behind.
		return Succeeded(result) || (OnlySvnDiagnostics(result.error) && EndedOnlyWith(result, "E205011"));
	}

	bool NotVersioned(const ProcessExecutionResult& result)
	{
		// W155010: node not found; E155007 / E155010: not a working copy or not under version control.
		const std::string text = UpdateText(result);
		return text.find("W155010") != std::string::npos || text.find("E155007") != std::string::npos || text.find("E155010") != std::string::npos;
	}

	std::vector<std::string> ExternalUpdateWarnings(const std::string_view output)
	{
		std::vector<std::string> warnings;
		for (std::size_t start = 0; start < output.size();)
		{
			std::size_t end = output.find('\n', start);
			if (end == std::string_view::npos) end = output.size();
			std::string_view line = output.substr(start, end - start);
			start = end + 1;
			const std::size_t code = line.find("svn: warning: W205011:");
			if (code == std::string_view::npos) continue;
			line.remove_prefix(code);
			// "Error handling externals definition for 'name':"; the name sits between the first and last quote.
			const std::size_t open = line.find('\'');
			const std::size_t close = line.rfind('\'');
			std::string warning = open != std::string_view::npos && close > open + 1
			    ? "External '" + std::string(line.substr(open + 1, close - open - 1)) + "' could not be updated."
			    : std::string("An external could not be updated.");
			if (std::ranges::find(warnings, warning) == warnings.end()) warnings.push_back(std::move(warning));
		}
		return warnings;
	}

	namespace
	{
		/// The next line of `text`, without its line break; false at the end.
		bool NextLine(std::string_view& text, std::string_view& line)
		{
			if (text.empty()) return false;
			const std::size_t end = std::min(text.find('\n'), text.size());
			line = text.substr(0, end);
			text.remove_prefix(std::min(end + 1, text.size()));
			if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
			return true;
		}

		/// Revision ranges by the repository path they were merged from.
		using MergedRevisions = std::map<std::string, std::vector<std::pair<long long, long long>>>;

		/// Reads the rows of a merge record: `   Merged /trunk:r3-6,9`, whose verb follows svn's language.
		MergedRevisions ReadMergedRevisions(std::string_view text)
		{
			MergedRevisions merged;
			for (std::string_view line; NextLine(text, line);)
			{
				const std::size_t path = line.find('/');
				const std::size_t colon = line.rfind(":r");
				if (path == std::string_view::npos || colon == std::string_view::npos || colon < path) continue;
				std::string_view ranges = line.substr(colon + 2);
				while (!ranges.empty())
				{
					const std::size_t comma = std::min(ranges.find(','), ranges.size());
					std::string_view range = ranges.substr(0, comma);
					ranges.remove_prefix(std::min(comma + 1, ranges.size()));
					if (range.ends_with('*')) range.remove_suffix(1);
					const std::size_t dash = std::min(range.find('-'), range.size());
					long long first = 0, last = 0;
					if (ParseRevision(range.substr(0, dash), first) && ParseRevision(dash == range.size() ? range : range.substr(dash + 1), last))
						merged[std::string(line.substr(path, colon - path))].emplace_back(first, last);
				}
			}
			return merged;
		}

		/// The root's property diff while a merge waits to be committed, naming the merged paths and revisions; empty when none
		/// waits. svn marks changed properties `M`, or `C` when the merge left another root property in conflict.
		std::string PendingMergeRecord(const VcsCommandRunner& svn, const std::vector<VcsChangedFile>& files)
		{
			if (std::ranges::none_of(files, [](const VcsChangedFile& file) { return file.path == "." && file.status.size() > 1 && (file.status[1] == 'M' || file.status[1] == 'C'); })) return {};
			const ProcessExecutionResult diff = svn({"diff", "--internal-diff", "--properties-only", "--depth", "empty", "--non-interactive", "--", "."}, kReadTimeoutMs);
			return Succeeded(diff) && diff.output.find("svn:mergeinfo") != std::string::npos ? diff.output : std::string();
		}

		/// The newest commit on the working copy's own path while any of the working copy is older: svn then refuses to commit its
		/// root, and so a merge. Empty when it is up to date, or with `error` when svn could not say.
		std::string NewerCommit(const VcsCommandRunner& svn, const WorkingCopy& copy, std::string& error)
		{
			const ProcessExecutionResult changed = svn({"info", "--show-item", "last-changed-revision", "--non-interactive", "--", HeadTarget(copy.path)}, kReadTimeoutMs);
			// An update that was stopped leaves items at the older revision (`3:5`) under a root that already says the newer one.
			const ProcessExecutionResult version = svn({"svnversion", "-n", "."}, kReadTimeoutMs);
			const std::string range = Succeeded(version) ? ParseSvnVersion(version.output) : std::string();
			long long newest = 0, oldest = 0;
			if (!Succeeded(changed) || !ParseRevision(uam::strings::Trim(changed.output), newest) || !ParseRevision(range.empty() ? copy.revision : range.substr(0, range.find(':')), oldest))
			{
				error = Failure(changed, "SVN could not read the newest revision of this working copy's branch.", "info");
				return {};
			}
			return newest > oldest ? std::to_string(newest) : std::string();
		}

		std::vector<std::string> ParseEligibleRevisions(std::string_view output)
		{
			std::vector<long long> numbers;
			for (std::size_t start = 0; start < output.size();)
			{
				std::size_t end = output.find('\n', start);
				if (end == std::string_view::npos) end = output.size();
				std::string_view line = output.substr(start, end - start);
				start = end + 1;
				while (!line.empty() && (line.back() == '\r' || line.back() == ' ' || line.back() == '*')) line.remove_suffix(1);
				long long number = 0;
				if (line.size() > 1 && line.front() == 'r' && ParseRevision(line.substr(1), number)) numbers.push_back(number);
			}
			std::ranges::sort(numbers, std::greater<>());
			numbers.erase(std::unique(numbers.begin(), numbers.end()), numbers.end());
			std::vector<std::string> revisions;
			for (const long long number : numbers) revisions.push_back(std::to_string(number));
			return revisions;
		}

		/// Revisions of `from` merge tracking would still merge into `to` or into anything inside it: a folder or file with its own
		/// merge record can lack a revision its root already has, and svn then refuses to reintegrate. False when merge tracking cannot be read.
		bool EligibleCount(const VcsCommandRunner& svn, const std::string& from, const std::string& to, std::size_t& count)
		{
			const ProcessExecutionResult eligible = svn({"mergeinfo", "--show-revs", "eligible", "--recursive", "--non-interactive", "--", from, to}, kReadTimeoutMs);
			if (!Succeeded(eligible)) return false;
			count = ParseEligibleRevisions(eligible.output).size();
			return true;
		}

		/// Whether everything the uncommitted merge in `record` brings in is already merged on the branch, because the same merge was
		/// committed from elsewhere. An update would then leave no merge to commit or abort, only conflicts with its files.
		bool MergeAlreadyCommitted(const VcsCommandRunner& svn, const WorkingCopy& copy, const std::string& record)
		{
			bool committed = false;
			for (const auto& [source, ranges] : ReadMergedRevisions(record))
			{
				long long last = 0;
				for (const auto& range : ranges) last = std::max(last, range.second);
				std::size_t left = 0;
				// A source that cannot be read, such as a branch of a branch, says nothing either way.
				if (!EligibleCount(svn, RepositoryTarget(source, std::to_string(last)), HeadTarget(copy.path), left)) continue;
				if (left > 0) return false;
				committed = true;
			}
			return committed;
		}

		constexpr std::string_view kMergeAlreadyCommitted = "The same merge was already committed to this branch from elsewhere. Abort this merge, then update.";
	} // namespace

	bool MergePending(const VcsCommandRunner& svn, const std::vector<VcsChangedFile>& files)
	{
		return !PendingMergeRecord(svn, files).empty();
	}

	VcsUpdateResult Update(const VcsCommandRunner& svn)
	{
		VcsUpdateResult update;
		// svn reports "At revision N." for a folder it does not track and changes nothing, so that is refused instead.
		const ProcessExecutionResult kind = svn({"info", "--non-interactive", "--show-item", "kind", "--", "."}, kReadTimeoutMs);
		if (!Succeeded(kind))
		{
			update.error = kind.canceled ? "Canceled." : NotVersioned(kind) ? std::string(kNotVersionedFolder) : Failure(kind, "SVN could not read this working copy.", "info");
			return update;
		}
		// Updating mid-merge would mix new revisions into the merge's uncommitted merge tracking, so only the update without which
		// svn refuses to commit the merge runs: the one that brings in newer commits on this same branch.
		const ProcessExecutionResult root = svn({"status", "--depth", "empty", "--non-interactive", "--", "."}, kReadTimeoutMs);
		const std::string record = Succeeded(root) ? PendingMergeRecord(svn, ParseSvnStatusOutput(root.output)) : std::string();
		if (root.output.starts_with('!') && UnfinishedSwitch(svn({"status", "--quiet", "--ignore-externals", "--non-interactive", "--", "."}, kReadTimeoutMs).output, [&svn] { return svn(kRevisionListing, kReadTimeoutMs).output; }))
		{
			update.error = std::string(kUnfinishedSwitch);
			return update;
		}
		if (!record.empty())
		{
			std::string unread;
			const WorkingCopy copy = ReadWorkingCopy(svn);
			if (NewerCommit(svn, copy, unread).empty()) update.error = unread.empty() ? std::string(kUpdateDuringMerge) : unread;
			else if (MergeAlreadyCommitted(svn, copy, record)) update.error = std::string(kMergeAlreadyCommitted);
			if (!update.error.empty()) return update;
		}
		const ProcessExecutionResult result = svn({"update", "--non-interactive", "--accept", "postpone", "--", "."}, kUpdateTimeoutMs);
		update.output = uam::strings::Trim(result.output);
		if (!UpdateFinished(result))
		{
			update.error = result.canceled ? "The update was stopped; run it again, after svn cleanup if the working copy is locked."
			    : Failure(result, "SVN could not update this working copy.", "update");
			return update;
		}
		update.ok = true;
		update.conflicts = ReportsConflict(result.output);
		update.warnings = ExternalUpdateWarnings(UpdateText(result));
		update.revision = ReadWorkingCopy(svn).revision;
		return update;
	}

	bool UnfinishedSwitch(const std::string_view status_output, const std::function<std::string()>& revisions)
	{
		bool incomplete = false, follows_other = false;
		std::vector<std::string> switched;
		for (std::size_t start = 0; start < status_output.size();)
		{
			const std::size_t end = (std::min)(status_output.find('\n', start), status_output.size());
			const std::string_view line = status_output.substr(start, end - start);
			start = end + 1;
			if (line.size() < 9 || line[7] != ' ') continue;
			incomplete = incomplete || (line[0] == '!' && uam::strings::Trim(line.substr(8)) == ".");
			follows_other = follows_other || line[4] == 'S';
			// A file external has a revision of its own too.
			if (line[4] == 'S' || line[4] == 'X') switched.push_back(uam::strings::Trim(line.substr(8)));
		}
		return incomplete && follows_other && !SvnUpdateStopped(revisions(), switched);
	}

	bool IsExternalFile(const VcsChangedFile& file)
	{
		return file.status.size() > 4 && file.status[4] == 'X';
	}

	bool IsConflicted(const VcsChangedFile& file)
	{
		const std::string& code = file.status;
		return (!code.empty() && code[0] == 'C') || (code.size() > 1 && code[1] == 'C') || (code.size() > 6 && code[6] == 'C');
	}

	namespace
	{
		/// Windows svn spells status rows and `info` paths with `\`; compare both with `/`.
		std::string ForwardSlashes(std::string path)
		{
			std::ranges::replace(path, '\\', '/');
			return path;
		}

		std::string JoinRelative(const std::string& directory, std::string_view name)
		{
			return directory.empty() || directory == "." ? std::string(name) : directory + "/" + std::string(name);
		}

		std::string ParentRelative(const std::string& path)
		{
			const std::size_t slash = path.rfind('/');
			return slash == std::string::npos ? std::string() : path.substr(0, slash);
		}

		bool SafeRelativePath(std::string_view path)
		{
			if (path.empty() || path.size() > kMaxPathBytes || path.front() == '/' || path.front() == '\\' || (path.size() > 1 && path[1] == ':')) return false;
			if (std::ranges::any_of(path, [](const char c) { return static_cast<unsigned char>(c) < 0x20 || c == 0x7F; })) return false;
			const std::string slashed = ForwardSlashes(std::string(path));
			for (std::size_t start = 0; start <= slashed.size();)
			{
				std::size_t end = slashed.find('/', start);
				if (end == std::string::npos) end = slashed.size();
				const std::string_view component = std::string_view(slashed).substr(start, end - start);
				if (component == ".." || component == ".svn") return false;
				start = end + 1;
			}
			return true;
		}

		constexpr std::size_t kConflictTargetsPerInfo = 100;

		constexpr int kMaxReplacedItems = 8;

		/// What an update brought in where an unversioned item of the same name already was.
		struct BlockedAdd
		{
			std::string repository_path;
			std::string revision;
			bool folder = false;
		};

		/// Reads that tree conflict from one `<entry>` of `svn info --xml`; nothing for every other conflict. svn keeps the person's
		/// item on disk and schedules the repository's for deletion, so resolving as it stands and committing would delete it.
		std::optional<BlockedAdd> ReadBlockedAdd(std::string_view entry)
		{
			for (std::size_t at = entry.find("<tree-conflict"); at != std::string_view::npos; at = entry.find("<tree-conflict", at + 1))
			{
				const std::string_view conflict = entry.substr(at, entry.find("</tree-conflict>", at) - at);
				const std::string_view tag = conflict.substr(0, conflict.find('>'));
				if (Attribute(tag, "reason") != "unversioned" || Attribute(tag, "action") != "add") continue;
				BlockedAdd add;
				for (std::size_t version = conflict.find("<version"); version != std::string_view::npos; version = conflict.find("<version", version + 1))
				{
					const std::string_view side = conflict.substr(version, conflict.find('>', version) - version);
					if (Attribute(side, "side") != "source-right") continue;
					add = {"/" + Attribute(side, "path-in-repos"), Attribute(side, "revision"), Attribute(side, "kind") == "dir"};
				}
				return add;
			}
			return std::nullopt;
		}
	} // namespace

	std::vector<std::string> ParseConflictLeftovers(const std::string_view xml)
	{
		std::vector<std::string> leftovers;
		const auto add = [&](std::string path) { if (std::ranges::find(leftovers, path) == leftovers.end()) leftovers.push_back(std::move(path)); };
		constexpr std::string_view kEntryEnd = "</entry>";
		for (std::size_t start = xml.find("<entry"); start != std::string_view::npos;)
		{
			const std::size_t end = xml.find(kEntryEnd, start);
			if (end == std::string_view::npos) break;
			const std::string_view block = xml.substr(start, end - start);
			start = xml.find("<entry", end);
			const std::size_t head_end = block.find('>');
			if (head_end == std::string_view::npos) continue;
			const std::string_view head = block.substr(0, head_end);
			const std::string path = ForwardSlashes(Attribute(head, "path"));
			const bool folder = Attribute(head, "kind") == "dir";
			if (path.empty() || path.starts_with('/') || (path.size() > 1 && path[1] == ':')) continue;
			// Leftovers sit beside a file, and inside a folder (its property conflicts' `dir_conflicts.prej`).
			const std::string directory = folder ? path : ParentRelative(path);
			for (const std::string_view element : {"prev-base-file", "prev-wc-file", "cur-base-file", "prop-file"})
			{
				const std::string open = "<" + std::string(element) + ">";
				for (std::size_t at = block.find(open); at != std::string_view::npos; at = block.find(open, at + 1))
				{
					const std::size_t value = at + open.size();
					const std::size_t close = block.find('<', value);
					if (close == std::string_view::npos) break;
					const std::string absolute = ForwardSlashes(Unescape(block.substr(value, close - value)));
					const std::string name = absolute.substr(absolute.rfind('/') + 1);
					if (!name.empty() && name != "." && name != "..") add(JoinRelative(directory, name));
				}
			}
			// svn 1.14 names the text conflict's `.rN` as the property reject file of an item with both conflicts, so the
			// usual reject file is matched by name as well.
			if (block.find("type=\"property\"") != std::string_view::npos)
				add(folder ? JoinRelative(path, "dir_conflicts.prej") : path + ".prej");
		}
		return leftovers;
	}

	bool ConflictLeftovers(const VcsCommandRunner& svn, const std::vector<VcsChangedFile>& files, std::vector<std::string>& leftovers, std::string& error, std::vector<std::string>* blocking)
	{
		leftovers.clear();
		std::vector<std::string> conflicted;
		for (const VcsChangedFile& file : files)
			if (IsConflicted(file)) conflicted.push_back(file.path);
		if (conflicted.empty()) return true;
		std::vector<std::string> named;
		for (std::size_t first = 0; first < conflicted.size(); first += kConflictTargetsPerInfo)
		{
			std::vector<std::string> args = {"info", "--xml", "--non-interactive", "--"};
			for (std::size_t index = first; index < std::min(conflicted.size(), first + kConflictTargetsPerInfo); ++index) args.push_back(conflicted[index] + "@");
			const ProcessExecutionResult result = svn(args, kReadTimeoutMs);
			if (!Succeeded(result))
			{
				error = Failure(result, "SVN could not read its conflict details.", "info");
				return false;
			}
			for (std::string& path : ParseConflictLeftovers(result.output)) named.push_back(std::move(path));
			if (blocking == nullptr) continue;
			const std::string_view xml = result.output;
			for (std::size_t at = xml.find("<entry"); at != std::string_view::npos; at = xml.find("<entry", at + 1))
			{
				const std::string_view entry = xml.substr(at, xml.find("</entry>", at) - at);
				if (ReadBlockedAdd(entry)) blocking->push_back(ForwardSlashes(Attribute(entry.substr(0, entry.find('>')), "path")));
			}
		}
		for (const VcsChangedFile& file : files)
			if (file.status == "?" && std::ranges::find(named, ForwardSlashes(file.path)) != named.end()) leftovers.push_back(file.path);
		return true;
	}

	std::string WorkingCopyRoot(const std::string_view xml) { return ElementText(xml, "wcroot-abspath"); }

	std::map<std::string, std::string> Kinds(const VcsCommandRunner& svn, const std::vector<std::string>& paths)
	{
		std::map<std::string, std::string> kinds;
		for (std::size_t first = 0; first < paths.size(); first += kConflictTargetsPerInfo)
		{
			std::vector<std::string> args = {"info", "--xml", "--non-interactive", "--"};
			for (std::size_t index = first; index < std::min(paths.size(), first + kConflictTargetsPerInfo); ++index) args.push_back(paths[index] + "@");
			const std::string xml = svn(args, kReadTimeoutMs).output;
			for (std::size_t at = xml.find("<entry"); at != std::string::npos; at = xml.find("<entry", at + 1))
			{
				const std::string_view head = std::string_view(xml).substr(at, xml.find('>', at) - at);
				kinds[ForwardSlashes(Attribute(head, "path"))] = Attribute(head, "kind");
			}
		}
		return kinds;
	}


	namespace
	{
		/// Settles a BlockedAdd by keeping the person's item as an edit of the repository's (`keep`), or by taking the repository's
		/// and leaving theirs beside it, unversioned. svn has no single command for either. Their item is never overwritten: until
		/// the last step it is on disk, and a step that fails never leaves the repository's scheduled for deletion without saying so.
		std::string ResolveBlockedAdd(const VcsCommandRunner& svn, const std::string& path, const BlockedAdd& add, const bool keep, std::string& output)
		{
			const std::string target = path + "@";
			std::string failure;
			const auto run = [&](std::vector<std::string> args)
			{
				args.insert(args.begin() + 1, "--non-interactive");
				const ProcessExecutionResult result = svn(args, kUpdateTimeoutMs);
				if (!Succeeded(result)) failure = result.canceled ? "Canceled." : Failure(result, "SVN could not resolve this conflict.", args.front());
				return Succeeded(result);
			};
			// svn takes the item out again only by going back to before it existed, also when it replaced an older one of that name.
			long long before = -1;
			const auto find_before = [&]
			{
				std::string revision = add.revision;
				for (int line = 0; line < kMaxReplacedItems; ++line)
				{
					const ProcessExecutionResult first = svn({"log", "--xml", "--quiet", "--non-interactive", "--stop-on-copy", "--limit", "1", "--revision", "0:" + revision, "--", RepositoryTarget(add.repository_path, revision)}, kReadTimeoutMs);
					if (line > 0 && !Succeeded(first) && UpdateText(first).find("E160013") != std::string::npos) return true;
					const std::vector<VcsHistoryEntry> entries = Succeeded(first) ? ParseLogXml(first.output, 0) : std::vector<VcsHistoryEntry>();
					long long created = 0;
					if (entries.empty() || !ParseRevision(entries.front().revision, created) || created < 1)
					{
						failure = Failure(first, "SVN could not read when this item was added.", "log");
						return false;
					}
					before = created - 1;
					if (before == 0) return true;
					revision = std::to_string(before);
				}
				failure = "SVN could not read when this item was added.";
				return false;
			};
			std::string beside;
			if (keep)
			{
				if (!find_before()) return failure;
			}
			else
			{
				for (int number = 1; number <= 20 && beside.empty(); ++number)
				{
					const std::string name = path + (number == 1 ? ".local" : ".local-" + std::to_string(number));
					// Lists what is there in any state, and nothing when nothing is.
					const ProcessExecutionResult taken = svn({"status", "--verbose", "--no-ignore", "--non-interactive", "--depth", "empty", "--", name + "@"}, kReadTimeoutMs);
					if (!Succeeded(taken)) return Failure(taken, "SVN could not check what is on disk.", "status");
					if (uam::strings::Trim(taken.output).empty()) beside = name;
				}
				if (beside.empty()) return "Move or rename '" + path + "' yourself, then resolve this conflict: every name UAM would keep it under is taken.";
			}
			const auto back = [&]
			{
				return run({"update", "--ignore-externals", "--accept", "postpone", "--revision", std::to_string(before), "--", target}) && run({"resolve", "--accept", "working", "--", target});
			};
			if (!run({"resolve", "--accept", "working", "--", target})) return failure;
			// The conflict is gone now while the repository's item is still scheduled for deletion, so a failure brings the conflict back,
			// or else lets the person's item replace the repository's.
			const auto undone = [&]
			{
				const std::string reason = failure + (failure.ends_with('.') ? "" : ".");
				if (before >= 0 || find_before())
				{
					run({"delete", "--force", "--keep-local", "--", target});
					if (back())
					{
						if (run({"update", "--ignore-externals", "--accept", "postpone", "--revision", add.revision, "--", target})) return reason + " Nothing was changed, and the conflict is still there.";
						return reason + " Your version of '" + path + "' is as it was. Update again to get the repository's.";
					}
				}
				if (run({"add", "--force", "--no-auto-props", "--", target})) return reason + " Your version of '" + path + "' was kept, and committing it now would replace the repository's.";
				return reason + " Your version of '" + path + "' is still on disk, but committing this row now would delete the repository's. Do not commit it yet.";
			};
			if (keep)
			{
				if (!back()) return undone();
				if (!run({"update", "--ignore-externals", "--force", "--accept", "postpone", "--revision", add.revision, "--", target})) return failure;
				const ProcessExecutionResult state = svn({"status", "--non-interactive", "--depth", "empty", "--", target}, kReadTimeoutMs);
				const std::vector<VcsChangedFile> rows = ParseSvnStatusOutput(state.output);
				if (!Succeeded(state) || (!rows.empty() && rows.front().status.starts_with('D') && !IsConflicted(rows.front())))
				{
					failure = "SVN could not keep this as a change to the repository's item.";
					return undone();
				}
				if (!rows.empty() && IsConflicted(rows.front()))
					return "'" + path + "' is a " + (add.folder ? "folder in the repository and a file here" : "file in the repository and a folder here") + ", so yours cannot be kept as an edit of it. Use the repository version; yours is then kept beside it.";
				output = "Your version of '" + path + "' is kept as a change to the repository's.";
				return {};
			}
			if (!run({"add", "--force", "--no-ignore", "--no-auto-props", "--", target}) || !run({"move", "--", target, beside})) return undone();
			if (!run({"revert", "--depth", "infinity", "--", target, beside + "@"})) return failure + (failure.ends_with('.') ? "" : ".") + " Your version is now '" + beside + "'.";
			output = "Your version of '" + path + "' was kept as '" + beside + "', which SVN does not track.";
			return {};
		}
	} // namespace

	std::string Resolve(const VcsCommandRunner& svn, const std::string_view path, const std::string_view accept, std::string& output)
	{
		output.clear();
		if (accept != "working" && accept != "theirs-full" && accept != "mine-full") return "Choose how to resolve this conflict.";
		if (!SafeRelativePath(path)) return "Select a conflicted path in this workspace.";
		const std::string target = std::string(path) + "@";
		const ProcessExecutionResult state = svn({"status", "--non-interactive", "--depth", "empty", "--", target}, kReadTimeoutMs);
		if (!Succeeded(state)) return Failure(state, "SVN could not read this path's status.", "status");
		const std::vector<VcsChangedFile> rows = ParseSvnStatusOutput(state.output);
		if (rows.empty() || !IsConflicted(rows.front())) return "This path is no longer conflicted. Refresh the changed files.";
		const std::string& code = rows.front().status;
		const bool content_conflict = code[0] == 'C' || (code.size() > 1 && code[1] == 'C');
		// svn applies a whole-file choice only to text and property conflicts (W195024 otherwise).
		if (!content_conflict)
		{
			const ProcessExecutionResult info = svn({"info", "--xml", "--non-interactive", "--", target}, kReadTimeoutMs);
			if (!Succeeded(info)) return Failure(info, "SVN could not read its conflict details.", "info");
			if (const std::optional<BlockedAdd> add = ReadBlockedAdd(info.output))
			{
				if (accept == "working") return "Choose which version to keep: marking this resolved as it is would delete the repository's '" + std::string(path) + "' with the next commit.";
				return ResolveBlockedAdd(svn, std::string(path), *add, accept == "mine-full", output);
			}
		}
		if (!content_conflict && accept != "working") return "A tree conflict can only be marked resolved with the working copy as it is.";
		const ProcessExecutionResult result = svn({"resolve", "--non-interactive", "--accept", std::string(accept), "--", target}, kReadTimeoutMs);
		output = uam::strings::Trim(result.output);
		if (!Succeeded(result)) return result.canceled ? "Canceled." : Failure(result, "SVN could not resolve this conflict.", "resolve");
		return {};
	}

	std::string ParseSvnVersion(const std::string_view output)
	{
		const std::string text = uam::strings::Trim(std::string(output));
		std::size_t end = 0;
		const auto digits = [&]
		{
			const std::size_t begin = end;
			while (end < text.size() && text[end] >= '0' && text[end] <= '9') ++end;
			return end > begin;
		};
		if (!digits()) return {};
		if (end < text.size() && text[end] == ':' && (++end, !digits())) return {};
		// Flags follow: M (modified), S (switched), P (sparse).
		if (text.find_first_not_of("MSP", end) != std::string::npos) return {};
		return text.substr(0, end);
	}

	namespace
	{
		constexpr std::size_t kMaxCopyEntryPaths = 5000;
		constexpr int kMaxRenames = 8;

		struct OriginPoint
		{
			std::string branch_path;
			std::string origin_path;
			std::string copy_revision;
			std::string origin_revision;
			/// The path itself was copied, rather than a folder around it.
			bool whole = false;
		};

		/// A log range whose newer end is past the newest revision: there is simply nothing in it yet.
		bool RangeStartsPastHead(const ProcessExecutionResult& result)
		{
			return SvnFailureSummary(result).find("E160006") != std::string::npos;
		}

		/// The copy that created the line of history at `target`, when there was one: the oldest revision before a copy.
		/// `moved` says the same revision deleted the copy's source, so the "copy" was a rename.
		bool FindCopy(const VcsCommandRunner& svn, const std::string& target, const std::vector<const char*>& ranges, const std::string& path, OriginPoint& point, bool& moved, std::string& error)
		{
			ProcessExecutionResult result;
			for (const char* range : ranges)
			{
				result = svn({"log", "--xml", "--verbose", "--non-interactive", "--stop-on-copy", "--limit", "1", "--revision", range, "--", target}, kReadTimeoutMs);
				if (Succeeded(result) || OutputLimited(result) || result.canceled || result.timed_out) break;
			}
			if (!Succeeded(result) && !OutputLimited(result))
			{
				error = Failure(result, "SVN could not read where this working copy was copied from.", "log");
				return false;
			}
			const std::vector<VcsHistoryEntry> entries = ParseLogXml(result.output, kMaxCopyEntryPaths);
			if (entries.empty()) return true;
			std::size_t best = 0;
			std::string source;
			for (const VcsHistoryPath& changed : entries.front().paths)
			{
				const bool covers = path == changed.path || (path.starts_with(changed.path) && path.size() > changed.path.size() && path[changed.path.size()] == '/');
				// A path copied onto itself (a deleted line restored from its own past) is the same line, not a branch of it.
				if (changed.copy_from_path.empty() || changed.copy_from_path == changed.path || !covers || changed.path.size() < best) continue;
				best = changed.path.size();
				source = changed.copy_from_path;
				// A working copy of a folder inside the branch came from the same folder inside the origin.
				point.origin_path = changed.copy_from_path + path.substr(changed.path.size());
				point.copy_revision = entries.front().revision;
				point.origin_revision = changed.copy_from_revision;
				point.whole = path == changed.path;
			}
			moved = !source.empty() && std::ranges::any_of(entries.front().paths, [&](const VcsHistoryPath& changed) { return changed.action == "D" && changed.path == source; });
			return true;
		}

		/// Where the line of history at `target` was copied from. A rename is the same line under a new name, so the search
		/// continues through renames to the copy that started the line. `point.branch_path` is the path to start from.
		bool FindLineStart(const VcsCommandRunner& svn, const std::string& target, const std::vector<const char*>& ranges, OriginPoint& point, std::string& error)
		{
			bool moved = false;
			if (!FindCopy(svn, target, ranges, point.branch_path, point, moved, error)) return false;
			// ponytail: eight renames is plenty; a longer chain shows the last name found as the origin.
			for (int renames = 0; moved && renames < kMaxRenames; ++renames)
			{
				OriginPoint earlier;
				const std::string range = "0:" + point.origin_revision;
				if (!FindCopy(svn, RepositoryTarget(point.origin_path, point.origin_revision), {range.c_str()}, point.origin_path, earlier, moved, error)) return false;
				// When the renamed line was never copied from anywhere, it is a main line under a new name and all of this is empty.
				earlier.branch_path = point.branch_path;
				point = std::move(earlier);
			}
			return true;
		}

		/// FindLineStart for the working copy, whose path may no longer exist at HEAD.
		bool FindOrigin(const VcsCommandRunner& svn, const WorkingCopy& copy, OriginPoint& point, std::string& error)
		{
			if (copy.path.empty())
			{
				error = "SVN could not read this working copy.";
				return false;
			}
			point.branch_path = copy.path;
			return FindLineStart(svn, ".", {"0:HEAD", "0:BASE"}, point, error);
		}

	} // namespace

	VcsOriginReply Origin(const VcsCommandRunner& svn, const VcsOriginRequest& request)
	{
		VcsOriginReply reply;
		// Anything the request names is checked before svn is asked anything.
		if (request.view != "summary" && request.view != "ahead" && request.view != "behind")
		{
			reply.error = "Unknown comparison view.";
			return reply;
		}
		std::vector<std::string> wanted;
		for (const std::string& revision : request.revisions)
		{
			long long number = 0;
			if (!ParseRevision(revision, number) || wanted.size() >= static_cast<std::size_t>(kMaxPageSize))
			{
				reply.error = "Select revisions from the list of origin revisions.";
				return reply;
			}
			wanted.push_back(std::to_string(number));
		}
		const WorkingCopy copy = ReadWorkingCopy(svn);
		OriginPoint point;
		if (!FindOrigin(svn, copy, point, reply.error)) return reply;
		reply.branch_path = point.branch_path;
		reply.origin_path = point.origin_path;
		reply.copy_revision = point.copy_revision;
		reply.origin_revision = point.origin_revision;
		if (point.origin_path.empty())
		{
			if (request.view != "summary") reply.error = "This working copy was not copied from another path.";
			return reply;
		}
		const std::string origin = HeadTarget(point.origin_path);
		const std::string branch = HeadTarget(point.branch_path);

		if (request.view == "summary")
		{
			// Merge tracking knows which origin revisions the branch already has; without it every origin revision since the copy counts.
			const ProcessExecutionResult eligible = svn({"mergeinfo", "--show-revs", "eligible", "--recursive", "--non-interactive", "--", origin, branch}, kReadTimeoutMs);
			if (eligible.canceled) { reply.error = "Canceled."; return reply; }
			if (Succeeded(eligible)) reply.behind_revisions = ParseEligibleRevisions(eligible.output);
			else
			{
				long long from = 0;
				const ProcessExecutionResult logged = ParseRevision(point.origin_revision, from)
				    ? svn({"log", "--xml", "--quiet", "--non-interactive", "--limit", std::to_string(kMaxBehindRevisions + 1), "--revision", "HEAD:" + std::to_string(from + 1), "--", origin}, kReadTimeoutMs)
				    : eligible;
				if (logged.canceled) { reply.error = "Canceled."; return reply; }
				if (Succeeded(logged) || OutputLimited(logged) || RangeStartsPastHead(logged))
				{
					reply.behind_from_log = true;
					for (const VcsHistoryEntry& entry : ParseLogXml(logged.output, 0)) reply.behind_revisions.push_back(entry.revision);
				}
			}
			// ponytail: the graph pages these 50 at a time; past this many the lane simply ends early.
			if (reply.behind_revisions.size() > kMaxBehindRevisions) reply.behind_revisions.resize(kMaxBehindRevisions);
			// Only a record that names the origin says its revisions were merged; a branch also inherits its origin's own records.
			const ProcessExecutionResult recorded = svn({"propget", "svn:mergeinfo", "--non-interactive", "--", branch}, kReadTimeoutMs);
			const std::string named = point.origin_path + ":";
			reply.merges_recorded = Succeeded(recorded) && (recorded.output.starts_with(named) || recorded.output.find("\n" + named) != std::string::npos);
			return reply;
		}

		if (request.view == "ahead")
		{
			VcsHistoryRequest history;
			history.before = request.before;
			history.limit = request.limit;
			reply.page = Log(svn, history);
			reply.error = reply.page.error;
			long long copied = 0;
			(void)ParseRevision(point.copy_revision, copied);
			// The line's own revisions end at the copy; whatever follows in its log belongs to the origin.
			const std::size_t before = reply.page.entries.size();
			std::erase_if(reply.page.entries, [&](const VcsHistoryEntry& entry) { long long revision = 0; return !ParseRevision(entry.revision, revision) || revision <= copied; });
			if (reply.page.entries.size() != before) reply.page.next.clear();
			return reply;
		}

		if (request.view == "behind")
		{
			if (wanted.empty()) return reply;
			// One `-r` each: the revisions the branch lacks can be far apart, and a range would read everything between them.
			std::vector<std::string> args = {"log", "--xml", "--verbose", "--non-interactive"};
			for (const std::string& revision : wanted) args.insert(args.end(), {"--revision", revision});
			args.insert(args.end(), {"--", origin});
			const ProcessExecutionResult result = svn(args, kReadTimeoutMs);
			if (OutputLimited(result))
			{
				reply.error = "These revisions are too large to list together.";
				return reply;
			}
			if (!Succeeded(result))
			{
				reply.error = Failure(result, "SVN could not read the origin's history.", "log");
				return reply;
			}
			reply.page.entries = ParseLogXml(result.output);
			std::ranges::sort(reply.page.entries, [](const VcsHistoryEntry& left, const VcsHistoryEntry& right) { return std::stoll(left.revision) > std::stoll(right.revision); });
			return reply;
		}

		reply.error = "Unknown comparison view.";
		return reply;
	}

	namespace
	{
		constexpr std::size_t kMaxMergeBranches = 100;
		/// How many folders deep a branch may sit below the branches folder to be listed.
		constexpr int kMaxBranchLevels = 3;
		constexpr std::size_t kMaxPreviewPaths = 2000;
		constexpr std::string_view kMergeInterrupted = "The merge was stopped before svn finished. The working copy may be half-merged or locked: run svn cleanup, then Abort merge, before trying again.";

		std::vector<std::string> Segments(std::string_view path)
		{
			std::vector<std::string> parts;
			for (std::size_t start = 0; start < path.size();)
			{
				std::size_t end = path.find('/', start);
				if (end == std::string_view::npos) end = path.size();
				if (end > start) parts.emplace_back(path.substr(start, end - start));
				start = end + 1;
			}
			return parts;
		}

		std::string JoinSegments(const std::vector<std::string>& parts)
		{
			std::string path;
			for (const std::string& part : parts) path += "/" + part;
			return path.empty() ? "/" : path;
		}

		/// Where the working copy sits in the repository's layout.
		struct MergeTarget
		{
			WorkingCopy copy;
			bool main_line = false;
			bool tag = false;
			/// A folder inside a main line or branch rather than its root.
			bool inside = false;
			/// Repository paths of the main line and branches folder for this project; empty when the layout does not place it.
			std::string main_path;
			std::string branches_path;
			/// The main line or branch root the working copy sits in.
			std::string line_path;
		};

		MergeTarget ClassifyTarget(const WorkingCopy& copy, const std::vector<SvnRepositoryLayout>& layouts)
		{
			MergeTarget target;
			target.copy = copy;
			SvnRepositoryLayout layout;
			if (const SvnRepositoryLayout* saved = svn_layout::Find(layouts, copy.root, copy.uuid)) layout = *saved;
			const std::vector<std::string> path = Segments(copy.path), trunk = Segments(layout.trunk), branches = Segments(layout.branches), tags = Segments(layout.tags);
			const auto starts = [&](const std::size_t index, const std::vector<std::string>& folder)
			{ return !folder.empty() && index + folder.size() <= path.size() && std::equal(folder.begin(), folder.end(), path.begin() + static_cast<std::ptrdiff_t>(index)); };
			// The same reading as branch creation: the first main line, or branches or tags folder followed by a name, ends the project folder.
			for (std::size_t index = 0; index < path.size(); ++index)
			{
				const bool is_trunk = starts(index, trunk);
				const bool is_branch = starts(index, branches) && index + branches.size() < path.size();
				const bool is_tag = starts(index, tags) && index + tags.size() < path.size();
				if (!is_trunk && !is_branch && !is_tag) continue;
				std::vector<std::string> base(path.begin(), path.begin() + static_cast<std::ptrdiff_t>(index));
				auto under = [&](const std::vector<std::string>& folder) { auto joined = base; joined.insert(joined.end(), folder.begin(), folder.end()); return JoinSegments(joined); };
				target.main_path = under(trunk);
				target.branches_path = under(branches);
				if (is_trunk) { target.main_line = path.size() == index + trunk.size(); target.inside = !target.main_line; target.line_path = target.main_path; }
				else if (is_branch)
				{
					target.inside = path.size() > index + branches.size() + 1;
					target.line_path = JoinSegments({path.begin(), path.begin() + static_cast<std::ptrdiff_t>(index + branches.size() + 1)});
				}
				else target.tag = true;
				break;
			}
			return target;
		}

		constexpr std::string_view kNoMergeTracking = "SVN's merge tracking could not be read here, so UAM does not merge: a later merge could apply the same revisions twice.";

		/// Branches can be grouped in folders, such as `branches/team/feature`: the outermost folder that is itself a copy, not one
		/// inside a copied line, is the branch root. Only the repository's history tells it from a folder inside a branch.
		bool FindGroupedBranch(const VcsCommandRunner& svn, MergeTarget& target, std::string& error)
		{
			if (!target.inside || target.line_path == target.main_path) return true;
			const std::string& path = target.copy.path;
			const std::string range = "0:" + target.copy.revision;
			for (std::size_t end = target.line_path.size(); end != std::string::npos; end = end < path.size() ? std::min(path.find('/', end + 1), path.size()) : std::string::npos)
			{
				OriginPoint start;
				start.branch_path = path.substr(0, end);
				if (!FindLineStart(svn, RepositoryTarget(start.branch_path, target.copy.revision), {range.c_str()}, start, error)) return false;
				// A folder copied out of the main line alone is part of whatever holds it, not a branch.
				if (!start.whole || start.origin_path.starts_with(target.main_path + "/")) continue;
				target.line_path = start.branch_path;
				target.inside = end < path.size();
				return true;
			}
			return true;
		}

		/// Every name this line has had, each with the last revision it was used at, newest first.
		std::vector<std::pair<std::string, long long>> LineNames(const VcsCommandRunner& svn, const std::string& path)
		{
			std::vector<std::pair<std::string, long long>> names{{path, std::numeric_limits<long long>::max()}};
			std::string revision = "HEAD";
			for (int renames = 0; renames < kMaxRenames; ++renames)
			{
				OriginPoint copied;
				bool moved = false;
				std::string error;
				long long last = 0;
				const std::string range = "0:" + revision;
				if (!FindCopy(svn, RepositoryTarget(names.back().first, revision), {range.c_str()}, names.back().first, copied, moved, error) || !moved || !ParseRevision(copied.origin_revision, last)) break;
				names.emplace_back(copied.origin_path, last);
				revision = copied.origin_revision;
			}
			return names;
		}

		/// The name at HEAD of the line that was `path` at `revision`; empty when it was deleted. svn follows a path back in time but
		/// not forward, so the revision that removed the old name is searched for and read for where it went. When svn cannot
		/// answer, the name is returned as it is and the merge tracking read that follows reports it.
		std::string NameAtHead(const VcsCommandRunner& svn, std::string path, const std::string& revision)
		{
			const auto gone = [&](const std::string& peg, bool& answered)
			{
				const ProcessExecutionResult kind = svn({"info", "--show-item", "kind", "--non-interactive", "--", RepositoryTarget(path, peg)}, kReadTimeoutMs);
				const bool missing = !Succeeded(kind) && (UpdateText(kind).find("E170000") != std::string::npos || UpdateText(kind).find("W170000") != std::string::npos);
				answered = Succeeded(kind) || missing;
				return missing;
			};
			long long present = 0, newest = 0;
			for (int renames = 0; renames < kMaxRenames; ++renames)
			{
				bool answered = false;
				if (!gone("HEAD", answered) || (renames == 0 && !ParseRevision(revision, present))) return path;
				if (newest == 0)
				{
					const ProcessExecutionResult head = svn({"info", "--show-item", "revision", "--non-interactive", "--", "^/@HEAD"}, kReadTimeoutMs);
					if (!Succeeded(head) || !ParseRevision(uam::strings::Trim(head.output), newest)) return path;
				}
				long long absent = newest;
				while (absent - present > 1)
				{
					const long long middle = present + (absent - present) / 2;
					const bool missing = gone(std::to_string(middle), answered);
					if (!answered) return path;
					(missing ? absent : present) = middle;
				}
				const std::string removed = std::to_string(absent);
				const ProcessExecutionResult log = svn({"log", "--xml", "--verbose", "--non-interactive", "--revision", removed, "--", RepositoryTarget("/", removed)}, kReadTimeoutMs);
				if (!Succeeded(log) && !OutputLimited(log)) return path;
				const std::vector<VcsHistoryEntry> entries = ParseLogXml(log.output, kMaxCopyEntryPaths);
				std::string renamed;
				std::size_t best = 0;
				for (const VcsHistoryEntry& entry : entries)
					for (const VcsHistoryPath& changed : entry.paths)
					{
						const std::string& from = changed.copy_from_path;
						if (from.size() <= best || !(path == from || path.starts_with(from + "/"))) continue;
						best = from.size();
						renamed = changed.path + path.substr(from.size());
					}
				if (renamed.empty()) return {};
				path = std::move(renamed);
				present = absent;
			}
			return path;
		}

		bool ReadMergeTarget(const VcsCommandRunner& svn, const VcsMergeRequest& request, MergeTarget& target, std::string& error)
		{
			const WorkingCopy copy = ReadWorkingCopy(svn);
			if (copy.path.empty()) { error = "SVN could not read this working copy."; return false; }
			target = ClassifyTarget(copy, request.layouts);
			if (!FindGroupedBranch(svn, target, error)) return false;
			if (target.tag) { error = "This working copy is a tag. Tags are not merged into; open a chat on a branch or the main line."; return false; }
			if (target.inside) { error = "This workspace is a folder inside " + target.line_path + ". Open a chat at the branch or main line root to merge, so merge tracking stays whole."; return false; }
			return true;
		}

		/// A branch copied from this main line, with whether it can be brought back now; nothing when it was not copied from it.
		/// Both may have been renamed since: `names` are the main line's own. `whole` says the path is a branch root, whatever it was copied from.
		std::optional<VcsMergeSource> ReintegrateSource(const VcsCommandRunner& svn, const MergeTarget& target, const std::vector<std::pair<std::string, long long>>& names, const std::string& branch, bool& whole)
		{
			OriginPoint copied;
			copied.branch_path = branch;
			std::string copy_error;
			whole = true;
			if (!FindLineStart(svn, HeadTarget(branch), {"0:HEAD"}, copied, copy_error)) return std::nullopt;
			whole = copied.whole;
			long long from = 0;
			if (!ParseRevision(copied.origin_revision, from) || std::ranges::none_of(names, [&](const auto& name) { return name.first == copied.origin_path && from <= name.second; })) return std::nullopt;
			VcsMergeSource reintegrate;
			reintegrate.path = branch;
			reintegrate.reintegrate = true;
			std::size_t behind = 0;
			if (!EligibleCount(svn, HeadTarget(target.copy.path), HeadTarget(branch), behind) || !EligibleCount(svn, HeadTarget(branch), ".", reintegrate.eligible))
				reintegrate.blocked = std::string(kNoMergeTracking);
			else if (behind > 0)
				reintegrate.blocked = "Catch " + branch + " up from " + target.copy.path + " first: it has " + std::to_string(behind) + " revision" + (behind == 1 ? "" : "s") + " left to merge.";
			else if (reintegrate.eligible == 0) reintegrate.blocked = "Nothing left to merge from " + branch + ".";
			return reintegrate;
		}

		/// The sync source (the origin) and, for a main line, the reintegrate sources: branches copied from it. With `only`,
		/// just that path is read, so a Preview or Merge does not rebuild the whole list.
		std::vector<VcsMergeSource> ListSources(const VcsCommandRunner& svn, const MergeTarget& target, std::string& error, const std::string& only = {})
		{
			std::vector<VcsMergeSource> sources;
			const std::string branches_prefix = target.branches_path + "/";
			const bool only_branch = !only.empty() && target.main_line && !target.branches_path.empty() && only.starts_with(branches_prefix) && only.size() > branches_prefix.size();
			if (!only_branch)
			{
				OriginPoint point;
				if (!FindOrigin(svn, target.copy, point, error)) return sources;
				if (!point.origin_path.empty())
				{
					VcsMergeSource sync;
					const std::string origin = NameAtHead(svn, point.origin_path, point.origin_revision);
					sync.path = origin.empty() ? point.origin_path : origin;
					if (!only.empty() && only != sync.path) return sources;
					if (origin.empty()) sync.blocked = point.origin_path + " was deleted from the repository, so there is nothing to merge from it.";
					else if (!EligibleCount(svn, HeadTarget(origin), ".", sync.eligible)) sync.blocked = std::string(kNoMergeTracking);
					else if (sync.eligible == 0) sync.blocked = "Nothing left to merge from " + origin + ".";
					sources.push_back(std::move(sync));
				}
				if (!only.empty()) return sources;
			}
			if (!target.main_line || target.branches_path.empty()) return sources;
			const std::vector<std::pair<std::string, long long>> names = LineNames(svn, target.copy.path);
			bool whole = false;
			if (only_branch)
			{
				if (std::optional<VcsMergeSource> source = ReintegrateSource(svn, target, names, only, whole)) sources.push_back(std::move(*source));
				return sources;
			}
			// Folders that only group branches are opened too, after everything beside them, so a direct branch is never pushed out of the limit.
			std::vector<std::pair<std::string, int>> folders{{target.branches_path, 1}};
			std::size_t seen = 0;
			for (std::size_t next = 0; next < folders.size() && seen < kMaxMergeBranches; ++next)
			{
				const auto [folder, level] = folders[next];
				const ProcessExecutionResult listed = svn({"list", "--xml", "--non-interactive", "--", HeadTarget(folder)}, kReadTimeoutMs);
				if (!Succeeded(listed)) continue; // No branches folder yet: nothing to reintegrate.
				for (std::size_t at = listed.output.find("<entry"); at != std::string::npos && seen < kMaxMergeBranches; at = listed.output.find("<entry", at + 1))
				{
					const std::size_t end = listed.output.find("</entry>", at);
					if (end == std::string::npos) break;
					const std::string_view entry = std::string_view(listed.output).substr(at, end - at);
					const std::size_t tag_end = entry.find('>');
					if (tag_end == std::string_view::npos || Attribute(entry.substr(0, tag_end), "kind") != "dir") continue;
					const std::string name = ElementText(entry, "name");
					if (name.empty() || name.find('/') != std::string::npos) continue;
					++seen;
					const std::string branch = folder + "/" + name;
					if (std::optional<VcsMergeSource> source = ReintegrateSource(svn, target, names, branch, whole)) sources.push_back(std::move(*source));
					else if (!whole && level < kMaxBranchLevels) folders.emplace_back(branch, level + 1);
				}
			}
			return sources;
		}

		/// The working copy may merge only as a whole checkout at one revision, with no local changes, switched or sparse parts.
		bool CheckMergeable(const VcsCommandRunner& svn, std::string& error)
		{
			const ProcessExecutionResult here = svn({"info", "--show-item", "relative-url", "--non-interactive", "--", "."}, kReadTimeoutMs);
			const ProcessExecutionResult root = svn({"info", "--show-item", "wc-root", "--non-interactive", "--", "."}, kReadTimeoutMs);
			if (!Succeeded(here) || !Succeeded(root)) { error = Failure(Succeeded(here) ? root : here, "SVN could not read this working copy.", "info"); return false; }
			const ProcessExecutionResult top = svn({"info", "--show-item", "relative-url", "--non-interactive", "--", uam::strings::Trim(root.output) + "@"}, kReadTimeoutMs);
			if (!Succeeded(top)) { error = Failure(top, "SVN could not read this working copy.", "info"); return false; }
			if (uam::strings::Trim(top.output) != uam::strings::Trim(here.output))
			{
				error = "This workspace is a subfolder of its checkout. Open a chat at the checkout's root to merge.";
				return false;
			}
			const ProcessExecutionResult version = svn({"svnversion", "-n", "."}, kReadTimeoutMs);
			if (!Succeeded(version)) { error = "svnversion, which comes with svn, is needed to check the working copy before merging."; return false; }
			const std::string text = uam::strings::Trim(version.output);
			if (text.find(':') != std::string::npos) { error = "This working copy has items at different revisions (r" + text.substr(0, text.find_first_not_of("0123456789:")) + "). Update it, then merge."; return false; }
			// svnversion misses missing items, working-copy locks and tree conflicts; status shows them. Only unversioned files may remain.
			const ProcessExecutionResult status = svn({"status", "--non-interactive", "--ignore-externals", "--", "."}, kReadTimeoutMs);
			if (!Succeeded(status)) { error = Failure(status, "SVN could not read this working copy.", "status"); return false; }
			for (const VcsChangedFile& file : ParseSvnStatusOutput(status.output))
			{
				// Unversioned files may stay, and an external is not a change of this working copy.
				if (file.status == "?" || file.external) continue;
				if (IsConflicted(file)) { error = "Resolve the conflicts in this working copy before merging."; return false; }
				if (file.status.starts_with('!')) { error = "'" + file.path + "' is missing from this working copy. Restore or delete it with svn before merging."; return false; }
				if (file.status.size() > 2 && file.status[2] == 'L') { error = "This working copy is locked by an interrupted svn command. Run svn cleanup, then merge."; return false; }
				error = IsExternalFile(file) ? "'" + file.path + "' comes from svn:externals and has local changes. Commit or revert them before merging." : "Commit or revert the local changes before merging.";
				return false;
			}
			if (text.find('M') != std::string::npos) { error = "Commit or revert the local changes before merging."; return false; }
			if (text.find('S') != std::string::npos) { error = "Part of this working copy is switched to another path. Switch it back before merging."; return false; }
			if (text.find('P') != std::string::npos) { error = "This working copy is sparse (not fully checked out). Merge in a full checkout."; return false; }
			return true;
		}

		/// Every row of the working copy, unversioned and ignored items included; what is inside external folders is left out.
		bool ReadStatus(const VcsCommandRunner& svn, std::vector<VcsChangedFile>& files, std::string& error)
		{
			const ProcessExecutionResult status = svn({"status", "--no-ignore", "--ignore-externals", "--non-interactive", "--", "."}, kReadTimeoutMs);
			if (!Succeeded(status)) { error = Failure(status, "SVN could not read this working copy.", "status"); return false; }
			files = ParseSvnStatusOutput(status.output);
			return true;
		}

		/// Whether `line` is a notification row of `svn merge`: four status columns, a space and the path.
		bool IsMergeRow(std::string_view line)
		{
			return line.size() >= 6 && line[4] == ' ' && line.substr(0, 4).find_first_not_of(" ADUCGERB") == std::string_view::npos && line.substr(0, 4) != "    ";
		}

		/// The rows of `svn merge`, with paths relative to the working copy.
		std::vector<VcsHistoryPath> MergeRows(std::string_view output)
		{
			std::vector<VcsHistoryPath> rows;
			for (std::string_view line; NextLine(output, line);)
			{
				if (!IsMergeRow(line)) continue;
				std::string action(line.substr(0, 4));
				while (!action.empty() && action.back() == ' ') action.pop_back();
				rows.push_back({std::move(action), std::string(line.substr(5)), {}, {}, {}});
			}
			return rows;
		}

		/// The entry of `folders` that `path` lies inside; empty when none does.
		std::string FolderHolding(const std::set<std::string>& folders, const std::string& path)
		{
			for (std::string parent = ParentRelative(path); !parent.empty(); parent = ParentRelative(parent))
				if (folders.contains(parent)) return parent;
			return {};
		}

		/// Paths `svn merge` said it left out. svn exits 0 and still records their revisions as merged. The sentence follows svn's
		/// language, but always quotes the path, so one of the working copy's `untracked` items is also recognised by name.
		std::vector<std::string> SkippedPaths(std::string_view output, const std::set<std::string>& untracked)
		{
			std::vector<std::string> skipped;
			for (std::string_view line; NextLine(output, line);)
			{
				// Headers start with dashes; rows and the closing summary's counts with a column or an indent.
				if (line.empty() || line.front() == ' ' || line.starts_with("---") || IsMergeRow(line)) continue;
				std::string path;
				const std::size_t open = line.find('\'');
				if (line.starts_with("Skipped ") && open != std::string_view::npos)
				{
					const std::size_t reason = line.rfind("' -- ");
					const std::size_t close = reason == std::string_view::npos ? line.rfind('\'') : reason;
					if (close > open) path = ForwardSlashes(std::string(line.substr(open + 1, close - open - 1)));
				}
				else
				{
					const std::string text = ForwardSlashes(std::string(line));
					const auto quoted = [&](const std::size_t at) { return at < text.size() && std::string_view("/._- ").find(text[at]) == std::string_view::npos && !std::isalnum(static_cast<unsigned char>(text[at])); };
					for (const std::string& item : untracked)
						if (const std::size_t at = text.find(item); at != std::string::npos && at > 0 && quoted(at - 1) && quoted(at + item.size()) && item.size() > path.size()) path = item;
				}
				if (!path.empty() && std::ranges::find(skipped, path) == skipped.end()) skipped.push_back(std::move(path));
			}
			return skipped;
		}

		/// What is on disk at `path`, as far down as `depth`: svn's comparison of it with its own empty scratch folder calls it `deleted`.
		ProcessExecutionResult ListDisk(const VcsCommandRunner& svn, const std::string& path, const char* depth)
		{
			return svn({"diff", "--summarize", "--xml", "--non-interactive", "--depth", depth, "--old", path + "@", "--new", ".svn/tmp@"}, kReadTimeoutMs);
		}

		struct SummaryItem
		{
			std::string path;
			std::string item;
			bool folder = false;
		};

		/// The rows of `svn diff --summarize --xml`, with paths relative to the working copy.
		std::vector<SummaryItem> ReadSummary(std::string_view xml)
		{
			std::vector<SummaryItem> items;
			for (std::size_t at = xml.find("<path"); at != std::string_view::npos; at = xml.find("<path", at + 1))
			{
				if (xml.substr(at).starts_with("<paths")) continue;
				const std::size_t tag_end = xml.find('>', at);
				const std::size_t close = tag_end == std::string_view::npos ? tag_end : xml.find("</path>", tag_end);
				if (close == std::string_view::npos) break;
				const std::string_view tag = xml.substr(at, tag_end - at);
				items.push_back({ForwardSlashes(Unescape(xml.substr(tag_end + 1, close - tag_end - 1))), Attribute(tag, "item"), Attribute(tag, "kind") == "dir"});
			}
			return items;
		}

		/// Items svn does not track here: unversioned, ignored and external ones.
		std::set<std::string> UntrackedItems(const std::vector<VcsChangedFile>& files)
		{
			std::set<std::string> items;
			for (const VcsChangedFile& file : files)
				if (file.status == "?" || file.status == "I" || file.external) items.insert(ForwardSlashes(file.path));
			return items;
		}

		std::string NameSome(const std::vector<std::string>& paths)
		{
			constexpr std::size_t kNamed = 5;
			std::string text;
			for (std::size_t index = 0; index < std::min(paths.size(), kNamed); ++index) text += (index == 0 ? "'" : ", '") + paths[index] + "'";
			return paths.size() > kNamed ? text + " and " + std::to_string(paths.size() - kNamed) + " more" : text;
		}

		/// The dry run of a merge. Refused when something svn does not track is in the way of what the merge brings in: svn would leave
		/// that path out yet record it as merged, so a later reintegrate would delete it from the source.
		bool DryRun(const VcsCommandRunner& svn, const std::string& source, const std::string& revision, ProcessExecutionResult& dry, std::string& error)
		{
			dry = svn({"merge", "--dry-run", "--non-interactive", "--accept", "postpone", "--", RepositoryTarget(source, revision), "."}, kUpdateTimeoutMs);
			if (dry.canceled) { error = "Canceled."; return false; }
			if (!Succeeded(dry) && !MergeStoppedAtConflicts(dry)) { error = Failure(dry, "SVN could not preview this merge.", "merge"); return false; }
			std::vector<VcsChangedFile> files;
			if (!ReadStatus(svn, files, error)) return false;
			const std::set<std::string> untracked = UntrackedItems(files);
			std::vector<std::string> in_the_way = SkippedPaths(dry.output, untracked);
			// svn merges an incoming folder into an unversioned one of the same name, but the dry run does not say which files inside
			// it the merge would leave out, nor that an external there makes the merge fail halfway.
			std::set<std::string> incoming, folders;
			for (const VcsHistoryPath& row : MergeRows(dry.output))
			{
				const std::string path = ForwardSlashes(row.path);
				const std::string holder = untracked.contains(path) ? path : FolderHolding(untracked, path);
				if (holder.empty()) continue;
				if (std::ranges::any_of(files, [&](const VcsChangedFile& file) { return file.external && ForwardSlashes(file.path) == holder; }))
				{
					if (std::ranges::find(in_the_way, holder) == in_the_way.end()) in_the_way.push_back(holder);
				}
				else if (row.action.starts_with('A')) { incoming.insert(path); folders.insert(holder); }
			}
			for (const std::string& folder : folders)
				if (const ProcessExecutionResult inside = ListDisk(svn, folder, "infinity"); Succeeded(inside))
					for (const SummaryItem& found : ReadSummary(inside.output))
						if (found.item == "deleted" && !found.folder && incoming.contains(found.path)) in_the_way.push_back(found.path);
			if (in_the_way.empty()) return true;
			error = "SVN would leave " + NameSome(in_the_way) + " out of this merge, because something SVN does not track is already there. Move or rename it, then preview again.";
			return false;
		}

		/// The chosen source, re-read now so only an offered, unblocked sync or reintegrate source can be merged.
		bool CheckSource(const VcsCommandRunner& svn, const VcsMergeRequest& request, VcsMergeResult& result)
		{
			MergeTarget target;
			if (!ReadMergeTarget(svn, request, target, result.error)) return false;
			if (request.branch.empty()) { result.error = "Choose what to merge."; return false; }
			const std::vector<VcsMergeSource> sources = ListSources(svn, target, result.error, request.branch);
			if (!result.error.empty()) return false;
			const auto found = std::ranges::find_if(sources, [&](const VcsMergeSource& source) { return source.path == request.branch; });
			if (found == sources.end()) { result.error = "Choose this working copy's origin, or a branch copied from this main line, to merge."; return false; }
			if (!found->blocked.empty()) { result.error = found->blocked; return false; }
			result.target = target.copy.path;
			if (!CheckMergeable(svn, result.error)) return false;
			// Merging into a working copy that is behind its own branch would end in a merge commit svn refuses.
			const std::string newer = NewerCommit(svn, target.copy, result.error);
			if (!newer.empty()) result.error = target.copy.path + " has newer commits (r" + newer + ") than this working copy (r" + target.copy.revision + "). Update it, then merge.";
			return result.error.empty();
		}

		/// Whether something is on disk where an item was deleted, which `svn status` does not show. svn has no properties to read there
		/// (E155035), and lists nothing when nothing is.
		bool Occupied(const VcsCommandRunner& svn, const std::string& path, std::string& error)
		{
			const ProcessExecutionResult disk = ListDisk(svn, path, "empty");
			if (Succeeded(disk)) return std::ranges::any_of(ReadSummary(disk.output), [](const SummaryItem& found) { return found.item == "deleted"; });
			if (UpdateText(disk).find("E155035") != std::string::npos) return true;
			error = Failure(disk, "SVN could not check what the merge deleted.", "diff");
			return false;
		}

		/// Equal for paths a disk that ignores case may take for the same file; letters outside ASCII are left out.
		std::string FoldedPath(std::string path)
		{
			std::erase_if(path, [](const char letter) { return static_cast<unsigned char>(letter) >= 0x80; });
			std::ranges::transform(path, path.begin(), [](const char letter) { return letter >= 'A' && letter <= 'Z' ? static_cast<char>(letter - 'A' + 'a') : letter; });
			return path;
		}

		/// Adds to `in_the_way` what the person has on disk where a revert puts one of the `deleted` items back; the value says whether
		/// that item is a folder.
		bool FindReplacements(const VcsCommandRunner& svn, const std::map<std::string, bool>& deleted, const std::set<std::string>& own, std::vector<std::string>& in_the_way, std::string& error)
		{
			std::set<std::string> folded, gone, unexplained;
			for (const std::string& path : own) folded.insert(FoldedPath(path));
			// Listing a folder once answers for everything deleted from it, unless something is there.
			std::map<std::string, bool> suspect;
			for (const auto& [path, was_folder] : deleted)
			{
				if (!FolderHolding(gone, path).empty()) continue;
				const std::string parent = ParentRelative(path);
				const auto [listing, first] = suspect.try_emplace(parent, true);
				if (first)
				{
					const ProcessExecutionResult disk = ListDisk(svn, parent.empty() ? "." : parent, "immediates");
					listing->second = !Succeeded(disk) || std::ranges::any_of(ReadSummary(disk.output), [&](const SummaryItem& found) { return found.item == "deleted" && deleted.contains(found.path); });
					if (UpdateText(disk).find("E155035") != std::string::npos) unexplained.insert(parent);
				}
				const bool occupied = (listing->second || folded.contains(FoldedPath(path))) && Occupied(svn, path, error);
				if (!error.empty()) return false;
				if (!occupied) { gone.insert(path); continue; }
				unexplained.erase(parent);
				// A folder again where a folder was is only a parent. A dry-run patch accepts any file it is given and refuses a folder with E200009.
				if (!was_folder || UpdateText(svn({"patch", "--dry-run", "--non-interactive", "--", path + "@", "."}, kReadTimeoutMs)).find("E200009") == std::string::npos) in_the_way.push_back(path);
			}
			// svn found something there but not which, such as a link that leads nowhere.
			for (const std::string& parent : unexplained)
				if (!deleted.contains(parent)) in_the_way.push_back(parent.empty() ? "." : parent);
			return true;
		}

		/// Whether the person edited something they or the merge copied in: a file inside it, or its own text. svn prints two header
		/// lines for a copy that is unchanged.
		bool EditedCopy(const VcsCommandRunner& svn, const std::vector<VcsChangedFile>& files, const std::string& path)
		{
			if (std::ranges::any_of(files, [&](const VcsChangedFile& file) { return file.status.front() == 'M' && ForwardSlashes(file.path).starts_with(path + "/"); })) return true;
			const ProcessExecutionResult diff = svn({"diff", "--internal-diff", "--depth", "empty", "--non-interactive", "--", path}, kReadTimeoutMs);
			const std::string text = uam::strings::Trim(diff.output);
			return !Succeeded(diff) || std::ranges::count(text, '\n') > 1;
		}

		/// Makes the revert of an abort safe for what the person created since the merge, collected in `own`. svn deletes every copied
		/// file it reverts, so files the person copied or moved themselves are taken out of version control first and stay on disk. Where
		/// a revert must put a versioned item back over something of theirs, the abort is refused by name instead.
		bool ProtectOwnFiles(const VcsCommandRunner& svn, const std::vector<VcsChangedFile>& files, const std::string& record, std::set<std::string>& own, std::string& error)
		{
			std::vector<std::string> copied, in_the_way;
			std::set<std::string> added;
			for (const VcsChangedFile& file : files)
			{
				const bool copy = file.status.size() > 3 && file.status[3] == '+';
				if (file.status == "?" || file.status == "I" || (file.status.front() == 'A' && !copy)) own.insert(ForwardSlashes(file.path));
				else if ((file.status.front() == 'A' || file.status.front() == 'R') && copy)
				{
					copied.push_back(file.path);
					if (file.status.front() == 'A') added.insert(ForwardSlashes(file.path));
				}
				else if (IsExternalFile(file) && !file.external)
				{
					error = "'" + file.path + "' comes from svn:externals and has changes that aborting would undo. Commit or revert them, then abort the merge.";
					return false;
				}
			}
			// The merge's own copies came from the same path in a source its record names; any other copy is the person's. So is one last
			// changed before what was merged once it is edited: a file the branch had deleted, which they brought back to work on.
			const std::string root = ReadWorkingCopy(svn).root;
			const MergedRevisions merged = ReadMergedRevisions(record);
			std::set<std::string> merged_folders, own_copies;
			for (std::size_t first = 0; first < copied.size(); first += kConflictTargetsPerInfo)
			{
				std::vector<std::string> args = {"info", "--xml", "--non-interactive", "--"};
				for (std::size_t index = first; index < std::min(copied.size(), first + kConflictTargetsPerInfo); ++index) args.push_back(copied[index] + "@");
				const ProcessExecutionResult info = svn(args, kReadTimeoutMs);
				if (!Succeeded(info) || root.empty()) { error = Failure(info, "SVN could not read what the merge added.", "info"); return false; }
				constexpr std::string_view kEntryEnd = "</entry>";
				for (std::size_t at = info.output.find("<entry"), end = 0; at != std::string::npos && (end = info.output.find(kEntryEnd, at)) != std::string::npos; at = info.output.find("<entry", end))
				{
					const std::string_view entry = std::string_view(info.output).substr(at, end - at);
					const std::string path = ForwardSlashes(Attribute(entry.substr(0, entry.find('>')), "path"));
					const std::string url = ElementText(entry, "copy-from-url");
					const std::string from = url.starts_with(root) ? PercentDecode(std::string_view(url).substr(root.size())) : std::string();
					const std::string source = from.ends_with("/" + path) ? from.substr(0, from.size() - path.size() - 1) : std::string();
					const std::size_t commit = entry.find("<commit");
					long long changed = 0;
					const bool in_merge = commit != std::string_view::npos && ParseRevision(Attribute(entry.substr(commit, entry.find('>', commit) - commit), "revision"), changed) &&
					    std::ranges::any_of(merged, [&](const auto& ranges) { return std::ranges::any_of(ranges.second, [&](const auto& range) { return range.first <= changed && changed <= range.second; }); });
					if (from.ends_with("/" + path) && merged.contains(source.empty() ? "/" : source) && (in_merge || !added.contains(path) || !EditedCopy(svn, files, path))) merged_folders.insert(path);
					else if (!path.empty()) { own.insert(path); own_copies.insert(path); }
				}
			}
			for (const VcsChangedFile& file : files)
			{
				const std::string path = ForwardSlashes(file.path);
				// Inside a folder the merge added or the person made nothing versioned is put back, so what is there stays.
				if ((file.status.front() == '~' || (file.status.front() == 'R' && !merged_folders.contains(path))) && FolderHolding(merged_folders, path).empty() && FolderHolding(own, path).empty()) in_the_way.push_back(path);
			}
			if (in_the_way.empty())
			{
				// Everything the revert puts back, also inside folders that were deleted or replaced, which `svn status` does not name.
				const ProcessExecutionResult summary = svn({"diff", "--summarize", "--xml", "--non-interactive", "--", "."}, kReadTimeoutMs);
				// SVN 1.15 cannot list a folder the merge replaced when a folder inside it now stands where a file was.
				if (UpdateText(summary).find("E145001") != std::string::npos)
				{
					error = "This SVN version cannot list everything the merge replaced, so UAM cannot check that aborting is safe for your files. Move your own files out of this working copy, then run svn revert --recursive . in it.";
					return false;
				}
				if (!Succeeded(summary)) { error = Failure(summary, "SVN could not list what the merge changed.", "diff"); return false; }
				const std::vector<SummaryItem> changes = ReadSummary(summary.output);
				std::map<std::string, bool> deleted;
				std::set<std::string> files_back;
				for (const SummaryItem& item : changes)
				{
					if (item.item == "deleted") deleted.emplace(item.path, item.folder);
					if (item.item == "deleted" && !item.folder) files_back.insert(item.path);
					// Theirs, but with the name of something that comes back.
					if ((item.item == "modified" || item.item == "deleted") && own.contains(item.path)) in_the_way.push_back(item.path);
				}
				// Where a file was replaced with a folder or the reverse, what is on disk is tracked: the merge's, or theirs and named above.
				for (const SummaryItem& item : changes)
					if (item.item == "added") deleted.erase(item.path);
				// A file that comes back takes the place of a folder with everything in it.
				for (const std::string& path : own)
					if (!FolderHolding(files_back, path).empty() && FolderHolding(own, path).empty()) in_the_way.push_back(path);
				if (!FindReplacements(svn, deleted, own, in_the_way, error)) return false;
			}
			if (!in_the_way.empty())
			{
				error = "Aborting would replace what you put at " + NameSome(in_the_way) + " since the merge. Move it out of this working copy, then abort the merge.";
				return false;
			}
			std::vector<std::string> kept_paths;
			for (const std::string& path : own_copies)
				if (FolderHolding(own_copies, path).empty()) kept_paths.push_back(path + "@");
			for (std::size_t first = 0; first < kept_paths.size(); first += kConflictTargetsPerInfo)
			{
				std::vector<std::string> args = {"delete", "--keep-local", "--non-interactive", "--"};
				for (std::size_t index = first; index < std::min(kept_paths.size(), first + kConflictTargetsPerInfo); ++index) args.push_back(kept_paths[index]);
				const ProcessExecutionResult kept = svn(args, kUpdateTimeoutMs);
				if (!Succeeded(kept)) { error = Failure(kept, "SVN could not set aside the files you copied since the merge.", "delete"); return false; }
			}
			return true;
		}

		/// After an abort: what the person made that a revert left unversioned, such as a file in a folder the merge had added. Items that
		/// were already listed as unversioned are not repeated.
		std::vector<std::string> NewlyUnversioned(const VcsCommandRunner& svn, const std::vector<VcsChangedFile>& before, const std::set<std::string>& own)
		{
			const std::set<std::string> listed = UntrackedItems(before);
			std::vector<VcsChangedFile> after;
			std::string unread;
			std::vector<std::string> kept;
			(void)ReadStatus(svn, after, unread);
			for (const std::string& item : UntrackedItems(after))
			{
				if (listed.contains(item)) continue;
				const std::size_t count = kept.size();
				if (!own.contains(item)) std::ranges::copy_if(own, std::back_inserter(kept), [&](const std::string& path) { return path.starts_with(item + "/"); });
				if (kept.size() == count) kept.push_back(item);
			}
			return kept;
		}

		/// The process never reported an exit (an SSH host whose connection dropped): svn may or may not have finished.
		bool OutcomeUnknown(const ProcessExecutionResult& result)
		{
			return !result.ok && !result.canceled && !result.timed_out && result.exit_code == -1;
		}

		constexpr std::string_view kMergeOutcomeUnknown = "The connection was lost while svn was working, so whether this step finished is unknown. Refresh to see the working copy's state; a locked working copy needs svn cleanup.";

		bool ParseRevisionText(std::string_view text, std::string& out)
		{
			long long number = 0;
			if (!ParseRevision(uam::strings::Trim(std::string(text)), number) || number <= 0) return false;
			out = std::to_string(number);
			return true;
		}
	} // namespace

	VcsMergeResult Merge(const VcsCommandRunner& svn, const VcsMergeRequest& request)
	{
		VcsMergeResult result;
		switch (request.kind)
		{
		case VcsMergeRequest::Kind::Sources:
		{
			MergeTarget target;
			if (!ReadMergeTarget(svn, request, target, result.error)) return result;
			result.target = target.copy.path;
			result.sources = ListSources(svn, target, result.error);
			result.ok = result.error.empty();
			return result;
		}
		case VcsMergeRequest::Kind::Preview:
		{
			if (!CheckSource(svn, request, result)) return result;
			const ProcessExecutionResult head = svn({"info", "--show-item", "revision", "--non-interactive", "--", "^/@HEAD"}, kReadTimeoutMs);
			if (!Succeeded(head) || !ParseRevisionText(head.output, result.revision)) { result.error = Failure(head, "SVN could not read the repository's newest revision.", "info"); return result; }
			ProcessExecutionResult dry;
			if (!DryRun(svn, request.branch, result.revision, dry, result.error)) return result;
			result.previewed = MergeRows(dry.output);
			if (result.previewed.size() > kMaxPreviewPaths) result.previewed.resize(kMaxPreviewPaths);
			result.conflicts = ReportsConflict(dry.output);
			result.revisions_left = MergeStoppedAtConflicts(dry);
			result.output = uam::strings::Trim(dry.output);
			result.ok = true;
			return result;
		}
		case VcsMergeRequest::Kind::Merge:
		{
			std::string pinned;
			if (!ParseRevisionText(request.revision, pinned)) { result.error = "Preview this merge before merging."; return result; }
			if (!CheckSource(svn, request, result)) return result;
			const ProcessExecutionResult changed = svn({"info", "--show-item", "last-changed-revision", "--non-interactive", "--", HeadTarget(request.branch)}, kReadTimeoutMs);
			std::string latest;
			if (!Succeeded(changed) || !ParseRevisionText(changed.output, latest)) { result.error = Failure(changed, "SVN could not read the source's newest revision.", "info"); return result; }
			if (std::stoll(latest) > std::stoll(pinned)) { result.error = request.branch + " changed since the preview. Preview again to see what would merge now."; return result; }
			// Something may have appeared in the merge's way since the preview.
			ProcessExecutionResult dry;
			if (!DryRun(svn, request.branch, pinned, dry, result.error)) return result;
			const ProcessExecutionResult merged = svn({"merge", "--non-interactive", "--accept", "postpone", "--", RepositoryTarget(request.branch, pinned), "."}, kUpdateTimeoutMs);
			result.output = uam::strings::Trim(merged.output);
			if (OutcomeUnknown(merged)) { result.error = std::string(kMergeOutcomeUnknown); return result; }
			if (merged.canceled || merged.timed_out) { result.error = std::string(kMergeInterrupted); return result; }
			result.revisions_left = MergeStoppedAtConflicts(merged);
			if (!Succeeded(merged) && !result.revisions_left) { result.error = Failure(merged, "SVN could not merge.", "merge"); return result; }
			std::vector<VcsChangedFile> files;
			std::string unread;
			(void)ReadStatus(svn, files, unread);
			for (const VcsChangedFile& file : files)
				if (IsConflicted(file)) result.conflicted_files.push_back(file.path);
			result.skipped = SkippedPaths(merged.output, UntrackedItems(files));
			result.conflicts = !result.conflicted_files.empty() || ReportsConflict(merged.output);
			result.revision = pinned;
			result.ok = true;
			return result;
		}
		case VcsMergeRequest::Kind::Abort:
		{
			std::vector<VcsChangedFile> files;
			if (!ReadStatus(svn, files, result.error)) return result;
			// Abort reverts every local change, so it runs only where a merge is waiting; never as a general revert.
			const std::string record = PendingMergeRecord(svn, files);
			if (record.empty()) { result.error = "There is no merge to abort in this working copy."; return result; }
			std::set<std::string> own;
			if (!ProtectOwnFiles(svn, files, record, own, result.error)) return result;
			// Reverting also removes what the merge added: svn deletes the files it copied in, then the folders that leaves empty.
			const ProcessExecutionResult reverted = svn({"revert", "--depth", "infinity", "--non-interactive", "--", "."}, kUpdateTimeoutMs);
			result.output = uam::strings::Trim(reverted.output);
			if (OutcomeUnknown(reverted)) { result.error = std::string(kMergeOutcomeUnknown); return result; }
			if (reverted.canceled || reverted.timed_out) { result.error = std::string(kMergeInterrupted); return result; }
			if (!Succeeded(reverted)) { result.error = Failure(reverted, "SVN could not revert the merge.", "revert"); return result; }
			result.remaining_files = NewlyUnversioned(svn, files, own);
			result.ok = true;
			return result;
		}
		case VcsMergeRequest::Kind::Commit:
		{
			const std::string message = uam::strings::Trim(request.message);
			if (message.empty()) { result.error = "Write a commit message for the merge."; return result; }
			std::vector<VcsChangedFile> files;
			if (!ReadStatus(svn, files, result.error)) return result;
			if (std::ranges::any_of(files, [](const VcsChangedFile& file) { return IsConflicted(file); })) { result.error = "Resolve every conflict before committing the merge."; return result; }
			const std::string record = PendingMergeRecord(svn, files);
			if (record.empty()) { result.error = "No merge is waiting to be committed in this working copy."; return result; }
			const ProcessExecutionResult committed = svn({"commit", "--non-interactive", "--force-log", "-m", message, "--", "."}, kUpdateTimeoutMs);
			result.output = uam::strings::Trim(committed.output);
			if (OutcomeUnknown(committed) || committed.canceled || committed.timed_out) { result.error = "The commit was stopped before svn confirmed it. Refresh, and check the repository's log before committing again."; return result; }
			if (!Succeeded(committed))
			{
				result.error = Failure(committed, "SVN did not commit the merge.", "commit");
				std::string unread;
				const WorkingCopy copy = ReadWorkingCopy(svn);
				if (!SvnFailureOutOfDate(committed) || NewerCommit(svn, copy, unread).empty()) return result;
				result.update_needed = !MergeAlreadyCommitted(svn, copy, record);
				result.error = result.update_needed ? "This branch has newer commits. Update, then commit the merge again." : std::string(kMergeAlreadyCommitted);
				return result;
			}
			const std::size_t at = result.output.rfind("Committed revision ");
			if (at != std::string::npos) (void)ParseRevisionText(std::string_view(result.output).substr(at + 19, result.output.find('.', at + 19) - at - 19), result.revision);
			result.ok = true;
			return result;
		}
		}
		result.error = "SVN does not support this merge step.";
		return result;
	}
} // namespace uam::svn_history

namespace uam
{
	namespace
	{
		constexpr std::size_t kSvnStatusCodeWidth = 7;
		constexpr std::size_t kSvnStatusPathOffset = 8;
	} // namespace

	std::vector<VcsChangedFile> ParseSvnStatusOutput(std::string_view output, std::string_view workspace)
	{
		// Valid characters per status column; anything else is a header, summary or tree-conflict detail line.
		static constexpr std::string_view columns[kSvnStatusCodeWidth] = {" ADMRCXI?!~", " MC", " L", " +", " SX", " KOTB", " C"};
		std::vector<VcsChangedFile> files;
		std::vector<std::string> external_folders;
		// Defensive: svn echoes absolute targets; selections must stay workspace-relative.
		const auto relative = [&](std::string path)
		{
			if (!workspace.empty() && path.size() > workspace.size() + 1 && path.starts_with(workspace) &&
			    (path[workspace.size()] == '/' || path[workspace.size()] == '\\'))
				path.erase(0, workspace.size() + 1);
			return path;
		};
		bool after_row = false;
		std::size_t position = 0;
		while (position < output.size())
		{
			std::size_t end = output.find('\n', position);
			if (end == std::string_view::npos) end = output.size();
			std::string_view line = output.substr(position, end - position);
			position = end + 1;
			if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
			// svn prints a move's other side below the row. UAM runs svn in English except on Windows, where a translated line is
			// not recognised and a commit of one side alone gets svn's own refusal.
			if (constexpr std::string_view detail = "        > "; after_row && line.starts_with(detail))
			{
				const std::string_view text = line.substr(detail.size());
				constexpr std::string_view from = "moved from ", to = "moved to ", swapped = "swapped places with ";
				if (text.starts_with(from)) files.back().moved_from = relative(std::string(text.substr(from.size())));
				else if (text.starts_with(to)) files.back().moved_to = relative(std::string(text.substr(to.size())));
				else if (text.starts_with(swapped)) files.back().moved_from = files.back().moved_to = relative(std::string(text.substr(swapped.size())));
				continue;
			}
			after_row = false;
			if (line.size() <= kSvnStatusPathOffset || line[kSvnStatusCodeWidth] != ' ') continue;
			bool valid = true;
			for (std::size_t column = 0; column < kSvnStatusCodeWidth && valid; ++column)
				valid = columns[column].find(line[column]) != std::string_view::npos;
			if (!valid || line.substr(0, kSvnStatusCodeWidth) == "       ") continue;
			// A lock alone (sixth column) is not a change: committing it would publish nothing.
			if (line.substr(0, 5) == "     " && line[6] == ' ') continue;
			// Nor is a switched path (fifth column): only what changed at or below it can be committed.
			if (line.substr(0, 5) == "    S" && line[6] == ' ') continue;
			std::string code(line.substr(0, kSvnStatusCodeWidth));
			while (!code.empty() && code.back() == ' ') code.pop_back();
			VcsChangedFile file{relative(std::string(line.substr(kSvnStatusPathOffset))), std::move(code), true};
			// svn lists an external folder first and what changed inside it afterwards.
			const auto inside = [&](const std::string& folder) { return file.path.size() > folder.size() && file.path.starts_with(folder) && (file.path[folder.size()] == '/' || file.path[folder.size()] == '\\'); };
			file.external = file.status.front() == 'X' || file.status == "    X" || std::ranges::any_of(external_folders, inside);
			if (file.status.front() == 'X') external_folders.push_back(file.path);
			files.push_back(std::move(file));
			after_row = true;
		}
		return files;
	}
} // namespace uam
