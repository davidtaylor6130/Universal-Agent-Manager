#pragma once

// User allow/ask/deny rules for permission requests, evaluated locally before any AI review.
//
// Rules only narrow: a deny rule answers with a one-time rejection, an ask rule keeps the request for the
// user, and an allow rule can only stand in for the AI reviewer's own one-time approval
// when the caller says that approval would have been permitted (Context::allow_permitted). Nothing here can
// approve a request outside the provider ceilings or the high-risk refusals; the caller owns that gate.
// YOLO is the one level with no checks: there no rule, including the built-in remote-commit rule, applies.
//
// Kept free of JSON, provider and platform types so it can be tested in isolation.

#include <algorithm>
#include <initializer_list>
#include <array>
#include <bitset>
#include <cstddef>
#include <deque>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace uam::command_rules
{

enum class Action
{
	Allow,
	Ask,
	Deny,
};

/// <summary>What a rule targets. Tool kinds come from the provider's structured kind field, never display text.</summary>
enum class Tool
{
	Any,      // Every request (deny/ask only).
	Command,  // Shell commands, matched by pattern against the typed native command.
	ReadOnly, // Commands the literal read filter admits and read/search tools inside the workspace.
	Edit,     // File changes.
	Fetch,    // Web fetches and searches (deny/ask only).
	Other,    // MCP and other tools UAM cannot classify (deny/ask only).
};

/// <summary>The structured category of one pending request.</summary>
enum class Category
{
	Command,
	Read,
	Edit,
	Fetch,
	Other,
};

struct Rule
{
	std::string id;
	Action action = Action::Ask;
	Tool tool = Tool::Command;
	std::string pattern;     // Command pattern; only used with Tool::Command.
	std::string provider_id; // Empty: every provider.
	std::string workspace;   // Empty: every workspace; otherwise this folder and everything inside it.
	bool enabled = true;
	bool operator==(const Rule&) const = default;
};

struct Context
{
	Category category = Category::Other;
	std::string_view command;  // Typed native command; empty when the provider supplied none.
	bool read_only = false;    // Admitted by the literal read filter or a read tool inside the read scope.
	std::string_view provider_id;
	std::string_view workspace;
	// Other folders the chat works for, such as the source folder of a worktree; a workspace rule matches any.
	std::string_view source_workspace;
	std::string_view folder_workspace;
	// Settings tester only: report scoped rules as if their provider and workspace applied.
	bool ignore_scope = false;
	// The hidden advanced override (settings key permission_remote_commits_without_approval). Off by default:
	// pushes and other remote commits then wait for the user under every permission level below YOLO.
	bool remote_commit_override = false;
	// The chat's permission level is YOLO, which has no checks: no rule holds, denies or approves anything.
	bool yolo = false;
	// The caller's ceiling: true only when the AI reviewer itself could have approved this request once
	// (AI Review tier, reviewer-eligible, within Plan/captured ceilings, not high risk, category checks passed).
	bool allow_permitted = false;
};

enum class Outcome
{
	NoMatch,  // Continue with the normal permission flow (AI review when it is on).
	Approve,  // An allow rule replaced the AI reviewer; approve once.
	Deny,     // Reject once.
	AskUser,  // Leave for the user; no automatic approval or AI review.
};

struct Decision
{
	Outcome outcome = Outcome::NoMatch;
	std::string rule_id;
	std::string reason;
	// An allow rule matched but the ceiling did not permit automatic approval; the normal flow continues.
	bool allow_blocked_by_ceiling = false;
	// The built-in remote-commit rule holds the request (a push, merge or SVN commit waits for the user).
	bool remote_commit = false;
};

inline constexpr std::size_t kMaxRules = 200;
/// <summary>Id reported for the built-in rule that holds pushes and other remote commits for the user.</summary>
inline constexpr std::string_view kRemoteCommitRuleId = "builtin-remote-commits";
inline constexpr std::string_view kRemoteCommitNotice = "Pushes, merges and other remote commits always wait for your approval.";
inline constexpr std::size_t kMaxPatternBytes = 512;
inline constexpr std::size_t kMaxFieldBytes = 1024;
inline constexpr std::size_t kMaxCommandBytes = 64 * 1024;
inline constexpr int kMaxNesting = 4;
// Bounds on agent-controlled input: past these the command is left for the user rather than analysed further,
// so matching stays linear in the command and the pattern.
inline constexpr std::size_t kMaxWordsPerSegment = 128;
inline constexpr std::size_t kMaxTotalWords = 4096;
inline constexpr std::size_t kMaxInvocations = 512;
inline constexpr std::size_t kMaxNestedBodies = 64;
inline constexpr std::size_t kMaxGlobWordBytes = 128;

inline std::string_view ActionName(Action action)
{
	return action == Action::Allow ? "allow" : action == Action::Deny ? "deny" : "ask";
}

inline std::optional<Action> ParseAction(std::string_view value)
{
	if (value == "allow") return Action::Allow;
	if (value == "ask") return Action::Ask;
	if (value == "deny") return Action::Deny;
	return std::nullopt;
}

inline std::string_view ToolName(Tool tool)
{
	switch (tool)
	{
	case Tool::Any: return "any";
	case Tool::Command: return "command";
	case Tool::ReadOnly: return "readOnly";
	case Tool::Edit: return "edit";
	case Tool::Fetch: return "fetch";
	case Tool::Other: return "other";
	}
	return "command";
}

inline std::optional<Tool> ParseTool(std::string_view value)
{
	for (Tool tool : {Tool::Any, Tool::Command, Tool::ReadOnly, Tool::Edit, Tool::Fetch, Tool::Other})
		if (ToolName(tool) == value) return tool;
	return std::nullopt;
}

/// <summary>Maps a provider's structured kind (and whether its input names a URL) to a category.</summary>
inline Category CategoryForKind(std::string_view kind, bool uses_network)
{
	std::string lower;
	for (char ch : kind)
		if (ch != ' ' && ch != '\t') lower.push_back(ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch);
	// A typed command stays a command even when it names a URL, so command rules still see curl and wget.
	if (lower == "commandexecution" || lower == "execute") return Category::Command;
	if (uses_network || lower == "fetch") return Category::Fetch;
	if (lower == "read" || lower == "search" || lower == "inspect" || lower == "list" || lower == "query" || lower == "find") return Category::Read;
	if (lower == "filechange" || lower == "edit" || lower == "write" || lower == "create" || lower == "delete" || lower == "move") return Category::Edit;
	return Category::Other;
}

namespace detail
{
	inline char Lower(char ch) { return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch - 'A' + 'a') : ch; }

	inline bool Space(char ch) { return ch == ' ' || ch == '\t'; }

	/// <summary>Glob over one word: `*` any run, `?` one character, `[...]` a class (`[!...]` negated).</summary>
	inline bool GlobMatch(std::string_view pattern, std::string_view text, bool fold_case = false)
	{
		std::size_t p = 0, t = 0, star_p = std::string_view::npos, star_t = 0;
		const auto eq = [&](char a, char b) { return fold_case ? Lower(a) == Lower(b) : a == b; };
		while (t < text.size())
		{
			if (p < pattern.size() && pattern[p] == '*')
			{
				star_p = p++;
				star_t = t;
				continue;
			}
			if (p < pattern.size() && pattern[p] == '[')
			{
				const std::size_t close = pattern.find(']', p + 2);
				if (close != std::string_view::npos)
				{
					std::size_t q = p + 1;
					const bool negate = pattern[q] == '!' || pattern[q] == '^';
					if (negate) ++q;
					bool found = false;
					for (; q < close; ++q)
					{
						if (q + 2 < close && pattern[q + 1] == '-')
						{
							const char low = fold_case ? Lower(pattern[q]) : pattern[q];
							const char high = fold_case ? Lower(pattern[q + 2]) : pattern[q + 2];
							const char value = fold_case ? Lower(text[t]) : text[t];
							found = found || (value >= low && value <= high);
							q += 2;
						}
						else found = found || eq(pattern[q], text[t]);
					}
					if (found != negate)
					{
						p = close + 1;
						++t;
						continue;
					}
				}
				else if (eq('[', text[t]))
				{
					++p;
					++t;
					continue;
				}
			}
			else if (p < pattern.size() && (pattern[p] == '?' || eq(pattern[p], text[t])))
			{
				++p;
				++t;
				continue;
			}
			if (star_p == std::string_view::npos) return false;
			p = star_p + 1;
			t = ++star_t;
		}
		while (p < pattern.size() && pattern[p] == '*') ++p;
		return p == pattern.size();
	}

	/// <summary>Whether a word is message or search text of its command, never the name of a file (MarkMessages).</summary>
	enum class Message : char
	{
		No,
		Likely, // Unless an option takes it as its value, or some shell splits the text into several arguments.
		Certain,
	};

	struct Word
	{
		std::string text;
		bool literal = true;  // No unquoted glob, tilde or brace expansion.
		bool dynamic = false; // Contains a parameter, command or ANSI-C expansion: its run-time value is unknown.
		bool quoted = false;
		bool brace_list = false; // Holds an unquoted {a,b} or {1..3} list: the shell turns it into several words.
		Message message = Message::No;
		bool message_only = false; // The command reads no file that a further word of that message could name.
		bool from_quotes = false; // Quote-blind reading only: the text was quoted before the quotes were removed.
		std::size_t begin = 0;   // Where the word sits in the text that was read, quotes included.
		std::size_t end = 0;
		std::vector<unsigned char> meta; // Per character of text: kGlobMark, kDynamicMark or 0 for plain text.
	};

	inline constexpr unsigned char kGlobMark = 1;    // Unquoted *, ?, [, ], { or }.
	inline constexpr unsigned char kDynamicMark = 2; // Part of $VAR, ${...}, $'...', %VAR% or a substitution.

	/// <summary>Whether the word holds an unquoted brace list with a comma or a `..` range at its top level.</summary>
	inline bool HasBraceList(const Word& word)
	{
		const std::string& text = word.text;
		for (std::size_t i = 0; i < text.size(); ++i)
		{
			if (text[i] != '{' || word.meta[i] != kGlobMark) continue;
			int depth = 0;
			for (std::size_t j = i; j < text.size(); ++j)
			{
				if (word.meta[j] == kGlobMark && text[j] == '{') ++depth;
				else if (word.meta[j] == kGlobMark && text[j] == '}' && --depth == 0) break;
				else if (depth == 1 && (text[j] == ',' || (text[j] == '.' && j + 1 < text.size() && text[j + 1] == '.'))) return true;
			}
		}
		return false;
	}

	/// <summary>A command or process substitution and the word that holds its output.</summary>
	struct Substitution
	{
		std::string body;
		std::size_t segment = 0; // Index into Lexed::segments.
		std::size_t word = 0;
	};

	struct Lexed
	{
		std::vector<std::vector<Word>> segments; // Simple commands split at control operators.
		std::vector<Substitution> nested;        // Command and process substitution bodies.
		bool ok = true;                          // Quotes and substitutions were closed.
		bool compound = false;                   // Operators, redirection, subshells or substitutions appeared.
		bool dynamic = false;                    // Any expansion whose value is only known at run time.
	};

	/// <summary>The lines of a here-document (`<<TAG` up to the line that holds only TAG) whose operator is at text[at].</summary>
	struct HereDocument
	{
		std::size_t end = std::string_view::npos; // Just past the closing tag; npos when there is no such document.
		bool quoted = false;                      // A quoted tag: the shell expands nothing in the lines.
	};

	inline HereDocument ReadHereDocument(std::string_view text, std::size_t at)
	{
		HereDocument document;
		if (!text.substr(at).starts_with("<<") || (at > 0 && text[at - 1] == '<')) return document;
		at += 2;
		const bool tabs = at < text.size() && text[at] == '-'; // <<- ignores tabs before the closing tag.
		if (tabs) ++at;
		while (at < text.size() && Space(text[at])) ++at;
		const std::size_t line = text.find('\n', at);
		if (line == std::string_view::npos) return document;
		std::string_view tag = text.substr(at, line - at);
		if (tag.ends_with('\r')) tag.remove_suffix(1);
		if (tag.size() > 2 && (tag.front() == '\'' || tag.front() == '"') && tag.back() == tag.front())
		{
			document.quoted = true;
			tag = tag.substr(1, tag.size() - 2);
		}
		if (tag.empty() || !std::all_of(tag.begin(), tag.end(), [](char ch) { return ch == '_' || (ch >= '0' && ch <= '9') || (Lower(ch) >= 'a' && Lower(ch) <= 'z'); })) return document;
		for (std::size_t begin = line + 1; begin < text.size();)
		{
			const std::size_t end = std::min(text.find('\n', begin), text.size());
			std::string_view content = text.substr(begin, end - begin);
			while (tabs && content.starts_with('\t')) content.remove_prefix(1);
			if (content.ends_with('\r')) content.remove_suffix(1);
			// The closing parenthesis of $( can share the last line.
			if (content == tag || (content.starts_with(tag) && content.substr(tag.size()).starts_with(')')))
			{
				document.end = static_cast<std::size_t>(content.data() - text.data()) + tag.size();
				return document;
			}
			begin = end + 1;
		}
		return document;
	}

	/// <summary>Returns the index just past the `)` closing a `$(` or `<(` body that starts at `begin`,
	/// skipping quoted text, or npos when it is unterminated.</summary>
	inline std::size_t SubstitutionEnd(std::string_view text, std::size_t begin)
	{
		int depth = 1;
		bool documents = true; // Stops looking after one without an end, so the scan stays linear.
		for (std::size_t i = begin; i < text.size(); ++i)
		{
			const char ch = text[i];
			if (ch == '\\') { ++i; continue; }
			if (documents && text.substr(i, 2) == "<<")
			{
				const HereDocument document = ReadHereDocument(text, i);
				documents = document.end != std::string_view::npos;
				if (documents) i = document.end - 1;
				continue;
			}
			if (ch == '\'')
			{
				const std::size_t close = text.find('\'', i + 1);
				if (close == std::string_view::npos) return std::string_view::npos;
				i = close;
				continue;
			}
			if (ch == '"')
			{
				std::size_t j = i + 1;
				for (; j < text.size() && text[j] != '"'; ++j)
					if (text[j] == '\\') ++j;
				if (j >= text.size()) return std::string_view::npos;
				i = j;
				continue;
			}
			if (ch == '(') ++depth;
			else if (ch == ')' && --depth == 0) return i + 1;
		}
		return std::string_view::npos;
	}

	inline std::size_t BacktickEnd(std::string_view text, std::size_t begin)
	{
		for (std::size_t i = begin; i < text.size(); ++i)
		{
			if (text[i] == '\\') { ++i; continue; }
			if (text[i] == '`') return i + 1;
		}
		return std::string_view::npos;
	}

	/// <summary>POSIX-shell-shaped lexer. It is deliberately conservative: anything it cannot read exactly marks
	/// the command compound or dynamic, which stops allow rules and makes deny evaluation over-approximate.</summary>
	inline Lexed Lex(std::string_view text)
	{
		Lexed out;
		std::vector<Word> segment;
		Word word;
		bool in_word = false;
		bool skip_next_word = false; // The word after a redirection operator names a file, not an argument.
		std::size_t i = 0;
		const auto put = [&](char value, unsigned char meta = 0)
		{
			if (word.text.empty() && !word.quoted) word.begin = i;
			word.text.push_back(value);
			word.meta.push_back(meta);
		};
		// Marks a parameter expansion starting at text[at] == '$' as one dynamic region; returns the index after it.
		const auto dynamic_name = [&](std::size_t at, bool in_double_quotes)
		{
			word.dynamic = out.dynamic = true;
			put('$', kDynamicMark);
			std::size_t j = at + 1;
			if (j < text.size() && (text[j] == '{' || (text[j] == '\'' && !in_double_quotes)))
			{
				const char close = text[j] == '{' ? '}' : '\'';
				std::size_t end = j + 1;
				while (end < text.size() && text[end] != close) end += close == '\'' && text[end] == '\\' ? 2 : 1; // $'\'' holds an escaped quote.
				const std::size_t stop = std::min(end + 1, text.size());
				for (; j < stop; ++j) put(text[j], kDynamicMark);
				return j;
			}
			if (j < text.size() && !((text[j] >= 'a' && text[j] <= 'z') || (text[j] >= 'A' && text[j] <= 'Z') || (text[j] >= '0' && text[j] <= '9') || text[j] == '_'))
			{
				if (text[j] != '"' && !Space(text[j])) put(text[j++], kDynamicMark); // $1-style specials: $?, $@, $#.
				return j;
			}
			while (j < text.size() && ((text[j] >= 'a' && text[j] <= 'z') || (text[j] >= 'A' && text[j] <= 'Z') || (text[j] >= '0' && text[j] <= '9') || text[j] == '_')) put(text[j++], kDynamicMark);
			return j;
		};
		// cmd.exe %VAR%: from '%' through the next '%' in the same word, as one dynamic region.
		const auto percent_name = [&](std::size_t at)
		{
			word.dynamic = out.dynamic = true;
			std::size_t end = at + 1;
			while (end < text.size() && text[end] != '%' && !Space(text[end]) && text[end] != '"' && text[end] != '\'') ++end;
			const std::size_t stop = end < text.size() && text[end] == '%' ? end + 1 : at + 1;
			for (std::size_t j = at; j < stop; ++j) put(text[j], kDynamicMark);
			return stop;
		};
		const auto put_text = [&](std::string_view value)
		{
			for (char c : value) put(c);
		};
		const auto end_word = [&]
		{
			if (!in_word) return;
			if (HasBraceList(word)) word.literal = false, word.brace_list = true;
			word.end = i;
			if (skip_next_word) skip_next_word = false;
			else segment.push_back(std::move(word));
			word = Word{};
			in_word = false;
		};
		const auto end_segment = [&]
		{
			end_word();
			if (!segment.empty()) out.segments.push_back(std::move(segment));
			segment.clear();
		};
		const auto substitution = [&](std::size_t body_begin, std::size_t end, std::size_t trim_tail)
		{
			if (end == std::string_view::npos)
			{
				out.ok = false;
				out.nested.push_back({std::string(text.substr(body_begin)), out.segments.size(), segment.size()});
				return text.size();
			}
			out.nested.push_back({std::string(text.substr(body_begin, end - body_begin - trim_tail)), out.segments.size(), segment.size()});
			out.compound = out.dynamic = true;
			word.dynamic = true;
			put('$', kDynamicMark); // Stands for the substitution's output inside the word.
			in_word = true;
			return end;
		};
		while (i < text.size())
		{
			const char ch = text[i];
			if (ch == '\\')
			{
				if (i + 1 >= text.size()) { ++i; continue; }
				if (text[i + 1] == '\n') { i += 2; continue; }
				if (text[i + 1] == '\r' && i + 2 < text.size() && text[i + 2] == '\n') { i += 3; continue; }
				put(text[i + 1]);
				in_word = true;
				i += 2;
				continue;
			}
			if (ch == '\'')
			{
				const std::size_t close = text.find('\'', i + 1);
				if (!in_word) word.begin = i;
				if (close == std::string_view::npos) { out.ok = false; put_text(text.substr(i + 1)); in_word = true; break; }
				put_text(text.substr(i + 1, close - i - 1));
				word.quoted = in_word = true;
				i = close + 1;
				continue;
			}
			if (ch == '"')
			{
				if (!in_word) word.begin = i;
				word.quoted = in_word = true;
				std::size_t j = i + 1;
				bool closed = false;
				while (j < text.size())
				{
					const char inner = text[j];
					if (inner == '"') { closed = true; ++j; break; }
					if (inner == '\\' && j + 1 < text.size())
					{
						const char next = text[j + 1];
						if (next == '"' || next == '\\' || next == '$' || next == '`') put(next);
						else if (next != '\n') { put('\\'); put(next); }
						j += 2;
						continue;
					}
					if (inner == '`')
					{
						j = substitution(j + 1, BacktickEnd(text, j + 1), 1);
						continue;
					}
					if (inner == '$' && j + 1 < text.size() && text[j + 1] == '(')
					{
						j = substitution(j + 2, SubstitutionEnd(text, j + 2), 1);
						continue;
					}
					if (inner == '$' && j + 1 < text.size() && text[j + 1] != '"')
					{
						j = dynamic_name(j, true);
						continue;
					}
					if (inner == '%')
					{
						j = percent_name(j);
						continue;
					}
					put(inner);
					++j;
				}
				if (!closed) { out.ok = false; break; }
				i = j;
				continue;
			}
			if (ch == '`')
			{
				i = substitution(i + 1, BacktickEnd(text, i + 1), 1);
				continue;
			}
			if (ch == '$')
			{
				if (i + 1 < text.size() && text[i + 1] == '(')
				{
					i = substitution(i + 2, SubstitutionEnd(text, i + 2), 1);
					continue;
				}
				// $VAR, ${...}, $'...' (ANSI-C), $"..." (locale) and $1: the value is only known at run time.
				in_word = true;
				i = dynamic_name(i, false);
				continue;
			}
			// '#' is deliberately not a comment: cmd.exe has none, so text after it can still run there.
			if (ch == '%')
			{
				// cmd.exe expands %VAR% before it parses operators, so the value is only known at run time.
				in_word = true;
				i = percent_name(i);
				continue;
			}
			if (Space(ch))
			{
				end_word();
				++i;
				continue;
			}
			if (ch == '\n' || ch == '\r' || ch == ';' || ch == '|' || ch == '(' || ch == ')')
			{
				end_segment();
				out.compound = true;
				++i;
				continue;
			}
			if (ch == '&')
			{
				if (i + 1 < text.size() && text[i + 1] == '>')
				{
					end_word();
					out.compound = true;
					i += 2;
					while (i < text.size() && text[i] == '>') ++i;
					skip_next_word = true;
					continue;
				}
				end_segment();
				out.compound = true;
				++i;
				continue;
			}
			if (ch == '<' || ch == '>')
			{
				// A file-descriptor number attached to the operator (2>file) is part of the redirection.
				if (in_word && !word.quoted && !word.text.empty() &&
				    std::all_of(word.text.begin(), word.text.end(), [](char c) { return c >= '0' && c <= '9'; }))
				{
					word = Word{};
					in_word = false;
				}
				end_word();
				out.compound = true;
				++i;
				if (i < text.size() && text[i] == '(')
				{
					// Process substitution: <(...) or >(...).
					i = substitution(i + 1, SubstitutionEnd(text, i + 1), 1);
					word = Word{};
					in_word = false;
					continue;
				}
				while (i < text.size() && (text[i] == '<' || text[i] == '>' || text[i] == '&' || text[i] == '|')) ++i;
				// >&2 and <&- name a descriptor, not a file.
				if (i < text.size() && (text[i] == '-' || (text[i] >= '0' && text[i] <= '9')) && i > 0 && text[i - 1] == '&')
				{
					while (i < text.size() && !Space(text[i]) && text[i] != ';' && text[i] != '|' && text[i] != '&' && text[i] != '\n') ++i;
					continue;
				}
				skip_next_word = true;
				continue;
			}
			// '~' stays literal text: the home directory is a fixed path, and patterns such as `*.ssh/*` match it as written.
			// Braces only expand as a list (checked when the word ends), so `{}` and `@{1}` stay literal.
			const bool glob = ch == '*' || ch == '?' || ch == '[' || ch == ']';
			if (glob) word.literal = false;
			put(ch, glob || ch == '{' || ch == '}' ? kGlobMark : 0);
			in_word = true;
			++i;
		}
		end_segment();
		return out;
	}

	inline Lexed LexPattern(std::string_view pattern)
	{
		// Patterns use the same quoting so a rule can name an argument with spaces; glob characters stay literal
		// text here and are interpreted by GlobMatch.
		return Lex(pattern);
	}

	/// <summary>The program name a shell looks up: its last path component, lower-cased, without .exe.</summary>
	inline std::string ProgramName(std::string_view word)
	{
		if (const std::size_t slash = word.find_last_of("/\\"); slash != std::string_view::npos) word.remove_prefix(slash + 1);
		std::string name;
		for (char ch : word) name.push_back(Lower(ch));
		for (std::string_view extension : {".exe", ".cmd", ".bat", ".com", ".ps1"})
			if (name.size() > extension.size() && name.ends_with(extension)) { name.resize(name.size() - extension.size()); break; }
		return name;
	}

	inline bool Assignment(const Word& word)
	{
		const std::size_t equals = word.text.find('=');
		if (equals == std::string::npos || equals == 0) return false;
		const char first = word.text.front();
		if (first >= '0' && first <= '9') return false;
		return std::all_of(word.text.begin(), word.text.begin() + static_cast<std::ptrdiff_t>(equals),
		    [](char ch) { return ch == '_' || (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9'); });
	}

	inline std::string LowerText(std::string_view text)
	{
		std::string lower;
		for (char ch : text) lower.push_back(Lower(ch));
		return lower;
	}

	inline bool OneOf(std::string_view value, std::initializer_list<std::string_view> list)
	{
		return std::find(list.begin(), list.end(), value) != list.end();
	}

	inline bool IsOption(std::string_view word) { return word.size() > 1 && word.starts_with('-'); }

	/// <summary>A program, shell keyword or subcommand that runs the program named after it.</summary>
	struct Runner
	{
		std::string_view name;
		std::string_view verb;    // The subcommand that runs something (`uv run`); empty when the program always does.
		std::size_t operands = 0; // Operands of its own before the program, such as a duration, a lock file or a host.
	};

	inline constexpr Runner kRunners[] = {
	    {"command", "", 0}, {"builtin", "", 0}, {"exec", "", 0}, {"time", "", 0}, {"nice", "", 0}, {"ionice", "", 0}, {"timeout", "", 1}, {"gtimeout", "", 1},
	    {"stdbuf", "", 0}, {"caffeinate", "", 0}, {"chrt", "", 1}, {"taskset", "", 1}, {"unbuffer", "", 0}, {"nohup", "", 0}, {"setsid", "", 0}, {"sudo", "", 0},
	    {"doas", "", 0}, {"env", "", 0}, {"xargs", "", 0}, {"watch", "", 0}, {"strace", "", 0}, {"ltrace", "", 0}, {"then", "", 0}, {"do", "", 0}, {"else", "", 0},
	    {"elif", "", 0}, {"if", "", 0}, {"while", "", 0}, {"until", "", 0}, {"!", "", 0}, {"{", "", 0}, {"}", "", 0}, {"start", "", 1}, {"start-process", "", 0},
	    {"runas", "", 0}, {"flock", "", 1}, {"chroot", "", 1}, {"systemd-run", "", 0}, {"script", "", 1}, {"busybox", "", 0}, {"nsenter", "", 0}, {"unshare", "", 0},
	    {"firejail", "", 0}, {"parallel", "", 0}, {"call", "", 0}, {"wsl", "", 0}, {"arch", "", 0}, {"xcrun", "", 0}, {"coproc", "", 0}, {"try", "", 0},
	    {"foreach-object", "", 0}, {".", "", 0}, {"ssh", "", 1}, {"pkexec", "", 0}, {"gosu", "", 1}, {"su-exec", "", 1}, {"setpriv", "", 0}, {"prlimit", "", 0},
	    {"numactl", "", 0}, {"fakeroot", "", 0}, {"xvfb-run", "", 0}, {"winpty", "", 0}, {"forfiles", "", 0}, {"screen", "", 0}, {"tmux", "", 1}, {"npx", "", 0},
	    {"uv", "run", 0}, {"poetry", "run", 0}, {"pipenv", "run", 0}, {"pdm", "run", 0}, {"hatch", "run", 0}, {"rye", "run", 0}, {"pixi", "run", 0},
	    {"conda", "run", 0}, {"mamba", "run", 0}, {"micromamba", "run", 0}, {"bundle", "exec", 0}, {"npm", "exec", 0}, {"npm", "x", 0}, {"pnpm", "exec", 0},
	    {"yarn", "exec", 0}, {"mise", "exec", 0}, {"mise", "x", 0}, {"asdf", "exec", 0}, {"pyenv", "exec", 0}, {"rbenv", "exec", 0}, {"direnv", "exec", 1},
	    {"rustup", "run", 1}, {"op", "run", 0}, {"doppler", "run", 0}, {"docker", "exec", 1}, {"docker", "run", 1}, {"podman", "exec", 1},
	    {"podman", "run", 1}, {"kubectl", "exec", 1}, {"devbox", "run", 0}};

	/// <summary>A word that can be the command a program takes, and whether it cannot be anything else.</summary>
	struct CommandWord
	{
		std::size_t at = 0;
		bool certain = false;
	};

	/// <summary>Where a program's command word can be, from words[start], after its `own` operands: the first operand that no
	/// option precedes, and each one before it that UAM cannot tell from an own operand or an option's value.</summary>
	inline std::vector<CommandWord> CommandWords(const std::vector<Word>& words, std::size_t start, std::size_t own = 0)
	{
		std::vector<CommandWord> found;
		bool after_option = false;
		for (std::size_t i = start; i < words.size(); ++i)
		{
			const std::string_view text = words[i].text;
			if (text == "--" || Assignment(words[i])) { after_option = false; continue; }
			if (IsOption(text)) { after_option = text.find('=') == std::string_view::npos; continue; }
			const bool certain = !after_option && own == 0;
			if (!after_option && own > 0)
			{
				--own;
				if (found.empty()) continue; // No option came before it, so it is an own operand.
			}
			found.push_back({i, certain});
			if (certain) break;
			after_option = false;
		}
		return found;
	}

	/// <summary>Where the value of an option sits: its word, and the offset of the value in it.</summary>
	struct OptionValue
	{
		std::size_t word = 0;
		std::size_t offset = 0;
	};

	/// <summary>The value words[at] gives to the option `letter` or one of the long `names`: the next word, the text after `=`
	/// or the rest of the word. `flags` are letters without a value that may come first in the same word (-am text).</summary>
	inline std::optional<OptionValue> ValueOf(const std::vector<Word>& words, std::size_t at, char letter, std::string_view flags, std::initializer_list<std::string_view> names)
	{
		const std::string_view text = words[at].text;
		std::size_t end = 0;
		if (text.starts_with("--"))
		{
			end = std::min(text.find('='), text.size());
			if (!OneOf(text.substr(0, end), names)) return std::nullopt;
		}
		else
		{
			if (!IsOption(text)) return std::nullopt;
			end = 1;
			while (end < text.size() && text[end] != letter && flags.find(text[end]) != std::string_view::npos) ++end;
			if (end == text.size() || text[end] != letter) return std::nullopt;
		}
		if (end + 1 < text.size() || (end < text.size() && text[end] == '=')) return OptionValue{at, end + 1};
		if (at + 1 < words.size()) return OptionValue{at + 1, 0};
		return std::nullopt;
	}

	/// <summary>Programs that run a command string the way a POSIX shell does, after -c.</summary>
	inline bool PosixShell(std::string_view name)
	{
		return OneOf(name, {"bash", "sh", "zsh", "dash", "ksh", "mksh", "csh", "tcsh", "fish", "ash", "nu", "busybox", "wsl", "su", "script", "npx", "npm", "nix", "nix-shell"});
	}

	/// <summary>Options after which such a program reads a command string: -c, a flag cluster holding it (-lc, -ec) and the
	/// long names.</summary>
	inline bool CommandStringOption(std::string_view word)
	{
		if (OneOf(word, {"--command", "--session-command", "--call", "--run"})) return true;
		return IsOption(word) && word.find('c') != std::string_view::npos &&
		       std::all_of(word.begin() + 1, word.end(), [](char ch) { return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z'); });
	}

	/// <summary>How sure it is that a word is a program the command runs.</summary>
	enum class Position : char
	{
		Possible, // Any later word of a runner, in case its options hide where the program is. Rules check it; risk does not.
		Likely,   // The program, unless a runner's option takes the word as its value.
		Certain,
	};

	struct Invocation
	{
		std::size_t segment = 0; // Index into CommandView::segments.
		std::size_t start = 0;   // Word where the program starts.
		Position position = Position::Certain;
	};

	struct CommandView
	{
		std::deque<std::vector<Word>> segments;   // Simple commands from every lexing pass and nested body.
		std::vector<Invocation> invocations;      // Each starts at a program word; ranges, never copies.
		std::vector<std::string> nested;          // Command strings run by shells, eval and substitutions.
		std::size_t total_words = 0;
		std::size_t nested_bodies = 0;
		bool unresolved = false;                  // A program word is computed at run time, or the text is too
		                                          // large or malformed to analyse completely.
	};

	inline void AddInvocation(CommandView& view, std::size_t segment, std::size_t start, Position position)
	{
		if (view.invocations.size() >= kMaxInvocations) { view.unresolved = true; return; }
		view.invocations.push_back({segment, start, position});
	}

	inline void AddNested(CommandView& view, std::string body, int depth)
	{
		if (depth >= kMaxNesting || view.nested_bodies >= kMaxNestedBodies) { view.unresolved = true; return; }
		++view.nested_bodies;
		view.nested.push_back(std::move(body));
	}

	/// <summary>Git subcommands that only change the local repository or read from a remote. Any other
	/// subcommand may be an alias from the user's Git configuration, which could push.</summary>
	inline bool LocalGitSubcommand(std::string_view name)
	{
		return OneOf(name, {"add", "am", "apply", "archive", "bisect", "blame", "branch", "bundle", "cat-file", "check-ignore", "checkout", "cherry",
		    "cherry-pick", "clean", "clone", "commit", "config", "count-objects", "describe", "diff", "diff-files", "diff-index", "diff-tree", "difftool",
		    "fetch", "for-each-ref", "format-patch", "fsck", "gc", "grep", "help", "init", "log", "ls-files", "ls-remote", "ls-tree", "maintenance", "merge",
		    "merge-base", "mergetool", "mv", "notes", "pull", "range-diff", "rebase", "reflog", "remote", "repack", "replace", "reset", "restore", "rev-list",
		    "rev-parse", "revert", "rm", "shortlog", "show", "show-ref", "sparse-checkout", "stash", "status", "submodule", "switch", "symbolic-ref", "tag",
		    "update-index", "update-ref", "var", "verify-commit", "verify-tag", "version", "whatchanged", "worktree", "write-tree", "stage", "show-branch", "prune",
		    "annotate", "hash-object", "rerere", "filter-branch", "commit-graph", "name-rev", "check-attr", "pack-refs", "read-tree", "merge-tree",
		    "interpret-trailers", "request-pull", "gui", "citool", "fast-export", "fast-import", "mailinfo", "mailsplit", "check-ref-format", "multi-pack-index",
		    "prune-packed", "verify-pack", "index-pack", "pack-objects", "unpack-objects", "checkout-index", "merge-file", "patch-id", "column",
		    "update-server-info", "check-mailmap", "credential-cache", "get-tar-commit-id", "ls-remote", "mktag", "mktree", "replay", "restore", "scalar",
		    "shell", "stripspace", "unpack-file", "diagnose", "bugreport", "init-db", "instaweb", "range-diff", "send-email"});
	}

	/// <summary>Non-option words after `start`, skipping the values of the listed options.</summary>
	inline std::vector<std::size_t> Operands(const std::vector<Word>& words, std::size_t start, std::initializer_list<std::string_view> valued_options)
	{
		std::vector<std::size_t> operands;
		for (std::size_t i = start; i < words.size(); ++i)
		{
			const std::string_view text = words[i].text;
			if (text == "--") { for (++i; i < words.size(); ++i) operands.push_back(i); break; }
			if (text.size() > 1 && text.starts_with('-'))
			{
				if (text.find('=') == std::string_view::npos && OneOf(text, valued_options)) ++i;
				continue;
			}
			operands.push_back(i);
		}
		return operands;
	}

	/// <summary>The version-control program a command runs. `gh` counts because its commands merge and publish.</summary>
	enum class VcsProgram
	{
		None,
		Git,
		Svn,
		GitHub,
	};

	/// <summary>A Git, SVN or GitHub CLI command, read past the program's own options. Every rule that names one of these
	/// programs works from this reading.</summary>
	struct VcsCommand
	{
		VcsProgram program = VcsProgram::None;
		std::string subcommand;            // Lower-cased; empty when the command names none.
		std::size_t at = 0;                // Its word: the program itself for `git-push`.
		bool expanded = false;             // The shell expands it, so it is only known at run time.
		std::vector<std::size_t> operands; // Every operand after the subcommand.
	};

	inline VcsCommand ReadVcsCommand(const std::vector<Word>& words, std::size_t start)
	{
		VcsCommand command;
		const std::string name = ProgramName(words[start].text);
		const auto git_operands = [&] { return Operands(words, start + 1, {"-C", "-c", "--git-dir", "--work-tree", "--namespace", "--exec-path", "--config-env", "--super-prefix", "--attr-source", "--shallow-file"}); };
		if (name.starts_with("git-") && name.size() > 4)
		{
			// Git's own programs: git-push, git-send-pack, git-svn, git-subtree, git-lfs and the rest.
			command.program = VcsProgram::Git;
			command.subcommand = name.substr(4);
			command.at = start;
			command.operands = git_operands();
			return command;
		}
		if (name == "git" || name == "hub") // hub is git with GitHub commands.
		{
			command.program = VcsProgram::Git;
			command.operands = git_operands();
		}
		else if (name == "svn")
		{
			command.program = VcsProgram::Svn;
			command.operands = Operands(words, start + 1, {"-m", "--message", "-F", "--file", "--username", "--password", "--config-dir",
			    "--config-option", "-r", "--revision", "--depth", "--set-depth", "--targets", "--encoding", "--with-revprop", "--changelist", "--cl", "--accept",
			    "--native-eol", "-c", "--change", "--editor-cmd", "--diff-cmd", "--diff3-cmd", "-l", "--limit", "-x", "--extensions",
			    "--trust-server-cert-failures", "--show-item", "--search", "--search-and", "--strip", "--old", "--new", "--show-revs"});
		}
		else if (name == "gh")
		{
			command.program = VcsProgram::GitHub;
			command.operands = Operands(words, start + 1, {"-R", "--repo", "-h", "--hostname", "-u", "--user", "-X", "--method", "-f", "-F", "--field", "--raw-field",
			    "--input", "-H", "--header", "-q", "--jq", "-t", "--template", "--cache", "-p", "--preview"});
		}
		if (command.operands.empty()) return command;
		command.at = command.operands.front();
		command.operands.erase(command.operands.begin());
		command.expanded = words[command.at].dynamic || !words[command.at].literal;
		command.subcommand = LowerText(words[command.at].text);
		return command;
	}

	/// <summary>Marks the words of the command at words[start] that are commit or review messages, or text to search for.
	/// They name no file, so file patterns for any program skip them. Anything unclear stays unmarked.</summary>
	inline void MarkMessages(std::vector<Word>& words, std::size_t start, const VcsCommand& command)
	{
		// The command ends early inside find -exec ... ; or a block.
		const auto ends = [&](std::size_t i) { return OneOf(words[i].text, {"--", ";", "}"}) || (words[i].text == "+" && words[i - 1].text == "{}"); };
		// Marks words[at], which words[option] supplies. An option UAM does not know before that one may have taken it as its value.
		const auto mark = [&](std::size_t at, std::size_t option, std::string_view flags)
		{
			const std::string_view before = words[option - 1].text;
			const bool known = !IsOption(before) || before.find('=') != std::string_view::npos ||
			                   (before.starts_with("--") ? OneOf(before, {"--all", "--allow-empty", "--amend", "--annotate", "--approve", "--cached", "--draft", "--fill", "--files-with-matches", "--hidden", "--ignore-case",
			                                                   "--line-number", "--no-commit", "--no-edit", "--no-ff", "--no-gpg-sign", "--no-verify", "--oneline", "--patch", "--quiet", "--recursive", "--request-changes", "--signoff",
			                                                   "--squash", "--staged", "--stat", "--verbose", "--web"})
			                                             : before.find_first_not_of(flags, 1) == std::string_view::npos);
			words[at].message = known && !words[at].from_quotes ? Message::Certain : Message::Likely;
		};
		const auto mark_values = [&](char letter, std::string_view flags, std::initializer_list<std::string_view> names, bool message_only = false)
		{
			for (std::size_t i = start + 1; i < words.size() && !ends(i); ++i)
				if (const std::optional<OptionValue> value = ValueOf(words, i, letter, flags, names))
				{
					mark(value->word, i, flags);
					words[value->word].message_only = message_only;
					i = value->word;
				}
		};
		// A search takes its patterns from -e, or else from the first operand unless they come from a file (-f, rg --files).
		const auto mark_pattern = [&](std::size_t from, std::string_view valued, std::string_view flags)
		{
			bool supplied = false;
			for (std::size_t i = from; i < words.size() && !ends(i); ++i)
			{
				const std::string_view text = words[i].text;
				const std::string_view name = text.substr(0, text.find('='));
				if (const std::optional<OptionValue> value = ValueOf(words, i, 'e', flags, {"--regexp"}))
				{
					supplied = true;
					mark(value->word, i, flags);
					i = value->word;
				}
				else if (text.starts_with("--") ? std::string_view("--regexp").starts_with(name) || std::string_view("--file").starts_with(name) || name.starts_with("--file")
				                                : IsOption(text) && text.find_first_of("ef") != std::string_view::npos) supplied = true;
			}
			for (std::size_t i = from; i < words.size() && !supplied; ++i)
			{
				const std::string_view text = words[i].text;
				if (text == "--" && i + 1 < words.size()) return mark(i + 1, i + 1, flags);
				if (ends(i)) return;
				if (!IsOption(text)) return mark(i, i, flags);
				if (text.size() == 2 && valued.find(text[1]) != std::string_view::npos) ++i;
			}
		};
		const std::string name = ProgramName(words[start].text);
		const std::string_view sub = command.subcommand;
		constexpr std::string_view grep_flags = "EFGHILPRUZabchilnopqrsvwxyz";
		if (OneOf(name, {"grep", "egrep", "fgrep"})) mark_pattern(start + 1, "ABm", grep_flags);
		else if (name == "rg") mark_pattern(start + 1, "ABCmgtTjMr", "FHILNPSUabchilnopqsuvwxz");
		else if (command.program == VcsProgram::Git && sub == "grep") mark_pattern(command.at + 1, "ABCm", grep_flags);
		else if (command.program == VcsProgram::Git && OneOf(sub, {"commit", "commit-tree", "tag", "merge", "notes", "stash"})) mark_values('m', "aeinopqsvz", {"--message"}, true);
		else if (command.program == VcsProgram::Git && OneOf(sub, {"log", "show", "shortlog", "rev-list", "whatchanged", "diff", "reflog"}))
		{
			mark_values('S', "0123456789pu", {"--grep", "--grep-reflog", "--author", "--committer"});
			mark_values('G', "0123456789pu", {});
		}
		else if (command.program == VcsProgram::Svn) mark_values('m', "gNqRuv", {"--message", "--search", "--search-and"}, OneOf(sub, {"commit", "ci"}));
		else if (command.program == VcsProgram::GitHub && OneOf(sub, {"pr", "issue", "release"}))
		{
			mark_values('t', "dfsw", {"--title", "--subject"}, sub != "release");
			mark_values('b', "dfsw", {"--body"}, sub != "release");
			mark_values('n', "dp", {"--notes"});
			mark_values('S', "", {"--search"});
		}
	}

	/// <summary>Everything a program starting at words[i] could run: the program itself, shell -c, cmd /c,
	/// PowerShell -Command, eval and iex strings, find -exec targets and the program behind a runner such as sudo, env,
	/// xargs or `uv run`. After a runner that always runs something, every later word is also a possible program, so an
	/// option UAM does not know cannot hide it. Over-approximates on purpose (deny side); `visited` keeps it linear in
	/// the segment's words.</summary>
	inline void CollectFrom(std::size_t segment_index, std::size_t i, CommandView& view, int depth, std::vector<char>& visited, Position position)
	{
		std::vector<Word>& words = view.segments[segment_index];
		while (i < words.size() && (Assignment(words[i]) || words[i].text == "--")) ++i;
		if (i >= words.size() || visited[i] > static_cast<char>(position)) return;
		visited[i] = static_cast<char>(static_cast<char>(position) + 1);
		// A program computed at run time ($X, %X%, a glob or a brace list) cannot be checked against rules. It might be a
		// shell, so its -c or /c string is checked too.
		const bool computed = words[i].dynamic || !words[i].literal;
		if (computed) view.unresolved = true;
		AddInvocation(view, segment_index, i, position);
		const std::string name = ProgramName(words[i].text);
		const auto rest_of_line = [&](std::size_t from, std::string first)
		{
			for (std::size_t k = from; k < words.size(); ++k) first += " " + words[k].text;
			return first;
		};
		if (name == "invoke-command") view.unresolved = true; // Runs a script block UAM does not parse.
		if ((name == "eval" || name == "trap") && i + 1 < words.size()) AddNested(view, rest_of_line(i + 2, words[i + 1].text), depth);
		if (name == "cmd" || computed)
		{
			// cmd runs the rest of the line after /c, /k or /r, which other switches can precede in the same word (/d/c)
			// and the command can follow (/crm). Git Bash needs the slash doubled (//c).
			for (std::size_t j = i + 1; j < words.size(); ++j)
			{
				std::string_view text = words[j].text;
				bool run = false;
				while (!run && text.size() > 1 && (text[0] == '/' || text[0] == '-'))
				{
					text.remove_prefix(std::min(text.find_first_not_of("/-"), text.size()));
					run = !text.empty() && (Lower(text[0]) == 'c' || Lower(text[0]) == 'k' || Lower(text[0]) == 'r');
					text.remove_prefix(run ? 1 : std::min(text.find('/'), text.size()));
				}
				if (!run) continue;
				AddNested(view, rest_of_line(j + 1, std::string(text)), depth);
				break;
			}
		}
		const bool powershell = OneOf(name, {"powershell", "pwsh", "iex", "invoke-expression"});
		if (powershell || computed)
		{
			// PowerShell accepts any clear beginning of an option name after -, --, / or a typographic dash. It runs the rest
			// of the line after -Command, or from the first word that is neither an option nor an option's value.
			bool after_option = false, placed = computed;
			for (std::size_t j = i + 1; j < words.size(); ++j)
			{
				const std::string text = LowerText(words[j].text);
				std::string_view option = text;
				while (option.starts_with('-') || (option.size() == text.size() && option.starts_with('/')) ||
				       option.starts_with("\xE2\x80\x93") || option.starts_with("\xE2\x80\x94") || option.starts_with("\xE2\x80\x95"))
					option.remove_prefix(option.starts_with('-') || option.starts_with('/') ? 1 : 3);
				if (option.size() == text.size())
				{
					if (!placed) AddNested(view, rest_of_line(j + 1, words[j].text), depth);
					placed = placed || !after_option;
					after_option = false;
					continue;
				}
				after_option = true;
				const std::size_t colon = std::min(option.find(':'), option.size());
				const std::string_view key = option.substr(0, colon);
				const auto begins = [&](std::string_view full) { return !key.empty() && full.starts_with(key); };
				// - reads the script from standard input, and -EncodedCommand carries base64 code UAM cannot read.
				if (powershell && (key.empty() || begins("encodedcommand") || key == "ec")) view.unresolved = true;
				else if (begins("commandwithargs") || key == "cwa")
				{
					if (colon < option.size()) AddNested(view, rest_of_line(j + 1, words[j].text.substr(text.size() - option.size() + colon + 1)), depth);
					else if (j + 1 < words.size() && words[j + 1].text != "-") AddNested(view, rest_of_line(j + 2, words[j + 1].text), depth);
					else view.unresolved = true;
					break;
				}
				else if (begins("file")) break; // A script file and its arguments.
			}
		}
		if (PosixShell(name) || computed)
		{
			for (std::size_t j = i + 1; j < words.size(); ++j)
			{
				const std::string& text = words[j].text;
				if (CommandStringOption(text))
				{
					// The string is the next operand; more options, some with a value, can come first (-c -o pipefail 'x').
					const std::vector<CommandWord> strings = CommandWords(words, j + 1);
					for (const CommandWord& string : strings) AddNested(view, words[string.at].text, depth);
					if (!strings.empty() && strings.front().at + 1 < words.size()) AddNested(view, rest_of_line(strings.front().at + 1, words[strings.front().at].text), depth);
				}
				else if (text.starts_with("--command=") || text.starts_with("--call=") || text.starts_with("--session-command=")) AddNested(view, text.substr(text.find('=') + 1), depth);
				else if (text.starts_with("-c") && text.size() > 2) AddNested(view, text.substr(2), depth);
			}
		}
		const VcsCommand vcs = ReadVcsCommand(words, i);
		if (position == Position::Certain) MarkMessages(words, i, vcs);
		if (vcs.program == VcsProgram::Git && !vcs.subcommand.empty())
		{
			// Subcommands that run other commands: `submodule foreach <cmd>`, `bisect run <cmd>`, `rebase -x <cmd>`
			// and `difftool -x/--extcmd <cmd>`.
			const std::string_view sub = vcs.subcommand;
			for (std::size_t j = vcs.at + 1; j < words.size(); ++j)
			{
				const std::string_view text = words[j].text;
				if ((sub == "submodule" && text == "foreach") || (sub == "bisect" && text == "run"))
				{
					std::size_t k = j + 1;
					while (k < words.size() && words[k].text.starts_with('-')) ++k;
					if (k < words.size()) AddNested(view, rest_of_line(k + 1, words[k].text), depth);
					break;
				}
				const std::optional<OptionValue> run = sub == "rebase" ? ValueOf(words, j, 'x', "fikmnqrv", {"--exec"})
				    : sub == "difftool" ? ValueOf(words, j, 'x', "dgy", {"--extcmd"}) : std::nullopt;
				if (run) AddNested(view, words[run->word].text.substr(run->offset), depth);
			}
		}
		if (vcs.program == VcsProgram::Git)
		{
			// `git -c alias.x='push --force' x` defines and runs an alias on the command line; a `!` alias runs a shell.
			for (std::size_t j = i + 1; j + 1 < words.size(); ++j)
			{
				if (words[j].text != "-c" || !LowerText(words[j + 1].text).starts_with("alias.")) continue;
				const std::size_t equals = words[j + 1].text.find('=');
				if (equals == std::string::npos) continue;
				const std::string body = words[j + 1].text.substr(equals + 1);
				AddNested(view, body.starts_with('!') ? body.substr(1) : "git " + body, depth);
			}
		}
		if (!vcs.subcommand.empty() && !vcs.expanded && (vcs.at != i + 1 || name == "hub"))
		{
			// The same command with the program's own options left out and its usual name, so `git push` also covers
			// `git -C repo push`, `git-push` and `hub push`.
			const std::string_view program = vcs.program == VcsProgram::Git ? "git" : vcs.program == VcsProgram::Svn ? "svn" : "gh";
			std::vector<Word> plain(vcs.at == i ? 2 : 1);
			plain.front().text = program;
			if (vcs.at == i) plain.back().text = vcs.subcommand;
			plain.insert(plain.end(), words.begin() + static_cast<std::ptrdiff_t>(vcs.at == i ? i + 1 : vcs.at), words.end());
			if (view.total_words + plain.size() > kMaxTotalWords) view.unresolved = true;
			else
			{
				view.total_words += plain.size();
				view.segments.push_back(std::move(plain));
				AddInvocation(view, view.segments.size() - 1, 0, position);
			}
		}
		if (name == "find" || name == "fd" || name == "parallel")
		{
			for (std::size_t j = i + 1; j + 1 < words.size(); ++j)
				if (OneOf(ProgramName(words[j].text), {"-exec", "-execdir", "-ok", "-okdir", "--exec", "-x", "--exec-batch", ":::"}))
					CollectFrom(segment_index, j + 1, view, depth, visited, position);
		}
		if (name == "env")
		{
			// env -S / --split-string runs its value as a command line.
			for (std::size_t j = i + 1; j < words.size(); ++j)
				if (const std::optional<OptionValue> line = ValueOf(words, j, 'S', "i0v", {"--split-string"})) AddNested(view, words[line->word].text.substr(line->offset), depth);
		}
		for (const Runner& runner : kRunners)
		{
			if (runner.name != name) continue;
			std::size_t first = i + 1;
			if (!runner.verb.empty())
			{
				const std::vector<CommandWord> verbs = CommandWords(words, first);
				const auto verb = std::find_if(verbs.begin(), verbs.end(), [&](const CommandWord& word) { return LowerText(words[word.at].text) == runner.verb; });
				if (verb == verbs.end()) continue;
				first = verb->at + 1;
			}
			const std::vector<CommandWord> programs = CommandWords(words, first, runner.operands);
			auto program = programs.begin();
			for (std::size_t j = first; j < words.size(); ++j)
			{
				if (program != programs.end() && program->at == j) CollectFrom(segment_index, j, view, depth, visited, std::min(position, (program++)->certain ? Position::Certain : Position::Likely));
				else if (runner.verb.empty() && !Assignment(words[j]) && words[j].text != "--") CollectFrom(segment_index, j, view, depth, visited, Position::Possible);
			}
		}
	}

	/// <summary>Whether an unquoted `{` starts the word and opens a block, rather than `{}` or a brace list.</summary>
	inline bool OpensBlock(const Word& word)
	{
		return !word.from_quotes && word.text.starts_with('{') && word.meta.front() == kGlobMark && !word.brace_list && !word.text.starts_with("{}");
	}

	/// <summary>Removes the unquoted braces that open a block at the start of a longer word: {git.</summary>
	inline void DropBlockStart(Word& word)
	{
		std::size_t count = 0;
		while (count + 1 < word.text.size() && word.text[count] == '{' && word.meta[count] == kGlobMark) ++count;
		word.text.erase(0, count);
		word.meta.erase(word.meta.begin(), word.meta.begin() + static_cast<std::ptrdiff_t>(count));
	}

	/// <summary>Removes the unquoted braces that close a block at the end of a longer word: push}.</summary>
	inline void DropBlockEnd(Word& word)
	{
		while (!word.from_quotes && word.text.size() > 1 && word.text.back() == '}' && word.meta.back() == kGlobMark && word.text.find('{') == std::string::npos)
		{
			word.text.pop_back();
			word.meta.pop_back();
		}
	}

	/// <summary>Adds one simple command and every program it could run. `position` is that of its first word.</summary>
	inline void AddSegment(CommandView& view, std::vector<Word> segment, int depth, Position position)
	{
		if (segment.size() > kMaxWordsPerSegment) { segment.resize(kMaxWordsPerSegment); view.unresolved = true; }
		if (view.total_words + segment.size() > kMaxTotalWords) { view.unresolved = true; return; }
		view.total_words += segment.size();
		// A brace list turns one word into several, which word-by-word patterns cannot follow.
		if (std::any_of(segment.begin(), segment.end(), [](const Word& word) { return word.brace_list; })) view.unresolved = true;
		view.segments.push_back(std::move(segment));
		const std::size_t index = view.segments.size() - 1;
		const std::vector<Word>& words = view.segments[index];
		std::vector<char> visited(words.size(), 0);
		CollectFrom(index, 0, view, depth, visited, position);
		// PowerShell runs the commands of a script block wherever it stands: ForEach-Object { git push }.
		for (std::size_t k = 1; k < words.size(); ++k)
		{
			if (!OpensBlock(words[k])) continue;
			if (words[k].text == "{") { CollectFrom(index, k + 1, view, depth, visited, Position::Likely); continue; }
			std::vector<Word> block(words.begin() + static_cast<std::ptrdiff_t>(k), words.end());
			DropBlockStart(block.front());
			DropBlockEnd(block.front());
			AddSegment(view, std::move(block), depth, Position::Likely);
			break;
		}
	}

	/// <summary>Whether a substitution only prints the lines of a here-document: cat <<'EOF'.</summary>
	inline bool PrintsText(std::string_view body)
	{
		const std::size_t at = body.find("<<");
		if (at == std::string_view::npos || body.substr(0, std::min(body.find_last_not_of(" \t", at == 0 ? 0 : at - 1) + 1, at)) != "cat") return false;
		const HereDocument document = ReadHereDocument(body, at);
		return document.end != std::string_view::npos && body.find_first_not_of(" \t\r\n", document.end) == std::string_view::npos &&
		       (document.quoted || (body.find('`') == std::string_view::npos && body.find("$(") == std::string_view::npos));
	}

	/// <summary>How POSIX shells, cmd.exe and PowerShell read the message at command[begin, end): Certain when it is one text in
	/// all of them, Likely when one may split it into arguments but none can start a command in it, No when one could. With
	/// `message_only`, further arguments matter only when they are options.</summary>
	inline Message ReadsAsText(std::string_view command, std::size_t begin, std::size_t end, bool message_only)
	{
		constexpr std::string_view separators = ";&|<>(){}\r\n";
		std::string_view word = command.substr(begin, end - begin);
		const bool plain = word.find_first_of(separators) == std::string_view::npos;
		if (plain && word.find_first_of(" \t\v\f\xC2") == std::string_view::npos) return Message::Certain;
		const Message otherwise = plain ? Message::Likely : Message::No;
		// A PowerShell here-string (@' to '@, each on its own line) is one quoted word between two plain characters elsewhere.
		if (word.size() > 5 && word.front() == '@' && word.back() == '@' && (word[2] == '\n' || word[2] == '\r') && word[word.size() - 3] == '\n') word = word.substr(1, word.size() - 2);
		// The quotes before it must open and close in the same places everywhere: none escaped, none in a comment, and
		// cmd.exe has only ".
		const std::string_view before = command.substr(0, begin);
		if (before.find('`') != std::string_view::npos || std::count(before.begin(), before.end(), '"') % 2 != 0) return otherwise;
		char quoted = 0;
		for (std::size_t i = 0; i < before.size(); ++i)
		{
			const char previous = i == 0 ? ' ' : before[i - 1];
			if (before[i] == '#' && quoted == 0 && (Space(previous) || separators.find(previous) != std::string_view::npos)) return otherwise;
			if (before[i] != '"' && before[i] != '\'') continue;
			if (previous == '\\' || previous == '^') return otherwise;
			if (quoted == 0) quoted = before[i];
			else if (quoted == before[i]) quoted = 0;
		}
		const std::size_t open = word.find_first_of("\"'"); // After an option in the same word: --message="text".
		if (open == std::string_view::npos || word.find_first_of(separators) < open || word.size() < open + 2 || word.back() != word[open]) return otherwise;
		const std::string_view text = word.substr(open + 1, word.size() - open - 2);
		// PowerShell takes typographic quotes as quotes too: U+2018 to U+201B as ', and U+201C to U+201F as ".
		const auto typographic = [](std::string_view part, unsigned char first, unsigned char last)
		{
			for (std::size_t i = part.find("\xE2\x80"); i != std::string_view::npos && i + 2 < part.size(); i = part.find("\xE2\x80", i + 2))
				if (static_cast<unsigned char>(part[i + 2]) >= first && static_cast<unsigned char>(part[i + 2]) <= last) return true;
			return false;
		};
		if (typographic(before, 0x98, 0x9F) || (word[open] == '"' ? typographic(text, 0x9C, 0x9F) : typographic(text, 0x98, 0x9B))) return otherwise;
		if (word[open] == '\'')
		{
			// cmd.exe reads ' as text, so it splits the first line at its blanks. It stops at the end of that line.
			if (text.find_first_of("'&|<>") != std::string_view::npos) return otherwise;
			const std::string_view line = text.substr(0, text.find_first_of("\r\n"));
			for (std::size_t blank = line.find_first_of(" \t"); blank != std::string_view::npos; blank = line.find_first_of(" \t", blank + 1))
				if (!message_only || line.substr(blank + 1).starts_with('-')) return Message::Likely;
			return Message::Certain;
		}
		if (text.starts_with("$(") && text.ends_with(')') && PrintsText(text.substr(2, text.size() - 3))) return Message::Certain;
		return text.find('"') == std::string_view::npos && text.find("\\$") == std::string_view::npos ? Message::Certain : otherwise;
	}

	/// <summary>Where a message sits in a command, and whether every shell reads it as one text.</summary>
	struct TextRange
	{
		std::size_t begin = 0;
		std::size_t end = 0;
		bool certain = false;
	};

	/// <summary>The command with quote characters and the cmd.exe escape removed and backslashes read as path
	/// separators. Lexing it as well exposes operators that only POSIX quoting hides (cmd.exe treats ' as text
	/// and has no backslash escape) and Windows paths, so deny and ask rules over-approximate across shells. A placeholder
	/// stands for a message that is one text in every shell, and other `messages` keep their words. `origin` receives, per
	/// character, 0 for plain text, 1 for quoted text and 2 for a message.</summary>
	inline std::string QuoteBlind(std::string_view command, const std::vector<TextRange>& messages, std::vector<char>& origin)
	{
		std::string blind;
		char open = 0;
		bool escaped = false;
		auto message = messages.begin();
		for (std::size_t i = 0; i < command.size(); ++i)
		{
			if (message != messages.end() && i >= message->end) ++message;
			const bool inside = message != messages.end() && i >= message->begin;
			if (inside && message->certain)
			{
				i = message->end - 1;
				blind.push_back('_');
				origin.push_back(1);
				continue;
			}
			char ch = command[i];
			const bool quote = (ch == '\'' || ch == '"') && !escaped;
			if (quote && open == 0) open = ch;
			else if (quote && open == ch) open = 0;
			escaped = ch == '\\' && !escaped && open != '\'';
			if (ch == '\'' || ch == '"' || ch == '^') continue;
			if (ch == '\\') ch = '/';
			else if (ch == '\v' || ch == '\f') ch = ' '; // PowerShell separates words with these.
			else if (command.substr(i, 2) == "\xC2\xA0") { ch = ' '; ++i; } // So does a no-break space.
			else if (inside && std::string_view(";(){}`\r\n").find(ch) != std::string_view::npos) ch = ' ';
			blind.push_back(ch);
			origin.push_back(inside ? 2 : open != 0 ? 1 : 0);
		}
		return blind;
	}

	/// <summary>Adds every simple command and nested body that was read. `messages` receives the message and search words in
	/// which no shell can start a command.</summary>
	inline void AddSegments(Lexed& lexed, CommandView& view, int depth, std::string_view command, std::vector<TextRange>& messages)
	{
		std::vector<std::size_t> added; // Where each simple command went; past the end when the limits left it out.
		for (std::vector<Word>& segment : lexed.segments)
		{
			// PowerShell writes a block without spaces too: try {git push}.
			if (OpensBlock(segment.front())) DropBlockStart(segment.front());
			for (Word& word : segment) DropBlockEnd(word);
			const std::size_t index = view.segments.size();
			AddSegment(view, std::move(segment), depth, Position::Certain);
			added.push_back(view.segments.size() > index ? index : std::string_view::npos);
			if (added.back() == std::string_view::npos) continue;
			for (const Word& word : view.segments[index])
				if (word.message != Message::No)
					if (const Message text = ReadsAsText(command, word.begin, word.end, word.message_only); text != Message::No) messages.push_back({word.begin, word.end, text == Message::Certain && word.message == Message::Certain});
		}
		for (Substitution& nested : lexed.nested)
		{
			// The message of git commit -m "$(cat <<'EOF' ...)" is text, not commands, and known in full.
			std::vector<Word>* words = nested.segment < added.size() && added[nested.segment] != std::string_view::npos ? &view.segments[added[nested.segment]] : nullptr;
			if (words == nullptr || nested.word >= words->size() || (*words)[nested.word].message == Message::No || !PrintsText(nested.body)) AddNested(view, std::move(nested.body), depth);
			else if ((*words)[nested.word].text == "$") (*words)[nested.word].dynamic = false;
		}
	}

	inline void Collect(std::string_view command, CommandView& view, int depth)
	{
		if (command.size() > kMaxCommandBytes) { view.unresolved = true; command = command.substr(0, kMaxCommandBytes); }
		Lexed lexed = Lex(command);
		if (!lexed.ok) view.unresolved = true;
		std::vector<TextRange> messages, unused;
		AddSegments(lexed, view, depth, command, messages);
		std::vector<char> origin;
		if (const std::string blind = QuoteBlind(command, messages, origin); blind != command)
		{
			Lexed extra = Lex(blind);
			if (!extra.ok) view.unresolved = true;
			for (std::vector<Word>& segment : extra.segments)
				for (Word& word : segment)
				{
					const char from = word.end > 0 ? origin[word.end - 1] : '\0';
					word.from_quotes = from != 0;
					if (from == 2) word.message = Message::Likely;
				}
			AddSegments(extra, view, depth, blind, unused);
		}
		std::vector<std::string> nested = std::move(view.nested);
		view.nested.clear();
		for (const std::string& body : nested) Collect(body, view, depth + 1);
	}

	/// <summary>One glob position: a run of any length (star) or one character, each from an allowed set.</summary>
	struct GlobToken
	{
		bool star = false;
		std::bitset<256> set;
	};

	inline void AddChar(std::bitset<256>& set, char ch, bool fold)
	{
		set.set(static_cast<unsigned char>(ch));
		if (fold && ch >= 'a' && ch <= 'z') set.set(static_cast<unsigned char>(ch - 'a' + 'A'));
		if (fold && ch >= 'A' && ch <= 'Z') set.set(static_cast<unsigned char>(ch - 'A' + 'a'));
	}

	/// <summary>Parses "[...]" starting at text[at]; returns the index after ']' or npos when not a class.</summary>
	inline std::size_t ParseClass(std::string_view text, std::size_t at, std::bitset<256>& set, bool fold)
	{
		const std::size_t close = text.find(']', at + 2);
		if (close == std::string_view::npos) return std::string_view::npos;
		std::size_t q = at + 1;
		const bool negate = text[q] == '!' || text[q] == '^';
		if (negate) ++q;
		std::bitset<256> chosen;
		for (; q < close; ++q)
		{
			if (q + 2 < close && text[q + 1] == '-')
			{
				for (int c = static_cast<unsigned char>(text[q]); c <= static_cast<unsigned char>(text[q + 2]); ++c) AddChar(chosen, static_cast<char>(c), fold);
				q += 2;
			}
			else AddChar(chosen, text[q], fold);
		}
		set = negate ? ~chosen : chosen;
		return close + 1;
	}

	/// <summary>A rule pattern word as glob tokens: '*' spans anything, including '/'.</summary>
	inline std::vector<GlobToken> PatternTokens(std::string_view pattern)
	{
		std::vector<GlobToken> tokens;
		for (std::size_t i = 0; i < pattern.size();)
		{
			GlobToken token;
			if (pattern[i] == '*') { token.star = true; token.set.set(); ++i; }
			else if (pattern[i] == '?') { token.set.set(); ++i; }
			else if (pattern[i] == '[')
			{
				const std::size_t next = ParseClass(pattern, i, token.set, true);
				if (next == std::string_view::npos) { AddChar(token.set, '[', true); ++i; }
				else i = next;
			}
			else { AddChar(token.set, pattern[i] == '\\' ? '/' : pattern[i], true); ++i; }
			tokens.push_back(token);
		}
		return tokens;
	}

	/// <summary>A command word the shell would expand, as glob tokens: unquoted '*' and '?' stop at '/', and a
	/// brace list, a variable or a substitution may become anything. Dot files are not excluded, because
	/// options such as bash's dotglob let '*' match them.</summary>
	inline std::vector<GlobToken> ExpansionTokens(const Word& word)
	{
		std::vector<GlobToken> tokens;
		std::bitset<256> no_slash;
		no_slash.set();
		no_slash.reset(static_cast<unsigned char>('/'));
		const std::string& text = word.text;
		for (std::size_t i = 0; i < text.size();)
		{
			const unsigned char meta = i < word.meta.size() ? word.meta[i] : 0;
			GlobToken token;
			if (meta == kDynamicMark)
			{
				token.star = true;
				token.set.set();
				while (i < text.size() && word.meta[i] == kDynamicMark) ++i;
			}
			else if (meta == kGlobMark && text[i] == '*') { token.star = true; token.set = no_slash; ++i; }
			else if (meta == kGlobMark && text[i] == '?') { token.set = no_slash; ++i; }
			else if (meta == kGlobMark && text[i] == '{' && word.brace_list)
			{
				token.star = true;
				token.set.set();
				int depth = 0;
				for (; i < text.size(); ++i)
				{
					if (word.meta[i] == kGlobMark && text[i] == '{') ++depth;
					else if (word.meta[i] == kGlobMark && text[i] == '}' && --depth == 0) { ++i; break; }
				}
			}
			else if (meta == kGlobMark && text[i] == '[')
			{
				const std::size_t next = ParseClass(text, i, token.set, true);
				if (next == std::string::npos) { AddChar(token.set, '[', true); ++i; }
				else i = next;
			}
			else { AddChar(token.set, text[i] == '\\' ? '/' : text[i], true); ++i; }
			tokens.push_back(token);
		}
		return tokens;
	}

	/// <summary>Whether two globs can match a common string (both sides case-folded).</summary>
	inline bool GlobsIntersect(const std::vector<GlobToken>& a, const std::vector<GlobToken>& b)
	{
		const std::size_t width = b.size() + 1;
		std::vector<char> reach((a.size() + 1) * width, 0);
		reach[0] = 1;
		// reach[i][j]: some string takes a's first i tokens and b's first j tokens to the same point.
		for (std::size_t i = 0; i <= a.size(); ++i)
			for (std::size_t j = 0; j <= b.size(); ++j)
			{
				if (!reach[i * width + j]) continue;
				const bool a_star = i < a.size() && a[i].star;
				const bool b_star = j < b.size() && b[j].star;
				if (a_star) reach[(i + 1) * width + j] = 1; // a's run ends here.
				if (b_star) reach[i * width + j + 1] = 1;
				// Consume one shared character: a run stays open, a single position advances.
				if (i < a.size() && j < b.size() && (a[i].set & b[j].set).any())
					reach[(a_star ? i : i + 1) * width + (b_star ? j : j + 1)] = 1;
			}
		return reach[a.size() * width + b.size()] != 0;
	}

	/// <summary>How surely a pattern word matches a command word: a literal word matches definitely or not at
	/// all; a word the shell expands (glob, brace list, variable, substitution) only possibly, when what it could
	/// become overlaps the pattern. A possible match holds the request for the user; only a definite one denies.</summary>
	enum Certainty : char
	{
		kNoMatch = 0,
		kPossibleMatch = 1,
		kDefiniteMatch = 2,
	};

	/// <summary>Whether a pattern word describes files: it holds a separator or names an extension, as in *.ssh/* or *.env.</summary>
	inline bool FilePattern(std::string_view part) { return part.find_first_of("/\\") != std::string_view::npos || part.starts_with("*."); }

	/// <summary>Whether a pattern word covers everything in a folder it names, as in *.ssh/*.</summary>
	inline bool FolderPattern(std::string_view part)
	{
		return part.size() > 2 && part.ends_with("/*") && std::string_view("*?]/").find(part[part.size() - 3]) == std::string_view::npos;
	}

	/// <summary>Compares one rule pattern word with one command word. `any_program` is a pattern that starts with `**`.</summary>
	inline Certainty WordMatches(const Word& part, const Word& word, bool program_position, bool deny_side, bool any_program = false)
	{
		if (!deny_side) return GlobMatch(part.text, word.text) ? kDefiniteMatch : kNoMatch;
		// A file pattern for any program is about the files a command names, not about the text of a message or a search. Text
		// that is only known at run time could come from such a file, and text that may not be text waits for the user.
		const bool file = any_program && FilePattern(part.text);
		if (file && word.message == Message::Certain && !word.dynamic) return kNoMatch;
		const Certainty match = word.message == Message::Likely && (file || word.from_quotes) ? kPossibleMatch : kDefiniteMatch;
		// Program words that expand are already unresolved; compare them as written.
		if (program_position && part.text.find_first_of("/\\") == std::string::npos)
			return GlobMatch(ProgramName(part.text), ProgramName(word.text), true) ? match : kNoMatch;
		if (word.literal && !word.dynamic)
		{
			std::string normalized = word.text;
			std::replace(normalized.begin(), normalized.end(), '\\', '/');
			if (GlobMatch(part.text, normalized, true)) return match;
			// The folder itself (cp -r ~/.ssh .) might be read with everything in it, or only listed.
			return FolderPattern(part.text) && GlobMatch(part.text, normalized + "/", true) ? kPossibleMatch : kNoMatch;
		}
		if (word.text.size() > kMaxGlobWordBytes || part.text.size() > kMaxGlobWordBytes) return kPossibleMatch; // Too large to compare.
		const std::vector<GlobToken> pattern = PatternTokens(part.text);
		std::vector<GlobToken> expansion = ExpansionTokens(word);
		if (GlobsIntersect(pattern, expansion)) return kPossibleMatch;
		if (!FolderPattern(part.text)) return kNoMatch;
		expansion.emplace_back();
		AddChar(expansion.back().set, '/', false);
		return GlobsIntersect(pattern, expansion) ? kPossibleMatch : kNoMatch;
	}

	inline bool IsSpan(const Word& part) { return part.text == "**" && !part.quoted; }

	/// <summary>How surely the pattern matches the start of words[start..). Linear in pattern x words: `**` spans
	/// any number of words through a running maximum instead of backtracking; a path's certainty is the weakest
	/// word comparison along it.</summary>
	inline Certainty MatchFrom(const std::vector<Word>& pattern, const std::vector<Word>& words, std::size_t start, bool deny_side,
	    const std::vector<char>* argument_table = nullptr)
	{
		const std::size_t count = words.size() - std::min(start, words.size());
		std::vector<char> current(count + 1, 0), next(count + 1, 0);
		current[0] = kDefiniteMatch;
		for (std::size_t p = 0; p < pattern.size(); ++p)
		{
			std::fill(next.begin(), next.end(), 0);
			if (IsSpan(pattern[p]))
			{
				char running = 0;
				for (std::size_t w = 0; w <= count; ++w) next[w] = running = std::max(running, current[w]);
			}
			else
			{
				for (std::size_t w = 0; w < count; ++w)
				{
					if (!current[w]) continue;
					const char matched = argument_table != nullptr && w > 0
					    ? (*argument_table)[p * words.size() + start + w]
					    : static_cast<char>(WordMatches(pattern[p], words[start + w], w == 0, deny_side, IsSpan(pattern.front())));
					if (matched) next[w + 1] = std::max(next[w + 1], std::min(current[w], matched));
				}
			}
			std::swap(current, next);
			if (std::none_of(current.begin(), current.end(), [](char value) { return value != 0; })) return kNoMatch;
		}
		return static_cast<Certainty>(*std::max_element(current.begin(), current.end()));
	}

	inline std::vector<Word> PatternWords(std::string_view pattern)
	{
		Lexed lexed = LexPattern(pattern);
		std::vector<Word> words;
		for (std::vector<Word>& segment : lexed.segments)
			for (Word& word : segment) words.push_back(std::move(word));
		return words;
	}

	/// <summary>A ready-made set of Git or SVN commands, written as one word in a pattern (`@git-read`).</summary>
	enum class CommandGroup
	{
		GitRead,
		GitWrite,
		SvnRead,
		SvnWrite,
	};

	struct CommandGroupName
	{
		CommandGroup group;
		std::string_view token;
		std::string_view label;
	};

	inline constexpr CommandGroupName kCommandGroups[] = {
	    {CommandGroup::GitRead, "@git-read", "Git read commands"},
	    {CommandGroup::GitWrite, "@git-write", "Git write commands"},
	    {CommandGroup::SvnRead, "@svn-read", "SVN read commands"},
	    {CommandGroup::SvnWrite, "@svn-write", "SVN write commands"}};

	inline const CommandGroupName* FindCommandGroup(std::string_view token)
	{
		for (const CommandGroupName& entry : kCommandGroups)
			if (entry.token == token) return &entry;
		return nullptr;
	}

	/// <summary>The group a whole pattern names, or null for an ordinary pattern.</summary>
	inline const CommandGroupName* PatternGroup(const std::vector<Word>& pattern)
	{
		return pattern.size() == 1 && !pattern.front().quoted ? FindCommandGroup(pattern.front().text) : nullptr;
	}

	/// <summary>Whether an option word is one of the long `names`, also shortened (Git accepts `--out` for `--output`)
	/// or with a value after `=`.</summary>
	inline bool LongOptionIn(std::string_view word, std::initializer_list<std::string_view> names)
	{
		if (word.size() < 3 || !word.starts_with("--")) return false;
		word = word.substr(0, word.find('='));
		return std::any_of(names.begin(), names.end(), [&](std::string_view name) { return name.starts_with(word); });
	}

	/// <summary>Whether a short option word (-nO) holds one of the letters.</summary>
	inline bool ShortOptionIn(std::string_view word, std::string_view letters)
	{
		return IsOption(word) && word[1] != '-' && word.find_first_of(letters, 1) != std::string_view::npos;
	}

	/// <summary>Git commands that only read in every form, apart from the options GitOnlyReads refuses.</summary>
	inline bool GitReadSubcommand(std::string_view name)
	{
		return OneOf(name, {"status", "log", "show", "diff", "blame", "annotate", "shortlog", "describe", "ls-files", "ls-tree", "ls-remote", "rev-parse",
		    "rev-list", "cat-file", "grep", "merge-base", "name-rev", "for-each-ref", "show-ref", "show-branch", "count-objects", "whatchanged", "cherry",
		    "range-diff", "diff-tree", "diff-index", "diff-files", "check-ignore", "check-attr", "check-mailmap", "check-ref-format", "verify-commit",
		    "verify-tag", "verify-pack", "version", "help", "var"});
	}

	/// <summary>Git commands that change the repository, the working copy or a remote. AllowGroupMatches leaves out
	/// their options that start another program.</summary>
	inline bool GitWriteSubcommand(std::string_view name)
	{
		return OneOf(name, {"add", "am", "apply", "archive", "branch", "bundle", "checkout", "cherry-pick", "clean", "clone", "commit", "fetch",
		    "format-patch", "gc", "init", "merge", "mv", "notes", "prune", "pull", "push", "rebase", "reflog", "remote", "reset", "restore", "revert", "rm",
		    "sparse-checkout", "stage", "stash", "submodule", "switch", "symbolic-ref", "tag", "update-index", "update-ref", "worktree"});
	}

	inline bool SvnReadSubcommand(std::string_view name)
	{
		return OneOf(name, {"status", "stat", "st", "info", "log", "list", "ls", "cat", "blame", "praise", "annotate", "ann", "diff", "di", "propget",
		    "pget", "pg", "proplist", "plist", "pl", "mergeinfo", "help", "h", "?"});
	}

	inline bool SvnWriteSubcommand(std::string_view name)
	{
		return OneOf(name, {"add", "changelist", "cl", "checkout", "co", "cleanup", "commit", "ci", "copy", "cp", "delete", "del", "remove", "rm", "export",
		    "import", "lock", "merge", "mkdir", "move", "mv", "rename", "ren", "patch", "propdel", "pdel", "pd", "propedit", "pedit", "pe", "propset", "pset",
		    "ps", "relocate", "resolve", "resolved", "revert", "switch", "sw", "unlock", "update", "up", "upgrade"});
	}

	/// <summary>SVN options that start another program or load another configuration.</summary>
	inline bool SvnRunsProgram(std::string_view word)
	{
		return LongOptionIn(word, {"--diff-cmd", "--diff3-cmd", "--editor-cmd", "--config-option", "--config-dir"});
	}

	/// <summary>Whether every word after `from` that starts with '-' is a listed option. A listed `valued` option takes the next word when it
	/// carries no `=`, whatever that word looks like. Other words are counted as operands, and the words read as options go to `options`.
	/// Used for the Git commands that list without arguments and change something with them; `-n` and `-n5` ask `git tag` for message lines.</summary>
	inline bool OnlyOptions(const std::vector<Word>& words, std::size_t from, std::initializer_list<std::string_view> flags,
	    std::initializer_list<std::string_view> valued, std::size_t& operands, std::vector<std::string_view>* options = nullptr)
	{
		operands = 0;
		for (std::size_t i = from; i < words.size(); ++i)
		{
			const std::string_view text = words[i].text;
			if (!IsOption(text)) { ++operands; continue; }
			if (options != nullptr) options->push_back(text);
			const std::string_view name = text.substr(0, text.find('='));
			// Short options can be joined (-av); each letter must be a listed option of its own.
			if (text[1] != '-' && std::all_of(text.begin() + 1, text.end(), [&](char letter) { return OneOf(std::string("-") + letter, flags); })) continue;
			if (OneOf(name, valued)) { if (name.size() == text.size()) ++i; }
			else if (!OneOf(name, flags) && !(name.starts_with("-n") && name.find_first_not_of("0123456789", 2) == std::string_view::npos)) return false;
		}
		return true;
	}

	/// <summary>Whether a Git command, as written, can only read. Commands with both forms, such as `git branch`, count only in the
	/// form that lists.</summary>
	inline bool GitOnlyReads(const std::vector<Word>& words, const VcsCommand& vcs)
	{
		const std::string_view command = vcs.subcommand;
		const std::size_t from = vcs.at + 1;
		const auto any_option = [&](auto&& matches)
		{
			// "--" ends nothing here: Git takes it as the value of an option such as `grep -e --` and reads options after it.
			for (std::size_t i = from; i < words.size(); ++i)
				if (matches(std::string_view(words[i].text))) return true;
			return false;
		};
		// --output writes a file, and grep can hand its results to a program.
		if (any_option([](std::string_view word) { return LongOptionIn(word, {"--output"}); })) return false;
		if (command == "grep") return !any_option([](std::string_view word) { return ShortOptionIn(word, "O") || LongOptionIn(word, {"--open-files-in-pager"}); });
		if (command == "ls-remote") return !any_option([](std::string_view word) { return LongOptionIn(word, {"--upload-pack", "--exec"}); });
		if (GitReadSubcommand(command)) return true;
		const std::string first = from < words.size() ? words[from].text : std::string{};
		std::size_t operands = 0;
		if (command == "branch" || command == "tag")
		{
			if (command == "tag" && (first == "-v" || first == "--verify")) return true;
			std::vector<std::string_view> options;
			const bool known = OnlyOptions(words, from, {"-a", "--all", "-r", "--remotes", "-v", "-vv", "--verbose", "-l", "--list", "-i", "--ignore-case",
			    "--show-current", "--abbrev", "--no-abbrev", "--color", "--no-color", "--column", "--no-column", "--omit-empty"},
			    {"--contains", "--no-contains", "--merged", "--no-merged", "--points-at", "--sort", "--format"}, operands, &options);
			// With an operand these create something, unless an option makes it a pattern to list. An option's value, as in
			// `--format -l`, is not such an option.
			return known && (operands == 0 || std::any_of(options.begin(), options.end(), [](std::string_view word) { return ShortOptionIn(word, "l") || word == "--list" || word.starts_with("-n") ||
			    LongOptionIn(word, {"--contains", "--no-contains", "--merged", "--no-merged", "--points-at"}); }));
		}
		if (command == "remote") return OneOf(first, {"show", "get-url"}) || (OnlyOptions(words, from, {"-v", "--verbose"}, {}, operands) && operands == 0);
		if (command == "stash") return OneOf(first, {"list", "show"});
		if (command == "worktree" || command == "sparse-checkout") return first == "list";
		if (command == "submodule") return OneOf(first, {"", "status", "summary"});
		if (command == "reflog") return OneOf(first, {"", "show", "list", "exists"});
		if (command == "notes") return OneOf(first, {"", "list", "show"});
		if (command == "bundle") return OneOf(first, {"verify", "list-heads"});
		if (command == "symbolic-ref") return OnlyOptions(words, from, {"--short", "-q", "--quiet", "--recurse", "--no-recurse"}, {}, operands) && operands == 1;
		if (command == "config")
		{
			// The query comes first or right after the options that say which file to read.
			std::size_t at = from;
			while (at < words.size() && OneOf(words[at].text, {"--global", "--system", "--local", "--worktree", "--show-origin", "--show-scope", "--name-only", "-z", "--null", "--includes"})) ++at;
			if (at == words.size()) return false;
			const std::string_view query = words[at].text;
			return OneOf(query, {"--get", "--get-all", "--get-regexp", "--get-urlmatch", "--list", "-l", "get", "list"}) ||
			       (at + 1 == words.size() && !IsOption(query) && query.find('.') != std::string_view::npos);
		}
		return false;
	}

	inline bool SvnOnlyReads(const std::vector<Word>& words, const VcsCommand& vcs, std::size_t start)
	{
		return SvnReadSubcommand(vcs.subcommand) && std::none_of(words.begin() + static_cast<std::ptrdiff_t>(start + 1), words.end(), [](const Word& word) { return SvnRunsProgram(word.text); });
	}

	/// <summary>How surely the program at words[start] is in the group, for a deny list or a Settings switch. Reads cover every form of a
	/// reading command, and writes cover every form that is not known to only read. Anything the shell decides, or a command that can
	/// be an alias, is a possible match.</summary>
	inline Certainty DenyGroupAt(CommandGroup group, const std::vector<Word>& words, std::size_t start)
	{
		const bool git = group == CommandGroup::GitRead || group == CommandGroup::GitWrite;
		const bool read = group == CommandGroup::GitRead || group == CommandGroup::SvnRead;
		const std::string name = ProgramName(words[start].text);
		if (!git && OneOf(name, {"svnversion", "svnlook"})) return read ? kDefiniteMatch : kNoMatch;
		if (!git && OneOf(name, {"svnmucc", "svnsync", "svnadmin", "svndumpfilter"})) return read ? kNoMatch : kDefiniteMatch;
		if (!git && name == "svnrdump")
		{
			const bool load = std::any_of(words.begin() + static_cast<std::ptrdiff_t>(start + 1), words.end(), [](const Word& word) { return word.text == "load"; });
			return load != read ? kDefiniteMatch : kNoMatch;
		}
		const VcsCommand vcs = ReadVcsCommand(words, start);
		if (vcs.program != (git ? VcsProgram::Git : VcsProgram::Svn)) return kNoMatch;
		// xargs and parallel add words that are not visible here.
		const bool fed = std::any_of(words.begin(), words.begin() + static_cast<std::ptrdiff_t>(start), [](const Word& word) { return OneOf(ProgramName(word.text), {"xargs", "parallel"}); });
		if (vcs.subcommand.empty()) return fed ? kPossibleMatch : kNoMatch;
		if (vcs.expanded) return kPossibleMatch;
		// Git runs its own commands only in lower case; `git STATUS` starts an alias, which may do anything.
		if (git && vcs.at != start && words[vcs.at].text != vcs.subcommand) return kPossibleMatch;
		const std::string_view command = vcs.subcommand;
		const bool only_reads = git ? GitOnlyReads(words, vcs) : SvnOnlyReads(words, vcs, start);
		const bool reads = git ? GitReadSubcommand(command) : SvnReadSubcommand(command);
		const bool known = reads || (git ? GitWriteSubcommand(command) || LocalGitSubcommand(command) || OneOf(command, {"send-pack", "http-push", "svn", "p4", "subtree", "lfs"})
		                                 : SvnWriteSubcommand(command) || command == "auth");
		if (read) return only_reads || reads ? kDefiniteMatch : known ? kNoMatch : kPossibleMatch;
		// An SVN read with another program or configuration may do anything; every other form that is not a plain read writes.
		if (!only_reads) return known && (git || !reads) ? kDefiniteMatch : kPossibleMatch;
		if (fed) return kPossibleMatch;
		bool options = true;
		for (std::size_t i = start + 1; i < words.size(); ++i)
		{
			const Word& word = words[i];
			// Git's own -c, --config-env and --exec-path can name a program that a read then starts.
			if (git && i < vcs.at && (word.text == "-c" || LongOptionIn(word.text, {"--config-env", "--exec-path"}))) return kPossibleMatch;
			// After an option, "--" can be that option's value instead of the end of the options.
			if (word.text == "--" && !IsOption(words[i - 1].text)) options = false;
			// A word the shell expands could become an option that writes; a variable can also split into further words.
			if (options && (word.dynamic || !word.literal) && !word.text.empty() && (word.dynamic || word.text.front() == '-' || (!word.meta.empty() && word.meta.front() != 0))) return kPossibleMatch;
		}
		return kNoMatch;
	}

	/// <summary>Whether one plain literal command is surely in the group, for an allow list or an allow rule. Options that start another
	/// program, or point Git or SVN at another configuration, are never included.</summary>
	inline bool AllowGroupMatches(CommandGroup group, const std::vector<Word>& words)
	{
		const bool git = group == CommandGroup::GitRead || group == CommandGroup::GitWrite;
		const std::string_view program = words.front().text;
		if (git ? !OneOf(program, {"git", "git.exe"}) : !OneOf(program, {"svn", "svn.exe"})) return false;
		std::size_t at = 1;
		while (git && at < words.size() && IsOption(words[at].text))
		{
			const std::string_view option = words[at].text;
			if (option == "-C" && at + 1 < words.size()) at += 2;
			else if (OneOf(option, {"--no-pager", "-P", "--no-optional-locks", "--literal-pathspecs"})) ++at;
			else return false;
		}
		const VcsCommand vcs = ReadVcsCommand(words, 0);
		// Both readings must agree on the subcommand, written the way the program spells it.
		if (at >= words.size() || vcs.at != at || vcs.subcommand != words[at].text) return false;
		if (!git)
		{
			if (group == CommandGroup::SvnRead) return SvnOnlyReads(words, vcs, 0);
			return SvnWriteSubcommand(vcs.subcommand) && std::none_of(words.begin() + 1, words.end(), [](const Word& word) { return SvnRunsProgram(word.text); });
		}
		if (group == CommandGroup::GitRead) return GitOnlyReads(words, vcs);
		if (!GitWriteSubcommand(vcs.subcommand) || GitOnlyReads(words, vcs)) return false;
		const std::string_view command = vcs.subcommand;
		for (std::size_t i = at + 1; i < words.size(); ++i) // Past "--" too: it can be the value of the option before it.
		{
			const std::string_view word = words[i].text;
			if (LongOptionIn(word, {"--exec", "--upload-pack", "--receive-pack"})) return false;
			if (command == "rebase" && ShortOptionIn(word, "x")) return false;
			if (command == "clone" && (ShortOptionIn(word, "cu") || LongOptionIn(word, {"--config", "--template"}))) return false;
			if (command == "init" && LongOptionIn(word, {"--template"})) return false;
			if (command == "submodule" && word == "foreach") return false;
		}
		return true;
	}

	/// <summary>Deny/ask side: how surely any program invocation anywhere in the command, including wrapped,
	/// chained, substituted and shell -c commands, starts with the pattern. Argument comparisons are computed
	/// once per segment and shared by every invocation inside it.</summary>
	inline Certainty DenyPatternMatches(const std::vector<Word>& pattern, const CommandView& view)
	{
		if (pattern.empty()) return kDefiniteMatch;
		Certainty best = kNoMatch;
		if (const CommandGroupName* group = PatternGroup(pattern); group != nullptr)
		{
			for (const Invocation& invocation : view.invocations)
			{
				best = std::max(best, DenyGroupAt(group->group, view.segments[invocation.segment], invocation.start));
				if (best == kDefiniteMatch) break;
			}
			return best;
		}
		std::vector<std::vector<char>> tables(view.segments.size());
		for (const Invocation& invocation : view.invocations)
		{
			const std::vector<Word>& words = view.segments[invocation.segment];
			std::vector<char>& table = tables[invocation.segment];
			if (table.empty())
			{
				table.assign(pattern.size() * words.size(), 0);
				for (std::size_t p = 0; p < pattern.size(); ++p)
					if (!IsSpan(pattern[p]))
						for (std::size_t w = 0; w < words.size(); ++w) table[p * words.size() + w] = static_cast<char>(WordMatches(pattern[p], words[w], false, true, IsSpan(pattern.front())));
			}
			best = std::max(best, MatchFrom(pattern, words, invocation.start, true, &table));
			if (best == kDefiniteMatch) break;
		}
		return best;
	}


	/// <summary>Whether the program starting at words[start] commits permanently to a remote: git push and the
	/// Git commands that push (send-pack, svn dcommit, p4 submit, subtree and lfs push, git-* programs, hub,
	/// possible config aliases), gh pr merge, pr close --delete-branch, repo sync, repo create --push, release
	/// create/delete and mutating gh api calls, and SVN commits, imports, URL operations, revision and URL
	/// property changes, svnmucc, svnrdump load and svnsync. Words the shell expands make it a possible match,
	/// and so does a subcommand UAM does not recognise.</summary>
	inline Certainty RemoteCommitAt(const std::vector<Word>& words, std::size_t start)
	{
		const std::string name = ProgramName(words[start].text);
		const VcsCommand vcs = ReadVcsCommand(words, start);
		const std::vector<std::size_t>& operands = vcs.operands;
		const auto expanded = [](const Word& word) { return word.dynamic || !word.literal; };
		const auto any_word = [&](std::string_view text) { return std::any_of(words.begin() + static_cast<std::ptrdiff_t>(start + 1), words.end(), [&](const Word& word) { const std::string lower = LowerText(word.text); return lower == text || (lower.starts_with(text) && lower[text.size()] == '='); }); };
		const auto remote_target = [](const Word& word) { return word.text.find("://") != std::string::npos || word.text.starts_with("^/"); };
		if (vcs.program != VcsProgram::None)
		{
			// Arguments appended by xargs or parallel are invisible here.
			if (vcs.subcommand.empty())
				return std::any_of(words.begin(), words.begin() + static_cast<std::ptrdiff_t>(start), [](const Word& word) { return OneOf(ProgramName(word.text), {"xargs", "parallel"}); }) ? kPossibleMatch : kNoMatch;
			if (vcs.expanded) return kPossibleMatch;
		}
		// hub merges with `hub pr merge`; everything else it does is git's.
		if (name == "hub" && vcs.subcommand == "pr" && any_word("merge")) return kDefiniteMatch;
		if (vcs.program == VcsProgram::Git)
		{
			// The subcommand's own command word can follow its options: `git subtree --prefix lib push`.
			const auto next = [&](std::initializer_list<std::string_view> verbs) -> Certainty
			{
				Certainty result = kNoMatch;
				for (const CommandWord& word : CommandWords(words, vcs.at + 1))
				{
					if (OneOf(LowerText(words[word.at].text), verbs)) return kDefiniteMatch;
					if (expanded(words[word.at])) result = kPossibleMatch;
				}
				return result;
			};
			const std::string_view command = vcs.subcommand;
			if (OneOf(command, {"push", "send-pack", "http-push"})) return kDefiniteMatch;
			if (command == "svn") return next({"dcommit", "commit-diff", "set-tree", "branch", "tag"});
			if (command == "p4") return next({"submit"});
			if (OneOf(command, {"subtree", "lfs"})) return next({"push"});
			if (command == "annex") return next({"sync", "copy", "move", "export"}) == kNoMatch ? kNoMatch : kPossibleMatch;
			return LocalGitSubcommand(command) ? kNoMatch : kPossibleMatch;
		}
		if (vcs.program == VcsProgram::GitHub)
		{
			if (!operands.empty() && expanded(words[operands.front()])) return kPossibleMatch;
			// gh skips a flag it does not know together with its value while finding the command, so a value can
			// sit before the command words: look for them in order anywhere among the operands.
			std::vector<std::size_t> named{vcs.at};
			named.insert(named.end(), operands.begin(), operands.end());
			const auto then = [&](std::string_view first, std::initializer_list<std::string_view> second)
			{
				for (std::size_t a = 0; a < named.size(); ++a)
					if (LowerText(words[named[a]].text) == first)
						for (std::size_t b = a + 1; b < named.size(); ++b)
							if (OneOf(LowerText(words[named[b]].text), second)) return true;
				return false;
			};
			if (then("pr", {"merge"}) || then("release", {"create", "new", "delete"}) || then("repo", {"sync"})) return kDefiniteMatch;
			// -d is --delete-branch; it can also end up in one word with the comment (-dc text).
			if (then("pr", {"close"}) && (any_word("--delete-branch") || std::any_of(words.begin() + static_cast<std::ptrdiff_t>(start + 1), words.end(), [](const Word& word) { return word.text.starts_with("-d"); }))) return kDefiniteMatch;
			if (then("repo", {"create", "new"}) && any_word("--push")) return kDefiniteMatch;
			// A command gh does not ship may be an alias or an extension.
			if (!OneOf(vcs.subcommand, {"alias", "api", "attestation", "auth", "browse", "cache", "co", "codespace", "completion", "config", "gist", "gpg-key", "help",
			        "issue", "label", "org", "pr", "project", "release", "repo", "ruleset", "run", "search", "secret", "ssh-key", "status", "variable",
			        "workflow", "version"}))
				return kPossibleMatch;
			if (vcs.subcommand != "api") return kNoMatch;
			// gh api is a GET unless a method says otherwise, or fields or an input body make it a POST.
			Certainty result = kNoMatch;
			bool explicit_get = false, body = false, mutating_method = false;
			for (std::size_t i = start + 1; i < words.size(); ++i)
			{
				if (const std::optional<OptionValue> method = ValueOf(words, i, 'X', "i", {"--method"}))
				{
					if (expanded(words[method->word])) result = kPossibleMatch;
					std::string value = LowerText(words[method->word].text.substr(method->offset));
					if (value.starts_with('=')) value.erase(0, 1);
					if (value == "get") explicit_get = true;
					else mutating_method = true;
				}
				body = body || ValueOf(words, i, 'f', "i", {"--field", "--raw-field", "--input"}) || ValueOf(words, i, 'F', "i", {});
			}
			if (mutating_method || (body && !explicit_get)) return kDefiniteMatch;
			return result;
		}
		if (name == "svnmucc") return Operands(words, start + 1, {"-m", "--message", "-F", "--file", "-U", "--root-url", "-r", "--revision", "-u", "--username", "-p", "--password", "--config-dir", "--config-option", "-X", "--extra-args"}).empty() ? kNoMatch : kDefiniteMatch;
		if (name == "svnrdump") return any_word("load") ? kDefiniteMatch : kNoMatch;
		if (name == "svnsync") return any_word("init") || any_word("initialize") || any_word("sync") || any_word("synchronize") || any_word("copy-revprops") ? kDefiniteMatch : kNoMatch;
		if (vcs.program == VcsProgram::Svn)
		{
			const std::string_view command = vcs.subcommand;
			if (OneOf(command, {"commit", "ci", "import"})) return kDefiniteMatch;
			const auto targets = [&](std::size_t from) -> Certainty
			{
				Certainty result = kNoMatch;
				for (std::size_t k = from; k < operands.size(); ++k)
				{
					const Word& operand = words[operands[k]];
					if (remote_target(operand)) return kDefiniteMatch;
					if (expanded(operand)) result = kPossibleMatch;
				}
				return result;
			};
			// Copy and move commit only when the destination (the last operand) is in the repository.
			if (OneOf(command, {"copy", "cp", "move", "mv", "rename", "ren"})) return operands.empty() ? kNoMatch : targets(operands.size() - 1);
			if (OneOf(command, {"mkdir", "delete", "del", "remove", "rm", "lock", "unlock"}))
				return OneOf(command, {"lock", "unlock"}) ? kNoMatch : targets(0);
			if (OneOf(command, {"propset", "pset", "ps", "propdel", "pdel", "pd", "propedit", "pedit", "pe"}))
				return any_word("--revprop") ? kDefiniteMatch : targets(0);
			// A subcommand svn does not ship (or an option value UAM cannot place) cannot be ruled out.
			return OneOf(command, {"add", "auth", "blame", "praise", "annotate", "ann", "cat", "changelist", "cl", "checkout", "co", "cleanup", "diff", "di",
			           "export", "help", "h", "?", "info", "list", "ls", "log", "merge", "mergeinfo", "patch", "propget", "pget", "pg", "proplist", "plist", "pl",
			           "relocate", "resolve", "resolved", "revert", "status", "stat", "st", "switch", "sw", "update", "up", "upgrade"}) ? kNoMatch : kPossibleMatch;
		}
		return kNoMatch;
	}

	inline Certainty RemoteCommitMatches(const CommandView& view)
	{
		Certainty best = kNoMatch;
		for (const Invocation& invocation : view.invocations)
		{
			best = std::max(best, RemoteCommitAt(view.segments[invocation.segment], invocation.start));
			if (best == kDefiniteMatch) break;
		}
		return best;
	}

	/// <summary>Allow side: the command must be one plain simple command with no operators, redirection,
	/// substitution, expansion, glob or unclosed quote; the pattern must match from its very first word (no
	/// leading assignments or wrappers) and the program must be a bare name. Anything else falls through to
	/// the normal flow.</summary>
	inline bool AllowPatternMatches(const std::vector<Word>& pattern, std::string_view command)
	{
		if (pattern.empty() || command.empty() || command.size() > kMaxCommandBytes) return false;
		// Providers may run commands through cmd.exe or PowerShell, where single quotes, '#' and backslashes do not
		// hide operators and vertical tabs, form feeds and no-break spaces separate words. An allowed command
		// therefore contains none of them, quoted or not.
		if (command.find_first_of(";&|<>()$`%!\n\r\v\f") != std::string_view::npos || command.find("\xC2\xA0") != std::string_view::npos) return false;
		const Lexed lexed = Lex(command);
		if (!lexed.ok || lexed.compound || lexed.dynamic || lexed.segments.size() != 1) return false;
		const std::vector<Word>& words = lexed.segments.front();
		if (words.empty() || words.size() > kMaxWordsPerSegment || Assignment(words.front()) || words.front().text.find_first_of("/\\") != std::string::npos) return false;
		// Every word must be literal and static, so no expansion (including a home-directory '~') can change what the
		// matched words say.
		if (std::any_of(words.begin(), words.end(), [](const Word& word) { return word.dynamic || !word.literal || word.text.starts_with('~'); })) return false;
		if (const CommandGroupName* group = PatternGroup(pattern); group != nullptr) return AllowGroupMatches(group->group, words);
		// The first word compares exactly (a case-sensitive bare name) on the allow side.
		return MatchFrom(pattern, words, 0, false) == kDefiniteMatch;
	}

	inline bool SamePathOrInside(std::string_view base, std::string_view path)
	{
		const auto normalize = [](std::string_view value)
		{
			std::string out;
			for (char ch : value)
			{
				char c = ch == '\\' ? '/' : ch;
#if defined(_WIN32) || defined(__APPLE__)
				c = Lower(c);
#endif
				if (c == '/' && !out.empty() && out.back() == '/') continue;
				out.push_back(c);
			}
			while (out.size() > 1 && out.back() == '/') out.pop_back();
			return out;
		};
		const std::string b = normalize(base);
		const std::string p = normalize(path);
		if (b.empty() || p.empty()) return false;
		if (p == b) return true;
		return p.size() > b.size() && p.compare(0, b.size(), b) == 0 && (b.back() == '/' || p[b.size()] == '/');
	}

	inline bool ScopeMatches(const Rule& rule, const Context& context)
	{
		if (!rule.enabled) return false;
		if (context.ignore_scope) return true;
		if (!rule.provider_id.empty() && rule.provider_id != context.provider_id) return false;
		if (!rule.workspace.empty() && !SamePathOrInside(rule.workspace, context.workspace) &&
		    !SamePathOrInside(rule.workspace, context.source_workspace) && !SamePathOrInside(rule.workspace, context.folder_workspace)) return false;
		return true;
	}

	inline bool ToolMatches(Tool tool, const Context& context)
	{
		switch (tool)
		{
		case Tool::Any: return true;
		case Tool::Command: return context.category == Category::Command;
		case Tool::ReadOnly: return context.read_only && (context.category == Category::Command || context.category == Category::Read);
		case Tool::Edit: return context.category == Category::Edit;
		case Tool::Fetch: return context.category == Category::Fetch;
		case Tool::Other: return context.category == Category::Other;
		}
		return false;
	}
} // namespace detail

/// <summary>Why a rule is invalid, or empty when it can be saved. Allow rules must be specific: they cannot
/// target every tool, web access or unclassified tools, and an allow command rule needs a pattern.</summary>
inline std::string ValidationError(const Rule& rule)
{
	if (rule.id.empty() || rule.id.size() > 128) return "Each rule needs an id of at most 128 characters.";
	if (rule.pattern.size() > kMaxPatternBytes) return "A command pattern can be at most 512 characters.";
	if (rule.provider_id.size() > 128 || rule.workspace.size() > kMaxFieldBytes) return "The provider or workspace is too long.";
	for (std::string_view field : {std::string_view(rule.pattern), std::string_view(rule.provider_id), std::string_view(rule.workspace)})
		if (std::any_of(field.begin(), field.end(), [](char ch) { return ch == '\n' || ch == '\r' || ch == '\0'; })) return "Rules must be a single line.";
	if (rule.tool != Tool::Command && !rule.pattern.empty()) return "Only command rules take a pattern.";
	if (!rule.workspace.empty())
	{
		const std::string_view folder = rule.workspace;
		const bool absolute = folder.starts_with('/') || folder.starts_with("\\\\") ||
		    (folder.size() >= 3 && ((folder[0] >= 'A' && folder[0] <= 'Z') || (folder[0] >= 'a' && folder[0] <= 'z')) && folder[1] == ':' && (folder[2] == '/' || folder[2] == '\\'));
		if (!absolute) return "A workspace must be a full folder path.";
	}
	if (rule.tool == Tool::Command)
	{
		if (rule.pattern.find_first_not_of(" \t") == std::string::npos) return "A command rule needs a pattern.";
		const detail::Lexed lexed = detail::LexPattern(rule.pattern);
		if (!lexed.ok) return "Close every quote in the pattern.";
		if (lexed.compound || lexed.segments.size() != 1) return "A pattern is one command: no ;, &&, |, redirection or $( ).";
		// A pattern that starts with @ names a ready-made group; a mistyped one would otherwise silently match nothing.
		if (const detail::Word& first = lexed.segments.front().front(); !first.quoted && first.text.starts_with('@') &&
		    detail::PatternGroup(lexed.segments.front()) == nullptr)
			return "Unknown command group. Use @git-read, @git-write, @svn-read or @svn-write on its own.";
	}
	if (rule.action == Action::Allow && (rule.tool == Tool::Any || rule.tool == Tool::Fetch || rule.tool == Tool::Other))
		return "Allow rules can target commands, read-only work or file edits only.";
	if (rule.action == Action::Allow && rule.tool == Tool::Command)
	{
		const std::vector<detail::Word> words = detail::PatternWords(rule.pattern);
		if (words.empty() || words.front().text == "**" || words.front().text.find_first_of("*?[/\\") != std::string::npos)
			return "An allow pattern must start with a program name.";
	}
	return {};
}

/// <summary>Drops invalid and duplicate rules and caps the list, keeping order.</summary>
inline std::vector<Rule> Normalize(std::vector<Rule> rules)
{
	std::vector<Rule> result;
	for (Rule& rule : rules)
	{
		if (result.size() >= kMaxRules) break;
		if (!ValidationError(rule).empty()) continue;
		if (std::any_of(result.begin(), result.end(), [&](const Rule& existing) { return existing.id == rule.id; })) continue;
		result.push_back(std::move(rule));
	}
	return result;
}

/// <summary>Seeded on first load: read-only work skips AI review; deletion always asks; force pushes and
/// credential stores are denied.</summary>
inline std::vector<Rule> DefaultRules()
{
	const auto rule = [](std::string id, Action action, Tool tool, std::string pattern = {})
	{
		Rule value;
		value.id = std::move(id);
		value.action = action;
		value.tool = tool;
		value.pattern = std::move(pattern);
		return value;
	};
	return {
	    rule("default-read-only", Action::Allow, Tool::ReadOnly),
	    rule("default-rm", Action::Ask, Tool::Command, "rm"),
	    rule("default-rmdir", Action::Ask, Tool::Command, "rmdir"),
	    rule("default-unlink", Action::Ask, Tool::Command, "unlink"),
	    rule("default-shred", Action::Ask, Tool::Command, "shred"),
	    rule("default-find-delete", Action::Ask, Tool::Command, "find ** -delete"),
	    rule("default-del", Action::Ask, Tool::Command, "del"),
	    rule("default-erase", Action::Ask, Tool::Command, "erase"),
	    rule("default-rd", Action::Ask, Tool::Command, "rd"),
	    rule("default-remove-item", Action::Ask, Tool::Command, "remove-item"),
	    rule("default-ri", Action::Ask, Tool::Command, "ri"),
	    rule("default-env-files", Action::Ask, Tool::Command, "** *.env"),
	    rule("default-env-local", Action::Ask, Tool::Command, "** *.env.local"),
	    rule("default-env-production", Action::Ask, Tool::Command, "** *.env.production"),
	    rule("default-env-development", Action::Ask, Tool::Command, "** *.env.development"),
	    rule("default-force-push", Action::Deny, Tool::Command, "git push ** --force*"),
	    rule("default-force-push-short", Action::Deny, Tool::Command, "git push ** -f*"),
	    rule("default-force-push-combined", Action::Deny, Tool::Command, "git push ** -[!-]*f*"),
	    rule("default-force-push-refspec", Action::Deny, Tool::Command, "git push ** +*"),
	    rule("default-ssh-keys", Action::Deny, Tool::Command, "** *.ssh/*"),
	    rule("default-aws-credentials", Action::Deny, Tool::Command, "** *.aws/credentials*"),
	    rule("default-keychain-passwords", Action::Deny, Tool::Command, "security find-*-password"),
	    rule("default-keychain-dump", Action::Deny, Tool::Command, "security dump-keychain"),
	    rule("default-git-credentials", Action::Deny, Tool::Command, "git credential*"),
	    rule("default-gh-token", Action::Deny, Tool::Command, "gh auth ** token"),
	};
}

/// <summary>Gives default rules saved with an earlier pattern the current one. The user's action, scope and switch stay,
/// and a default whose pattern the user changed is left alone.</summary>
inline void UpdateDefaultPatterns(std::vector<Rule>& rules)
{
	constexpr std::string_view earlier[][2] = {
	    {"default-force-push", "git ** push ** --force*"}, {"default-force-push-short", "git ** push ** -f"}, {"default-force-push-combined", "git ** push ** -[!-]*f*"},
	    {"default-force-push-refspec", "git ** push ** +*"}, {"default-git-credentials", "git ** credential*"}, {"default-gh-token", "gh ** auth ** token"}};
	const std::vector<Rule> defaults = DefaultRules();
	for (Rule& rule : rules)
		for (const auto& [id, pattern] : earlier)
			if (rule.id == id && rule.tool == Tool::Command && rule.pattern == pattern)
			{
				rule.pattern = std::find_if(defaults.begin(), defaults.end(), [&](const Rule& current) { return current.id == rule.id; })->pattern;
				break;
			}
}

/// <summary>How surely the rule matches the request (ignoring whether an allow would be permitted). Allow and
/// non-command rules match definitely or not at all.</summary>
inline detail::Certainty RuleMatches(const Rule& rule, const Context& context, const detail::CommandView* view)
{
	if (!detail::ScopeMatches(rule, context) || !detail::ToolMatches(rule.tool, context)) return detail::kNoMatch;
	if (rule.tool != Tool::Command) return detail::kDefiniteMatch;
	const std::vector<detail::Word> pattern = detail::PatternWords(rule.pattern);
	if (rule.action == Action::Allow) return detail::AllowPatternMatches(pattern, context.command) ? detail::kDefiniteMatch : detail::kNoMatch;
	return view != nullptr ? detail::DenyPatternMatches(pattern, *view) : detail::kNoMatch;
}

/// <summary>Evaluates every enabled rule. Deny wins over ask, ask over allow. A deny or ask rule the command
/// might match once the shell expands it, and a command whose program is computed at run time (or that does not
/// parse), cannot be proven clear of those rules, so it is left for the user whenever such rules exist. An allow
/// match approves only when the caller's ceiling permits; otherwise the normal flow continues. Under YOLO nothing
/// applies, the built-in remote-commit rule included.</summary>
inline Decision Evaluate(const std::vector<Rule>& rules, const Context& context)
{
	Decision decision;
	if (context.yolo) return decision;
	detail::CommandView view;
	const bool command = context.category == Category::Command;
	// A request with no typed command gives command rules nothing to read; only any-request rules apply.
	if (command) detail::Collect(context.command, view, 0);

	const Rule* deny = nullptr;
	const Rule* ask = nullptr;
	const Rule* possible = nullptr;
	const Rule* allow = nullptr;
	// Built-in, non-removable ask rule: remote commits wait for the user unless the hidden override is set.
	const bool remote_rule = command && !context.remote_commit_override;
	const detail::Certainty remote = remote_rule ? detail::RemoteCommitMatches(view) : detail::kNoMatch;
	bool command_guard = remote_rule;
	bool user_command_guard = false;
	for (const Rule& rule : rules)
	{
		if (!rule.enabled) continue;
		if (rule.action != Action::Allow && rule.tool == Tool::Command && detail::ScopeMatches(rule, context)) command_guard = user_command_guard = true;
		const detail::Certainty match = RuleMatches(rule, context, command ? &view : nullptr);
		if (match == detail::kNoMatch) continue;
		if (match == detail::kPossibleMatch) { if (possible == nullptr) possible = &rule; continue; }
		if (rule.action == Action::Deny && deny == nullptr) deny = &rule;
		else if (rule.action == Action::Ask && ask == nullptr) ask = &rule;
		else if (rule.action == Action::Allow && allow == nullptr) allow = &rule;
	}
	if (deny != nullptr)
	{
		decision.outcome = Outcome::Deny;
		decision.rule_id = deny->id;
		const detail::CommandGroupName* group = deny->tool == Tool::Command ? detail::PatternGroup(detail::PatternWords(deny->pattern)) : nullptr;
		decision.reason = group != nullptr ? std::string(group->label) + " are turned off in Settings." : "A deny rule matched.";
		return decision;
	}
	if (remote == detail::kDefiniteMatch || (remote == detail::kPossibleMatch && ask == nullptr))
	{
		decision.outcome = Outcome::AskUser;
		decision.rule_id = std::string(kRemoteCommitRuleId);
		decision.reason = std::string(kRemoteCommitNotice);
		decision.remote_commit = true;
		return decision;
	}
	if (ask != nullptr)
	{
		decision.outcome = Outcome::AskUser;
		decision.rule_id = ask->id;
		decision.reason = "An ask rule matched; the request waits for you.";
		return decision;
	}
	if (possible != nullptr)
	{
		decision.outcome = Outcome::AskUser;
		decision.rule_id = possible->id;
		decision.reason = "This command might match a rule once it runs, so it waits for you.";
		return decision;
	}
	if (command && !context.command.empty() && view.unresolved && command_guard)
	{
		decision.outcome = Outcome::AskUser;
		if (user_command_guard) decision.reason = "UAM cannot tell exactly what this command runs, so deny and ask rules cannot be checked.";
		else
		{
			// Only the built-in rule applies: say so, and show it on the approval card like a held push.
			decision.rule_id = std::string(kRemoteCommitRuleId);
			decision.reason = "UAM cannot tell what this command runs, so it cannot rule out a push or other remote commit; it waits for your approval.";
			decision.remote_commit = true;
		}
		return decision;
	}
	if (allow != nullptr)
	{
		if (context.allow_permitted)
		{
			decision.outcome = Outcome::Approve;
			decision.rule_id = allow->id;
			decision.reason = "An allow rule matched.";
		}
		else
		{
			decision.allow_blocked_by_ceiling = true;
			decision.rule_id = allow->id;
		}
	}
	return decision;
}

/// <summary>Names that usually hold secrets. Read-only work naming one never skips review through a rule; a
/// substring check over-approximates, which only sends more requests to the reviewer or the user.</summary>
inline bool LooksCredentialLike(std::string_view text)
{
	std::string lower;
	for (char ch : text) lower.push_back(detail::Lower(ch == '\\' ? '/' : ch));
	constexpr std::string_view markers[] = {
	    ".env", "id_rsa", "id_dsa", "id_ecdsa", "id_ed25519", ".pem", ".key", ".p12", ".pfx", ".keystore", ".jks", ".netrc", ".npmrc", ".pypirc",
	    ".git-credentials", "credential", ".ssh", ".aws", ".gnupg", ".kube", ".docker/config", "secret", "token", "password", "keychain"};
	return std::any_of(std::begin(markers), std::end(markers), [&](std::string_view marker) { return lower.find(marker) != std::string::npos; });
}

/// <summary>For the settings test field: which rule decides a typed command, as if it were a shell command
/// request with every allow permitted and every rule's provider and workspace applying; the caller reports a
/// deciding rule's scope. The real ceiling can still refuse an allow at run time.</summary>
inline Decision TestCommand(const std::vector<Rule>& rules, std::string_view command, bool read_only, bool remote_commit_override = false)
{
	Context context;
	context.category = Category::Command;
	context.command = command;
	context.read_only = read_only && !LooksCredentialLike(command);
	context.ignore_scope = true;
	context.remote_commit_override = remote_commit_override;
	context.allow_permitted = true;
	return Evaluate(rules, context);
}

} // namespace uam::command_rules
