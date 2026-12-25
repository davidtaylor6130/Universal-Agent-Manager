#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace uam::computer_use
{
	/// Scroll amounts of an Action are pixels as on a web page: positive delta_y moves down the content, positive delta_x
	/// moves right. Each platform converts them here to its own wheel direction and unit.

	/// <summary>macOS pixel scroll: both wheel axes count the other way, up and left.</summary>
	inline std::int32_t MacScrollDelta(double pixels)
	{
		return static_cast<std::int32_t>(-std::llround(pixels));
	}

	/// <summary>Whole Windows wheel notches of 120 units, about 100 pixels each, because many applications ignore less than one.</summary>
	inline std::int32_t WindowsWheelUnits(double pixels)
	{
		if (pixels == 0) return 0;
		const std::int32_t notches = std::max<std::int32_t>(1, static_cast<std::int32_t>(std::llround(std::abs(pixels) / 100.0)));
		return pixels > 0 ? notches * 120 : -notches * 120;
	}

	/// <summary>The vertical Windows wheel counts up as positive.</summary>
	inline std::int32_t WindowsVerticalWheel(double delta_y)
	{
		return -WindowsWheelUnits(delta_y);
	}

	/// <summary>The horizontal Windows wheel counts right as positive.</summary>
	inline std::int32_t WindowsHorizontalWheel(double delta_x)
	{
		return WindowsWheelUnits(delta_x);
	}

	struct WindowsChordKey
	{
		std::uint16_t virtual_key = 0;
		/// The key exists twice, so without this flag Windows presses its numeric keypad twin.
		bool extended = false;
	};

	/// <summary>A shortcut such as Ctrl+1 means the digit's own key, also on layouts that need Shift to type the digit.</summary>
	inline void PressShortcutDigitsWithoutShift(const std::vector<std::string>& names, std::vector<std::uint16_t>& keys)
	{
		if (std::ranges::none_of(keys, [](std::uint16_t key) { return key == 0x11 || key == 0x12 || key == 0x5B; })) return; // Ctrl, Alt, Windows
		for (std::size_t index = 0; index < std::min(names.size(), keys.size()); ++index)
			if (names[index].size() == 1 && names[index].front() >= '0' && names[index].front() <= '9') keys[index] = static_cast<std::uint16_t>(keys[index] & 0xFF);
	}

	/// <summary>Turns resolved keys into the presses of one Windows chord, in order. Each key holds the virtual key in its low
	/// byte and, as VkKeyScanW returns it, the Shift (1), Ctrl (2) and Alt (4) that character needs in its high byte.
	/// Empty when a character needs a modifier Windows cannot send this way.</summary>
	inline std::optional<std::vector<WindowsChordKey>> WindowsChord(const std::vector<std::uint16_t>& keys)
	{
		constexpr std::uint16_t extended_keys[] = {
		    0x21, 0x22, 0x23, 0x24, // Page Up, Page Down, End, Home
		    0x25, 0x26, 0x27, 0x28, // Left, Up, Right, Down
		    0x2E, 0x5B,             // Delete, left Windows key
		};
		constexpr std::pair<std::uint16_t, std::uint16_t> modifiers[] = {{std::uint16_t{0x100}, std::uint16_t{0x10}}, {std::uint16_t{0x200}, std::uint16_t{0x11}}, {std::uint16_t{0x400}, std::uint16_t{0x12}}};
		std::vector<WindowsChordKey> chord;
		const auto press = [&](std::uint16_t key) {
			if (std::ranges::none_of(chord, [key](const WindowsChordKey& pressed) { return pressed.virtual_key == key; }))
				chord.push_back({key, std::ranges::find(extended_keys, key) != std::end(extended_keys)});
		};
		for (const std::uint16_t key : keys)
		{
			if ((key & 0xF800) != 0) return std::nullopt;
			for (const auto& [flag, modifier] : modifiers)
				if ((key & flag) != 0) press(modifier);
			press(static_cast<std::uint16_t>(key & 0xFF));
		}
		return chord;
	}
} // namespace uam::computer_use
