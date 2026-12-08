#pragma once

#include "common/utils/string_utils.h"

#include <array>
#include <charconv>
#include <cmath>
#include <limits>
#include <optional>
#include <string_view>
#include <system_error>
#include <type_traits>

// libc++ provides floating-point std::from_chars only from macOS 26, and marks it unavailable for older deployment
// targets, so builds for the declared macOS 13 minimum parse floating-point text with strtod_l instead (#921).
#if defined(__APPLE__) && defined(__ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__) && __ENVIRONMENT_MAC_OS_X_VERSION_MIN_REQUIRED__ < 260000
#define UAM_PARSE_FLOATS_WITH_STRTOD 1
#include <cerrno>
#include <cstdlib>
#include <string>
#include <xlocale.h>
#endif

namespace uam::parse
{
#if defined(UAM_PARSE_FLOATS_WITH_STRTOD)
	// Accepts what std::from_chars accepts for finite decimal values: an optional '-', digits, '.', exponent. strtod
	// would also take '+', leading spaces and hexadecimal, so those are rejected first; the C locale fixes the '.'.
	template <typename Float> inline std::optional<Float> StrtodStrict(std::string_view value)
	{
		const std::string_view unsigned_text = value.front() == '-' ? value.substr(1) : value;
		if (unsigned_text.empty() || !((unsigned_text[0] >= '0' && unsigned_text[0] <= '9') || unsigned_text[0] == '.') ||
		    (unsigned_text.size() > 1 && unsigned_text[0] == '0' && (unsigned_text[1] == 'x' || unsigned_text[1] == 'X')))
		{
			return std::nullopt;
		}

		const std::string text(value);
		char* end = nullptr;
		errno = 0;
		Float parsed{};
		if constexpr (std::is_same_v<Float, float>)
		{
			parsed = strtof_l(text.c_str(), &end, LC_C_LOCALE);
		}
		else if constexpr (std::is_same_v<Float, double>)
		{
			parsed = strtod_l(text.c_str(), &end, LC_C_LOCALE);
		}
		else
		{
			parsed = strtold_l(text.c_str(), &end, LC_C_LOCALE);
		}
		if (errno == ERANGE || end != text.c_str() + text.size())
		{
			return std::nullopt;
		}

		return parsed;
	}
#endif

	inline constexpr auto kTruthyBoolTokens = std::to_array<std::string_view>({"1", "true", "on", "yes"});
	inline constexpr auto kFalsyBoolTokens = std::to_array<std::string_view>({"0", "false", "off", "no"});

	template <typename Number> inline std::optional<Number> FromCharsStrict(std::string_view value)
	{
		value = uam::strings::TrimAsciiView(value);
		if (value.empty())
		{
			return std::nullopt;
		}

#if defined(UAM_PARSE_FLOATS_WITH_STRTOD)
		if constexpr (std::is_floating_point_v<Number>)
		{
			return StrtodStrict<Number>(value);
		}
		else
#endif
		{
			Number parsed{};
			const char* begin = value.data();
			const char* end = value.data() + value.size();
			const auto result = std::from_chars(begin, end, parsed);
			if (result.ec != std::errc{} || result.ptr != end)
			{
				return std::nullopt;
			}

			return parsed;
		}
	}

	inline std::optional<int> IntStrict(std::string_view value)
	{
		return FromCharsStrict<int>(value);
	}

	inline int IntOr(std::string_view value, int fallback)
	{
		const std::optional<int> parsed = IntStrict(value);
		return parsed.value_or(fallback);
	}

	inline std::optional<long long> NonNegativeLongLongStrict(std::string_view value)
	{
		value = uam::strings::TrimAsciiView(value);
		return uam::strings::AllAsciiDigits(value) ? FromCharsStrict<long long>(value) : std::nullopt;
	}

	inline std::optional<int> NonNegativeIntStrict(std::string_view value)
	{
		const std::optional<long long> parsed = NonNegativeLongLongStrict(value);
		if (!parsed || *parsed > std::numeric_limits<int>::max())
		{
			return std::nullopt;
		}

		return static_cast<int>(*parsed);
	}

	template <typename Float> inline std::optional<Float> FiniteFromCharsStrict(std::string_view value)
	{
		const std::optional<Float> parsed = FromCharsStrict<Float>(value);
		if (!parsed || !std::isfinite(*parsed))
		{
			return std::nullopt;
		}

		return *parsed;
	}

	inline std::optional<float> FloatStrict(std::string_view value)
	{
		return FiniteFromCharsStrict<float>(value);
	}

	inline std::optional<double> DoubleStrict(std::string_view value)
	{
		return FiniteFromCharsStrict<double>(value);
	}

	inline float FloatOr(std::string_view value, float fallback)
	{
		const std::optional<float> parsed = FloatStrict(value);
		return parsed.value_or(fallback);
	}

	inline double DoubleOr(std::string_view value, double fallback)
	{
		const std::optional<double> parsed = DoubleStrict(value);
		return parsed.value_or(fallback);
	}

	inline std::optional<bool> BoolStrict(std::string_view value)
	{
		value = uam::strings::TrimAsciiView(value);
		if (value.empty())
		{
			return std::nullopt;
		}

		if (uam::strings::ContainsEqualIgnoreCase(kTruthyBoolTokens, value))
		{
			return true;
		}
		if (uam::strings::ContainsEqualIgnoreCase(kFalsyBoolTokens, value))
		{
			return false;
		}

		return std::nullopt;
	}

	inline bool BoolOr(std::string_view value, bool fallback)
	{
		const std::optional<bool> parsed = BoolStrict(value);
		return parsed.value_or(fallback);
	}
} // namespace uam::parse
