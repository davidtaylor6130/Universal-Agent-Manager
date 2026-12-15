#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace uam::hashing
{
	inline constexpr std::uint64_t kFnv1a64OffsetBasis = 1469598103934665603ULL;
	inline constexpr std::uint64_t kFnv1a64Prime = 1099511628211ULL;
	inline constexpr char kLowerHexDigits[] = "0123456789abcdef";

	inline void UpdateFnv1a64(std::uint64_t& hash, const unsigned char* data, std::size_t length)
	{
		for (std::size_t i = 0; i < length; ++i)
		{
			hash ^= static_cast<std::uint64_t>(data[i]);
			hash *= kFnv1a64Prime;
		}
	}

	inline void UpdateFnv1a64(std::uint64_t& hash, std::string_view text)
	{
		UpdateFnv1a64(hash, reinterpret_cast<const unsigned char*>(text.data()), text.size());
	}

	inline void UpdateFnv1a64WithSeparator(std::uint64_t& hash, std::string_view text, unsigned char separator = 0xFF)
	{
		UpdateFnv1a64(hash, text);
		UpdateFnv1a64(hash, &separator, 1);
	}

	inline std::uint64_t Fnv1a64(std::string_view text)
	{
		std::uint64_t hash = kFnv1a64OffsetBasis;
		UpdateFnv1a64(hash, text);
		return hash;
	}

	inline std::string Hex64(std::uint64_t value)
	{
		if (value == 0)
		{
			return "0";
		}

		std::string hex;
		hex.reserve(16);
		bool seen_non_zero = false;
		for (int shift = 60; shift >= 0; shift -= 4)
		{
			const char digit = kLowerHexDigits[(value >> shift) & 0x0f];
			if (digit != '0' || seen_non_zero)
			{
				hex.push_back(digit);
				seen_non_zero = true;
			}
		}
		return hex;
	}

	inline std::string Hex64Padded(std::uint64_t value)
	{
		std::string hex(16, '0');
		for (int index = 15, shift = 0; index >= 0; --index, shift += 4)
		{
			hex[static_cast<std::size_t>(index)] = kLowerHexDigits[(value >> shift) & 0x0f];
		}
		return hex;
	}

	/// <summary>Worktree storage names a source folder's bucket (`worktrees/<key>`) and a chat's snapshot
	/// (`managed-repository-<key>`) by a 64-bit hash written as 16 lowercase hex digits. Folders written before #1264 used
	/// Hex64's unpadded form, which drops leading zeros; those are still recognised and reused.</summary>
	inline std::string WorktreeStorageKey(std::uint64_t value)
	{
		return Hex64Padded(value);
	}

	/// <summary>A key in either spelling: exactly 16 lowercase hex digits, or the unpadded form (no leading zero, or `0`).</summary>
	inline bool IsWorktreeStorageKey(std::string_view value)
	{
		if (value.empty() || value.size() > 16 || value.find_first_not_of("0123456789abcdef") != std::string_view::npos) return false;
		return value.size() == 16 || value.front() != '0' || value == "0";
	}

	/// <summary>True when `folder_key` names `value` in either the padded or the older unpadded form.</summary>
	inline bool MatchesWorktreeStorageKey(std::string_view folder_key, std::uint64_t value)
	{
		return folder_key == Hex64Padded(value) || folder_key == Hex64(value);
	}
} // namespace uam::hashing
