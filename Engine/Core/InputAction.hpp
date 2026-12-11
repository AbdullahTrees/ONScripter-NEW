/**
 *  InputAction.hpp
 *  ONScripter-NEW
 *
 *  What the player asks the game to do, apart from the key, button or
 *  gesture that asked for it.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include <array>
#include <cstdint>
#include <string_view>

/**
 * The things a player can ask for, whatever they pressed to ask.
 *
 * Controllers bind their buttons to these, and Android's gestures send them
 * directly, so neither has to pretend to be a keyboard. The keyboard keeps its
 * own keys: the script reads many of them raw (Enter, Esc, the arrows, Z/X/C,
 * the F keys), and those must reach it exactly as they always have. Only the
 * keys whose meaning belongs to the engine -- Alt+S for skip, A for auto and
 * so on -- are named as actions, so that every route to skip is one route.
 *
 * Every action ends in something the engine already did for some input, so a
 * script cannot tell which device it came from:
 *
 *   Back, Menu       a right click. It opens the menu while reading and steps
 *                    back out of every other screen; they are two actions so
 *                    they can be bound to two buttons, not two behaviours.
 *   JumpToLine       a middle click, which the backlog reads as "jump here".
 *   Advance          Enter.
 *   Backlog          H, the script's "page up", which opens the backlog.
 *   Up .. PageDown   the arrow and paging keys.
 *   Skip .. FpsOverlay  the engine's own toggles, with no key behind them.
 *
 * The numeric values cross JNI as plain ints. Append; never reorder.
 */
enum class InputAction : uint8_t {
	None,
	Advance,
	Back,
	Menu,
	JumpToLine,
	Backlog,
	Up,
	Down,
	Left,
	Right,
	PageUp,
	PageDown,
	Skip,
	Auto,
	Mute,
	Screenshot,
	Fullscreen,
	FpsOverlay,
	Count
};

/** Names used by the pad-map option and the Android settings screen. */
inline constexpr std::array<std::string_view, static_cast<size_t>(InputAction::Count)> INPUT_ACTION_NAMES{
    "none",
    "advance",
    "back",
    "menu",
    "jump",
    "backlog",
    "up",
    "down",
    "left",
    "right",
    "pageup",
    "pagedown",
    "skip",
    "auto",
    "mute",
    "screenshot",
    "fullscreen",
    "fps"};

inline std::string_view inputActionName(InputAction action) {
	auto index = static_cast<size_t>(action);
	return index < INPUT_ACTION_NAMES.size() ? INPUT_ACTION_NAMES[index] : "none";
}

/** InputAction::Count when the name is not an action. */
inline InputAction inputActionFromName(std::string_view name) {
	for (size_t i = 0; i < INPUT_ACTION_NAMES.size(); i++) {
		if (INPUT_ACTION_NAMES[i] == name)
			return static_cast<InputAction>(i);
	}
	return InputAction::Count;
}

/**
 * Actions that repeat while held: moving through a list or the backlog.
 * Everything else happens once per press, however long it is held -- a held
 * Advance or Skip must not turn into auto-fire.
 */
inline bool inputActionRepeats(InputAction action) {
	return action == InputAction::Up || action == InputAction::Down || action == InputAction::Left ||
	       action == InputAction::Right || action == InputAction::PageUp || action == InputAction::PageDown;
}

/**
 * Where a press of an action came from, as far as repeating cares. A stick
 * repeats at half the rate of a button: it is held for longer and with less
 * precision. A Repeat is the engine's own, and is never tracked as a hold.
 * Travels in ONS_ACTION_EVENT's data2.
 */
enum class ActionOrigin : uint8_t {
	Press,
	Stick,
	Repeat
};

/** Click actions go through the mouse route rather than the key route. */
inline bool inputActionIsClick(InputAction action) {
	return action == InputAction::Back || action == InputAction::Menu || action == InputAction::JumpToLine;
}
