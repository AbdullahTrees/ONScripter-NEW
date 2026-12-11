/**
 *  Everything the engine knows about the stock Umineko Project scripts.
 *  Consult LICENSE file for licensing terms and copyright holders.
 *
 *  This is the one place to update when umineko-scripting changes. The rest
 *  of the engine only calls the functions below, and copes when they find
 *  nothing: a custom or future script loses a name, never breaks.
 *
 *  1. Config additions  -- extendUminekoConfig, the engine's injected menu.
 *  2. Screens           -- which stock label each menu waits under.
 *  3. Story position    -- the variables and aliases the script keeps.
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

class ScriptHandler;

// --- 1. Config additions ----------------------------------------------------

// Accepts a preprocessed, null-terminated script. Returns the number of added
// labels, or zero if the script does not have a supported Umineko Config menu.
uint32_t extendUminekoConfig(std::vector<uint8_t> &script, size_t length);

// --- 2. Screens -------------------------------------------------------------

// The stock script's screens, told apart by the label a button wait runs under.
// This only reads the script's own structure (umi_ftr.txt's label names); it
// changes nothing and needs nothing from the script. A label it does not know
// gives None, so a script revision that renames one only loses the name.
enum class UminekoScreen : uint8_t {
	None,
	Novel,
	Title,
	Episodes,
	TeaParty,
	UraTeaParty,
	Characters,
	Tips,
	PictureBox,
	MusicBox,
	Trophies,
	Settings,
	Save,
	Load,
	Backlog,
	GameMenu,
	ChapterJump,
	Minigame,
	FirstLaunch,
	FileCheck, // the startup report on game.hash (*full_verify)
};
UminekoScreen uminekoScreenForLabel(const char *label);
// A short upper-case name for the screen, as the performance panel shows it.
const char *uminekoScreenTag(UminekoScreen screen);
// Opening one of these means the player has left the story (the title and
// what is only reachable from it). Everything else, TIPS and Config included,
// also opens from the game menu mid-episode, so it leaves the story as it was.
bool uminekoScreenEndsStory(UminekoScreen screen);

// --- 3. Story position --------------------------------------------------------

// Whether the loaded script has the names section 3 reads. Callers check once
// and, if not, show only what the engine itself can see.
bool uminekoScriptRecognised(ScriptHandler &script);

struct UminekoStory {
	int episode{-1};          // 1-8 across both arcs, or -1 when unknown
	std::string episodeTitle; // "Episode 3: Banquet of the Golden Witch", translated
	std::string chapter;      // "Prologue", "Arrival at Niijima Airport", translated
	std::string chapterNumber; // "7", "OP", "TEA", "URA", as the script numbers it
};
// Read only, from the running script; any part it cannot find is left empty.
UminekoStory uminekoStoryPosition(ScriptHandler &script);
