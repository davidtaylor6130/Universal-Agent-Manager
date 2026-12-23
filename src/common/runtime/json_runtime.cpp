#include "common/runtime/json_runtime.h"

#include "common/utils/parse_utils.h"
#include "common/utils/string_utils.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iomanip>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace uam::json_runtime_detail
{

class JsonParser
{
  public:
	explicit JsonParser(std::string_view input) : input_(input)
	{
	}

	JsonParser(std::string_view input, std::string_view streamed_key, const JsonArrayElementConsumer& consume, std::string_view skipped_key)
	    : input_(input), streamed_key_(streamed_key), skipped_key_(skipped_key), consume_(&consume)
	{
	}

	std::optional<JsonValue> Parse()
	{
		SkipBOM();
		SkipWhitespace();
		JsonValue value = consume_ != nullptr && Peek() == '{' ? ParseObject(true) : ParseValue();

		if (error_)
		{
			return std::nullopt;
		}

		SkipWhitespace();

		if (pos_ != input_.size())
		{
			return std::nullopt;
		}

		return value;
	}

  private:
	void SkipBOM()
	{
		if (pos_ + 2 < input_.size() && static_cast<unsigned char>(input_[pos_]) == 0xEF && static_cast<unsigned char>(input_[pos_ + 1]) == 0xBB && static_cast<unsigned char>(input_[pos_ + 2]) == 0xBF)
		{
			pos_ += 3;
		}
	}

	JsonValue ParseValue()
	{
		SkipWhitespace();

		if (pos_ >= input_.size())
		{
			error_ = true;
			return {};
		}

		const char ch = input_[pos_];

		if (ch == '{')
		{
			return ParseObject();
		}

		if (ch == '[')
		{
			return ParseArray();
		}

		if (ch == '"')
		{
			JsonValue out;
			out.type = JsonValue::Type::String;
			out.string_value = ParseString();
			return out;
		}

		if (ch == 't' || ch == 'f')
		{
			return ParseBool();
		}

		if (ch == 'n')
		{
			return ParseNull();
		}

		return ParseNumber();
	}

	JsonValue ParseObject(bool root = false)
	{
		JsonValue out;
		out.type = JsonValue::Type::Object;

		if (!Consume('{'))
		{
			error_ = true;
			return {};
		}

		SkipWhitespace();

		if (Consume('}'))
		{
			return out;
		}
		while (!error_)
		{
			SkipWhitespace();

			if (!Consume('"'))
			{
				error_ = true;
				break;
			}

			const std::string key = ParseStringBody();

			if (!Consume(':'))
			{
				error_ = true;
				break;
			}

			SkipWhitespace();
			if (root && !skipped_key_.empty() && key == skipped_key_) SkipValue();
			else
			{
				// The first of two equal keys wins, as it does without streaming.
				const bool streamed = root && Peek() == '[' && key == streamed_key_ && !out.object_value.contains(key);
				JsonValue value = streamed ? StreamArray() : ParseValue();
				out.object_value.emplace(key, std::move(value));
			}
			SkipWhitespace();

			if (Consume('}'))
			{
				break;
			}

			if (!Consume(','))
			{
				error_ = true;
				break;
			}
		}

		return out;
	}

	JsonValue ParseArray()
	{
		JsonValue out;
		out.type = JsonValue::Type::Array;

		if (!Consume('['))
		{
			error_ = true;
			return {};
		}

		SkipWhitespace();

		if (Consume(']'))
		{
			return out;
		}
		while (!error_)
		{
			out.array_value.push_back(ParseValue());
			SkipWhitespace();

			if (Consume(']'))
			{
				break;
			}

			if (!Consume(','))
			{
				error_ = true;
				break;
			}
		}

		return out;
	}

	JsonValue StreamArray()
	{
		JsonValue out;
		out.type = JsonValue::Type::Array;
		(void)Consume('[');
		SkipWhitespace();
		if (Consume(']')) return out;
		while (!error_)
		{
			SkipWhitespace();
			const std::size_t begin = pos_;
			JsonValue element = ParseValue();
			if (error_) break;
			(*consume_)(std::move(element), begin, pos_);
			SkipWhitespace();
			if (Consume(']')) break;
			if (!Consume(',')) error_ = true;
		}
		return out;
	}

	void SkipValue()
	{
		std::size_t depth = 0;
		do
		{
			SkipWhitespace();
			const char ch = Peek();
			if (ch == '"') SkipString();
			else if (ch == '{' || ch == '[') { ++depth; ++pos_; }
			else if (depth != 0 && (ch == '}' || ch == ']')) { --depth; ++pos_; }
			else if (depth != 0 && (ch == ',' || ch == ':')) ++pos_;
			else
			{
				const std::size_t end = std::min(input_.find_first_of(",:{}[]\" \t\r\n", pos_), input_.size());
				if (end == pos_) error_ = true;
				pos_ = end;
			}
		} while (!error_ && depth != 0);
	}

	void SkipString()
	{
		const std::size_t begin = pos_ + 1;
		for (std::size_t end = input_.find('"', begin); end != std::string_view::npos; end = input_.find('"', end + 1))
		{
			std::size_t text_end = end;
			while (text_end > begin && input_[text_end - 1] == '\\') --text_end;
			if ((end - text_end) % 2 != 0) continue; // An odd run of backslashes escapes this quote.
			pos_ = end + 1;
			return;
		}
		error_ = true;
	}

	JsonValue ParseBool()
	{
		JsonValue out;
		out.type = JsonValue::Type::Bool;

		if (MatchLiteral("true"))
		{
			out.bool_value = true;
			return out;
		}

		if (MatchLiteral("false"))
		{
			out.bool_value = false;
			return out;
		}

		error_ = true;
		return {};
	}

	JsonValue ParseNull()
	{
		JsonValue out;
		out.type = JsonValue::Type::Null;

		if (!MatchLiteral("null"))
		{
			error_ = true;
		}

		return out;
	}

	JsonValue ParseNumber()
	{
		JsonValue out;
		out.type = JsonValue::Type::Number;
		const std::size_t start = pos_;

		if (Peek() == '-')
		{
			++pos_;
		}

		const char integer_head = Peek();
		if (integer_head == '0')
		{
			++pos_;
			if (uam::strings::IsAsciiDigit(static_cast<unsigned char>(Peek())))
			{
				error_ = true;
				return {};
			}
		}
		else if (integer_head >= '1' && integer_head <= '9')
		{
			do
			{
				++pos_;
			} while (uam::strings::IsAsciiDigit(static_cast<unsigned char>(Peek())));
		}
		else
		{
			error_ = true;
			return {};
		}

		if (Peek() == '.')
		{
			++pos_;
			if (!uam::strings::IsAsciiDigit(static_cast<unsigned char>(Peek())))
			{
				error_ = true;
				return {};
			}

			do
			{
				++pos_;
			} while (uam::strings::IsAsciiDigit(static_cast<unsigned char>(Peek())));
		}

		if (Peek() == 'e' || Peek() == 'E')
		{
			++pos_;

			if (Peek() == '+' || Peek() == '-')
			{
				++pos_;
			}
			if (!uam::strings::IsAsciiDigit(static_cast<unsigned char>(Peek())))
			{
				error_ = true;
				return {};
			}

			do
			{
				++pos_;
			} while (uam::strings::IsAsciiDigit(static_cast<unsigned char>(Peek())));
		}

		const std::string_view token = input_.substr(start, pos_ - start);
		const std::optional<double> parsed = uam::parse::DoubleStrict(token);
		if (!parsed)
		{
			error_ = true;
			return {};
		}

		out.number_value = *parsed;
		return out;
	}

	std::string ParseString()
	{
		if (!Consume('"'))
		{
			error_ = true;
			return {};
		}

		return ParseStringBody();
	}

	/// <summary>Copies ordinary bytes in spans while validating escapes and string boundaries.</summary>
	std::string ParseStringBody()
	{
		std::string out;

		while (pos_ < input_.size())
		{
			const std::size_t span_start = pos_;
			while (pos_ < input_.size())
			{
				const unsigned char byte = static_cast<unsigned char>(input_[pos_]);
				if (byte < 0x20 || byte == '"' || byte == '\\') break;
				++pos_;
			}
			if (pos_ != span_start) out.append(input_.substr(span_start, pos_ - span_start));
			if (pos_ == input_.size()) break;
			const char ch = input_[pos_++];

			if (ch == '"')
			{
				return out;
			}

			if (ch == '\\')
			{
				if (pos_ >= input_.size())
				{
					error_ = true;
					return {};
				}

				const char esc = input_[pos_++];

				switch (esc)
				{
				case '"':
				case '\\':
				case '/':
					out.push_back(esc);
					break;
				case 'b':
					out.push_back('\b');
					break;
				case 'f':
					out.push_back('\f');
					break;
				case 'n':
					out.push_back('\n');
					break;
				case 'r':
					out.push_back('\r');
					break;
				case 't':
					out.push_back('\t');
					break;
					case 'u':
					{
						uint32_t code_point = 0;
						if (!ParseHexCodeUnit(code_point))
						{
							error_ = true;
							break;
						}
						if (code_point >= 0xD800 && code_point <= 0xDBFF)
						{
							if (pos_ + 2 > input_.size() || input_[pos_] != '\\' || input_[pos_ + 1] != 'u')
							{
								error_ = true;
								break;
							}
							pos_ += 2;
							uint32_t low_surrogate = 0;
							if (!ParseHexCodeUnit(low_surrogate) || low_surrogate < 0xDC00 || low_surrogate > 0xDFFF)
							{
								error_ = true;
								break;
							}
							code_point = 0x10000 + ((code_point - 0xD800) << 10) + (low_surrogate - 0xDC00);
						}
						else if (code_point >= 0xDC00 && code_point <= 0xDFFF)
						{
							error_ = true;
							break;
						}
						AppendUtf8(out, code_point);

						break;
					}
				default:
					error_ = true;
					break;
				}

				if (error_)
				{
					return {};
				}
			}
			else
			{
				error_ = true;
				return {};
			}
		}

		error_ = true;
		return {};
	}

		bool ParseHexCodeUnit(uint32_t& value)
		{
			if (pos_ + 4 > input_.size())
			{
				return false;
			}
			value = 0;
			for (int i = 0; i < 4; ++i)
			{
				const char ch = input_[pos_++];
				value <<= 4;
				if (ch >= '0' && ch <= '9')
				{
					value += static_cast<uint32_t>(ch - '0');
				}
				else if (ch >= 'a' && ch <= 'f')
				{
					value += static_cast<uint32_t>(ch - 'a' + 10);
				}
				else if (ch >= 'A' && ch <= 'F')
				{
					value += static_cast<uint32_t>(ch - 'A' + 10);
				}
				else
				{
					return false;
				}
			}
			return true;
		}

		static void AppendUtf8(std::string& output, uint32_t code_point)
		{
			if (code_point <= 0x7F)
			{
				output.push_back(static_cast<char>(code_point));
			}
			else if (code_point <= 0x7FF)
			{
				output.push_back(static_cast<char>(0xC0 | (code_point >> 6)));
				output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
			}
			else if (code_point <= 0xFFFF)
			{
				output.push_back(static_cast<char>(0xE0 | (code_point >> 12)));
				output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
				output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
			}
			else
			{
				output.push_back(static_cast<char>(0xF0 | (code_point >> 18)));
				output.push_back(static_cast<char>(0x80 | ((code_point >> 12) & 0x3F)));
				output.push_back(static_cast<char>(0x80 | ((code_point >> 6) & 0x3F)));
				output.push_back(static_cast<char>(0x80 | (code_point & 0x3F)));
			}
		}

	bool Consume(const char expected)
	{
		SkipWhitespace();

		if (pos_ < input_.size() && input_[pos_] == expected)
		{
			++pos_;
			return true;
		}

		return false;
	}

	bool MatchLiteral(const char* literal)
	{
		const std::size_t len = std::strlen(literal);

		if (pos_ + len > input_.size())
		{
			return false;
		}

		if (input_.substr(pos_, len) == literal)
		{
			pos_ += len;
			return true;
		}

		return false;
	}

	char Peek() const
	{
		return (pos_ < input_.size()) ? input_[pos_] : '\0';
	}

	void SkipWhitespace()
	{
		while (pos_ < input_.size() && uam::strings::IsAsciiSpace(static_cast<unsigned char>(input_[pos_])))
		{
			++pos_;
		}
	}

	std::string_view input_;
	std::string_view streamed_key_;
	std::string_view skipped_key_;
	const JsonArrayElementConsumer* consume_ = nullptr;
	std::size_t pos_ = 0;
	bool error_ = false;
};

class JsonSizeCounter
{
public:
	explicit JsonSizeCounter(std::size_t max_bytes) : m_max_bytes(max_bytes) {}
	void push_back(char) { Add(1); }
	void operator+=(std::string_view text) { Add(text.size()); }
	std::size_t size() const { return m_size; }
private:
	void Add(std::size_t bytes)
	{
		if (bytes > m_max_bytes - m_size) throw std::length_error("Chat JSON exceeds its serialized size limit.");
		m_size += bytes;
	}
	std::size_t m_max_bytes;
	std::size_t m_size = 0;
};

template<typename Output>
void AppendJsonEscapedString(const std::string& value, Output& out)
{
	out.push_back('"');

	// Count and append ordinary UTF-8 bytes as spans, retaining identical escaping
	// and the bounded serializer's overflow check for each complete span.
	std::size_t span_start = 0;
	for (std::size_t index = 0; index < value.size(); ++index)
	{
		const unsigned char ch = static_cast<unsigned char>(value[index]);
		if (ch >= 0x20 && ch != '"' && ch != '\\') continue;
		if (index != span_start) out += std::string_view(value).substr(span_start, index - span_start);
		span_start = index + 1;
		switch (ch)
		{
		case '"':
			out += "\\\"";
			break;
		case '\\':
			out += "\\\\";
			break;
		case '\b':
			out += "\\b";
			break;
		case '\f':
			out += "\\f";
			break;
		case '\n':
			out += "\\n";
			break;
		case '\r':
			out += "\\r";
			break;
		case '\t':
			out += "\\t";
			break;
		default:

			if (ch < 0x20)
			{
				constexpr char kHex[] = "0123456789abcdef";
				out += "\\u00";
				out.push_back(kHex[ch >> 4]);
				out.push_back(kHex[ch & 0x0f]);
			}

			break;
		}
	}
	if (span_start != value.size()) out += std::string_view(value).substr(span_start);

	out.push_back('"');
}

template<typename Output>
void AppendJsonIndent(int depth, Output& out)
{
	for (int i = 0; i < depth; ++i)
	{
		out += "  ";
	}
}

template<typename Output>
void AppendJsonValue(const JsonValue& value, Output& out, int depth)
{
	switch (value.type)
	{
	case JsonValue::Type::Null:
		out += "null";
		return;
	case JsonValue::Type::Bool:
		out += value.bool_value ? "true" : "false";
		return;
	case JsonValue::Type::Number:
	{
		std::ostringstream number;
		number << std::setprecision(15) << value.number_value;
		out += number.str();
		return;
	}

	case JsonValue::Type::String:
		AppendJsonEscapedString(value.string_value, out);
		return;
	case JsonValue::Type::Array:
	{
		out += "[";

		if (!value.array_value.empty())
		{
			out += "\n";

			for (std::size_t i = 0; i < value.array_value.size(); ++i)
			{
				AppendJsonIndent(depth + 1, out);
				AppendJsonValue(value.array_value[i], out, depth + 1);

				if (i + 1 < value.array_value.size())
				{
					out += ",";
				}

				out += "\n";
			}

			AppendJsonIndent(depth, out);
		}

		out += "]";
		return;
	}

	case JsonValue::Type::Object:
	{
		out += "{";

		if (!value.object_value.empty())
		{
			out += "\n";
			std::vector<std::string> keys;
			keys.reserve(value.object_value.size());

			for (const auto& pair : value.object_value)
			{
				keys.push_back(pair.first);
			}

			std::ranges::sort(keys);

			for (std::size_t i = 0; i < keys.size(); ++i)
			{
				const auto it = value.object_value.find(keys[i]);

				if (it == value.object_value.end())
				{
					continue;
				}

				AppendJsonIndent(depth + 1, out);
				AppendJsonEscapedString(it->first, out);
				out += ": ";
				AppendJsonValue(it->second, out, depth + 1);

				if (i + 1 < keys.size())
				{
					out += ",";
				}

				out += "\n";
			}

			AppendJsonIndent(depth, out);
		}

		out += "}";
		return;
	}
	}
}

} // namespace uam::json_runtime_detail

namespace uam::json
{

JsonValue Object()
{
	JsonValue value;
	value.type = JsonValue::Type::Object;
	return value;
}

JsonValue Array()
{
	JsonValue value;
	value.type = JsonValue::Type::Array;
	return value;
}

JsonValue String(std::string_view text)
{
	JsonValue value;
	value.type = JsonValue::Type::String;
	value.string_value.assign(text);
	return value;
}

JsonValue Number(double number)
{
	JsonValue value;
	value.type = JsonValue::Type::Number;
	value.number_value = number;
	return value;
}

JsonValue Bool(bool flag)
{
	JsonValue value;
	value.type = JsonValue::Type::Bool;
	value.bool_value = flag;
	return value;
}

void SetValue(JsonValue& object, std::string_view key, JsonValue value)
{
	object.object_value[std::string(key)] = std::move(value);
}

void PushValue(JsonValue& array, JsonValue value)
{
	array.array_value.push_back(std::move(value));
}

void SetString(JsonValue& object, std::string_view key, std::string_view text)
{
	SetValue(object, key, String(text));
}

void SetNumber(JsonValue& object, std::string_view key, double number)
{
	SetValue(object, key, Number(number));
}

void SetBool(JsonValue& object, std::string_view key, bool flag)
{
	SetValue(object, key, Bool(flag));
}

const JsonValue* ArrayOrNull(const JsonValue* value)
{
	return (value != nullptr && value->type == JsonValue::Type::Array) ? value : nullptr;
}

} // namespace uam::json

std::optional<JsonValue> ParseJson(std::string_view text)
{
	uam::json_runtime_detail::JsonParser parser(text);
	return parser.Parse();
}

std::optional<JsonValue> ParseJsonStreamingArray(std::string_view text, std::string_view array_key, const JsonArrayElementConsumer& consume, std::string_view skipped_key)
{
	uam::json_runtime_detail::JsonParser parser(text, array_key, consume, skipped_key);
	return parser.Parse();
}

std::string SerializeJson(const JsonValue& value)
{
	std::string out;
	uam::json_runtime_detail::AppendJsonValue(value, out, 0);
	out.push_back('\n');
	return out;
}

std::string SerializeJson(const JsonValue& value, std::size_t max_bytes)
{
	uam::json_runtime_detail::JsonSizeCounter size(max_bytes);
	uam::json_runtime_detail::AppendJsonValue(value, size, 0);
	size.push_back('\n');
	std::string out;
	out.reserve(size.size());
	uam::json_runtime_detail::AppendJsonValue(value, out, 0);
	out.push_back('\n');
	return out;
}

std::string JsonStringOrEmpty(const JsonValue* value)
{
	if (value == nullptr || value->type != JsonValue::Type::String)
	{
		return "";
	}

	return value->string_value;
}

std::string ExtractGeminiContentText(const JsonValue* value)
{
	if (value == nullptr)
	{
		return "";
	}

	if (value->type == JsonValue::Type::String)
	{
		return value->string_value;
	}

	if (value->type == JsonValue::Type::Array)
	{
		std::vector<std::string> content_pieces;

		for (const JsonValue& item : value->array_value)
		{
			std::string piece;

			if (item.type == JsonValue::Type::String)
			{
				piece = item.string_value;
			}
			else if (item.type == JsonValue::Type::Object)
			{
				piece = JsonStringOrEmpty(item.Find("text"));
			}

			piece = uam::strings::Trim(piece);

			if (!piece.empty())
			{
				content_pieces.push_back(piece);
			}
		}

		return uam::strings::JoinNonEmpty(content_pieces, "\n");
	}

	if (value->type == JsonValue::Type::Object)
	{
		return JsonStringOrEmpty(value->Find("text"));
	}

	return "";
}

double JsonNumberOrDefault(const JsonValue* value, double fallback)
{
	if (value == nullptr)
	{
		return fallback;
	}

	if (value->type == JsonValue::Type::Number)
	{
		return value->number_value;
	}

	if (value->type == JsonValue::Type::String)
	{
		return uam::parse::DoubleOr(value->string_value, fallback);
	}

	return fallback;
}

bool JsonBoolOrDefault(const JsonValue* value, bool fallback)
{
	if (value == nullptr)
	{
		return fallback;
	}

	if (value->type == JsonValue::Type::Bool)
	{
		return value->bool_value;
	}

	if (value->type == JsonValue::Type::Number)
	{
		return value->number_value != 0.0;
	}

	if (value->type == JsonValue::Type::String)
	{
		return uam::parse::BoolOr(value->string_value, fallback);
	}

	return fallback;
}
