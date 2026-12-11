/**
 *  Discord.cpp
 *  ONScripter-NEW
 *
 *  Discord Rich Presence: what the engine shows on the player's Discord card.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 *
 *  Everything about the card is here or in Support/DiscordPresence (the IPC
 *  client), so the feature can be left out of a change set as a unit. Outside
 *  these files it is reached only through one-line hooks:
 *
 *    Engine/Core/ONScripter.hpp     the "Discord Rich Presence" block
 *    Engine/Core/ONScripter.cpp     initDiscordPresence() in init,
 *                                   shutdownDiscordPresence() in ownDeinit
 *    Engine/Core/Command.cpp        noteDiscordPresenceScreen() in btnwait,
 *                                   updateDiscordPresence() on a caption change
 *    Engine/Core/CommandExt.cpp     discordPresenceSettingWritten() in operate_config
 *    Engine/Core/Event.cpp          serviceDiscordPresence() in the event loop
 *    Engine/Core/Loader.cpp,
 *    Engine/Core/CommandLine.cpp    --discord-app-id, --disable-discord-rich-presence
 *    Engine/Handlers/UminekoConfig  the Config toggle (spbtn 273/274, *onsc_d); the
 *                                   screens and story position it reads are shared
 *                                   with the performance panel and stay
 *    configure                      this file and Support/DiscordPresence.cpp
 */

#include "Engine/Core/ONScripter.hpp"
#include "Support/DiscordPresence.hpp"
#include "Support/SDLCompat.hpp"

#include <cstring>

namespace {

#ifdef ONS_DISCORD_PRESENCE_SUPPORTED
bool configValueDisablesDiscordPresence(const std::string &value) {
	return value == "false" || value == "0" || value == "off" || value == "no";
}

const char *presenceScreenName(UminekoScreen screen, bool inStory) {
	if (inStory) {
		// The second line, under the episode. Reading itself shows the chapter.
		switch (screen) {
			case UminekoScreen::Backlog: return "Message Browser";
			case UminekoScreen::GameMenu: return "In the game menu";
			case UminekoScreen::Tips: return "TIPS";
			case UminekoScreen::Characters: return "Characters";
			case UminekoScreen::Save: return "Saving";
			case UminekoScreen::Load: return "Loading";
			case UminekoScreen::Settings: return "In Config";
			case UminekoScreen::ChapterJump: return "Choosing a chapter";
			case UminekoScreen::Minigame: return "Solving a puzzle";
			default: return nullptr;
		}
	}
	// The first line, over the arc subtitle.
	switch (screen) {
		case UminekoScreen::Title: return "Main menu";
		case UminekoScreen::Episodes: return "Choosing an episode";
		case UminekoScreen::TeaParty: return "Tea Party";
		case UminekoScreen::UraTeaParty: return "????";
		case UminekoScreen::Characters: return "Characters";
		case UminekoScreen::Tips: return "TIPS";
		case UminekoScreen::PictureBox: return "Picture Box";
		case UminekoScreen::MusicBox: return "Music Box";
		case UminekoScreen::Trophies: return "Trophies";
		case UminekoScreen::Settings: return "Config";
		case UminekoScreen::Save: return "Saving";
		case UminekoScreen::Load: return "Loading";
		case UminekoScreen::FirstLaunch: return "Setting up";
		case UminekoScreen::FileCheck: return "Checking game files";
		default: return nullptr;
	}
}
#endif

} // namespace

void ONScripter::initDiscordPresence() {
#ifdef ONS_DISCORD_PRESENCE_SUPPORTED
	discordPresenceApplicationId.clear();
	discordPresenceUserEnabled = true;

	if (ons_cfg_options.contains("disable-discord-rich-presence"))
		return;

	auto userOpt = user_cfg_options.find("discord_presence");
	if (userOpt != user_cfg_options.end() && configValueDisablesDiscordPresence(userOpt->second))
		discordPresenceUserEnabled = false;

	std::string applicationId;
	auto opt = ons_cfg_options.find("discord-app-id");
	if (opt != ons_cfg_options.end())
		applicationId = opt->second;
	else if (const char *envAppId = onsSDLGetEnv("ONS_DISCORD_APP_ID"))
		applicationId = envAppId;
#ifdef ONS_DISCORD_APP_ID
	if (applicationId.empty())
		applicationId = ONS_DISCORD_APP_ID;
#endif

	if (applicationId.empty())
		return;

	discordPresenceApplicationId = applicationId;
	if (discordPresenceUserEnabled)
		setDiscordPresenceEnabled(true);
#endif
}

void ONScripter::setDiscordPresenceEnabled(bool enabled) {
#ifdef ONS_DISCORD_PRESENCE_SUPPORTED
	discordPresenceUserEnabled = enabled;

	if (!enabled) {
		discordPresence.shutdown();
		return;
	}

	if (ons_cfg_options.contains("disable-discord-rich-presence") || discordPresenceApplicationId.empty())
		return;

	if (!discordPresence.isEnabled())
		discordPresence.start(discordPresenceApplicationId);
	updateDiscordPresence();
#else
	(void)enabled;
#endif
}

void ONScripter::discordPresenceSettingWritten(const std::string &value) {
#ifdef ONS_DISCORD_PRESENCE_SUPPORTED
	setDiscordPresenceEnabled(!configValueDisablesDiscordPresence(value));
#else
	(void)value;
#endif
}

bool ONScripter::uminekoPresenceKnowsScript() {
	// Checked once: if this script lacks what the Umineko layer reads -- a custom
	// script, or a future revision -- the card shows only what the engine sees.
	if (uminekoPresenceChecked == 0) {
		uminekoPresenceChecked = uminekoScriptRecognised(script_h) ? 1 : -1;
		if (uminekoPresenceChecked < 0)
			sendToLog(LogLevel::Info, "Discord Rich Presence: not the stock Umineko script, showing only what the engine sees\n");
	}
	return uminekoPresenceChecked > 0;
}

void ONScripter::noteDiscordPresenceScreen(UminekoScreen screen, const char *label) {
#ifdef ONS_DISCORD_PRESENCE_SUPPORTED
	if (!uminekoPresenceKnowsScript()) {
		screen = UminekoScreen::None;
	} else if (screen == UminekoScreen::None && label && discordUnknownLabels.insert(label).second) {
		// A wait under a label the map does not know: shown generically, and
		// logged once so a renamed or new screen is easy to spot.
		sendToLog(LogLevel::Info, "Discord Rich Presence: no screen known for *%s, showing it generically\n", label);
	}
	if (screen == UminekoScreen::Novel)
		discordInStory = true;
	else if (uminekoScreenEndsStory(screen))
		discordInStory = false;
	discordScreen = screen;
	// Generic, from the engine alone: a script declares its novel click-wait to
	// the engine with gettab before waiting, so any script's reading is visible.
	discordNovelWait = gettab_flag;
	discordWaitSeen  = true;
	// Kept even while presence is off, so turning it on shows the right place.
	updateDiscordPresence(); // returns at once when off; sends only on a change
#else
	(void)screen;
	(void)label;
#endif
}

void ONScripter::updateDiscordPresence() {
#ifdef ONS_DISCORD_PRESENCE_SUPPORTED
	if (!discordPresenceUserEnabled || !discordPresence.isEnabled())
		return;

	DiscordPresence::Activity activity;
	activity.largeImage = "https://raw.githubusercontent.com/AbdullahTrees/ONScripter-NEW/master/Resources/Bundle/Images.xcassets/AppIcon-mac.appiconset/512x512.png";
	activity.largeText  = "Umineko Project";

	// The subtitle between the tildes, in whatever language the script set the
	// caption in. Matching the English titles left every translation stuck on
	// "Starting up": the Russian caption is "~Рондо ведьмы и рассудка~". A
	// caption without tildes is shown whole.
	const char *title = wm_title_string && wm_title_string[0] ? wm_title_string : DEFAULT_WM_TITLE;
	const char *open  = std::strchr(title, '~');
	const char *close = open ? std::strchr(open + 1, '~') : nullptr;
	if (close && close > open + 1)
		activity.state.assign(open, close + 1);
	else if (wm_title_string && wm_title_string[0] && std::strcmp(wm_title_string, DEFAULT_WM_TITLE) != 0)
		activity.state = wm_title_string; // a caption the script set, not the engine's name
	else
		activity.state = "~Starting up~";

	// What any script shows the engine: its novel click-wait, or another wait.
	// Used whenever the Umineko layer has no name for where the player is.
	const char *generic = discordWaitSeen ? (discordNovelWait ? "Reading" : "In a menu") : nullptr;

	// Script knowledge (labels, variables) lives in Engine/Handlers/UminekoConfig;
	// this only words and lays out the card, falling back to the generic line.
	const char *named = presenceScreenName(discordScreen, discordInStory);
	if (discordInStory) {
		const UminekoStory story = uminekoStoryPosition(script_h);
		activity.details = story.episodeTitle.empty() ? "Reading" : story.episodeTitle;
		if (named)
			activity.state = named;
		else if (discordScreen == UminekoScreen::None && generic && !discordNovelWait)
			activity.state = generic;
		else if (!story.chapter.empty())
			activity.state = story.chapter;
	} else if (named) {
		activity.details = named;
	} else if (discordScreen == UminekoScreen::None && generic) {
		activity.details = generic;
	}

	// Discord takes at most 128 characters a field; cut on a UTF-8 boundary.
	for (auto *field : {&activity.details, &activity.state}) {
		if (field->size() > 128) {
			size_t cut = 128;
			while (cut > 0 && (static_cast<unsigned char>((*field)[cut]) & 0xC0) == 0x80)
				cut--;
			field->resize(cut);
		}
	}

	discordPresence.update(activity);
#endif
}

void ONScripter::serviceDiscordPresence() {
#ifdef ONS_DISCORD_PRESENCE_SUPPORTED
	if (!discordPresenceUserEnabled)
		return;

	discordPresence.service();
#endif
}

void ONScripter::shutdownDiscordPresence() {
	discordPresence.shutdown();
}
