/**
 *  Event.cpp
 *  ONScripter-RU
 *
 *  Event handler core code.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Engine/Core/ONScripter.hpp"
#include "Engine/Components/Async.hpp"
#include "Engine/Components/Fonts.hpp"
#include "Engine/Components/Joystick.hpp"
#include "Engine/Components/Window.hpp"
#include "Engine/Layers/Media.hpp"

#ifdef LINUX
#include <sys/types.h>
#include <sys/wait.h>
#endif

#ifdef WIN32
#include <windows.h>
#endif

#ifdef DROID
#include "Support/Droid/DroidPerfBridge.hpp"
#endif

// Process and thread CPU accounting for the performance counter.
#if defined(DROID) || defined(LINUX) || defined(MACOSX) || defined(IOS)
#include <sys/resource.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <mutex>
#include <numeric>
#include <string>
#include <thread>

const uint32_t MAX_TOUCH_TAP_TIMESPAN{80};
const uint32_t MAX_TOUCH_SWIPE_TIMESPAN{300};
const int EVENT_QUEUE_IDLE_WAIT_MS{8};
const float MIN_AUTO_FPS{30.0f};
const float MAX_AUTO_FPS{360.0f};
#if defined(DROID)
// A visual novel gains nothing visible from a 120 or 144 Hz panel, and on a
// device running from a battery the difference is not free. Drive the scene at
// 60 at most; ONSActivity asks the panel to settle at the same rate, so the two
// agree and no frame is shown for an uneven number of refreshes.
const float DROID_MAX_AUTO_FPS{60.0f};
// How long to idle per iteration while Android holds the surface. Short enough
// that the resume is picked up without a visible delay, long enough that the
// loop costs nothing meanwhile.
const uint32_t DROID_BACKGROUND_IDLE_MS{50};
#endif
const uint64_t NANOS_PER_MILLISECOND{1000000ULL};
const uint64_t STALE_FRAME_BASELINE_NS{250ULL * NANOS_PER_MILLISECOND};
const uint64_t FPS_DISPLAY_UPDATE_INTERVAL_NS{250ULL * NANOS_PER_MILLISECOND};
const uint64_t MAX_FRAME_TAIL_COMPENSATION_NS{2ULL * NANOS_PER_MILLISECOND};
#if !defined(ONS_USE_SDL3)
const float TOUCH_ACTION_THRESHOLD_X = 0.1;
const float TOUCH_ACTION_THRESHOLD_Y = 0.15;
#endif

struct FramePacingTelemetry {
	uint64_t frames{0};
	uint64_t totalFrameNanos{0};
	uint64_t maxFrameNanos{0};
	uint64_t targetFrameNanos{0};
	uint64_t waitTargetNanos{0};
	uint64_t overshootFrames{0};
	uint64_t overshootNanos{0};
	uint64_t downtimePolls{0};
	uint64_t downtimeWorkPolls{0};
	uint64_t preciseSleepCalls{0};
	uint64_t coarseSleepCalls{0};
	uint64_t spinPolls{0};
	uint64_t idleWaits{0};
	uint64_t idleNanos{0};
	uint64_t fpsDisplaySamples{0};
	uint64_t fpsDisplayTotalFrameNanos{0};
	uint64_t fpsDisplayMaxFrameNanos{0};
	double lastFpsDisplayFrameMs{0};
	double lastFpsDisplayValue{0};
	double minFpsDisplayValue{0};
	double maxFpsDisplayValue{0};
};

static FramePacingTelemetry framePacingTelemetry;

static bool framePacingTelemetryEnabled() {
	const char *value = onsSDLGetEnv("ONS_SDL3_GPU_TELEMETRY");
	return value && *value && std::strcmp(value, "0") != 0;
}

/* **************************************** *
 * Performance counter
 *
 * Opt-in, and off unless --perf-overlay (or a perf-overlay line in ons.cfg)
 * asked for it. Everything below is inert otherwise: the sampling hangs off
 * the same fps_overlay_visible check the plain counter always used.
 * **************************************** */

// One sample per presented frame. 150 of them is two and a half seconds at 60
// fps -- long enough to still hold a stutter you noticed, short enough that the
// panel stays out of the way of the game.
const size_t PERF_HISTORY_SAMPLES{150};
const size_t PERF_BODY_LINES{4};

// Everything except the frame history is sampled on this slower cadence. Reading
// /proc costs a syscall and the pool census walks every pooled image; done per
// frame that would show up in the very numbers the panel exists to report.
const uint64_t PERF_SLOW_SAMPLE_INTERVAL_NS{500ULL * NANOS_PER_MILLISECOND};
// How long a named section keeps being shown after the script stops declaring
// it. The engine passes through gaps between waits constantly; without this
// the label would blink to SCRIPT and read as noise rather than state.
const uint64_t PERF_SECTION_HOLD_NS{600ULL * NANOS_PER_MILLISECOND};
#if defined(DROID)
// Android republishes the context every frame for its input layer.
constexpr bool ONS_DROID_PUBLISHES_INPUT_CONTEXT{true};
// Android draws the panel as a view above the surface; see PerfOverlayView.java.
constexpr bool PERF_OVERLAY_DRAWN_BY_ENGINE{false};
#else
constexpr bool ONS_DROID_PUBLISHES_INPUT_CONTEXT{false};
constexpr bool PERF_OVERLAY_DRAWN_BY_ENGINE{true};
#endif

struct PerfOverlayState {
	std::array<float, PERF_HISTORY_SAMPLES> frameMs{};
	size_t samplesWritten{0};

	std::array<std::string, PERF_BODY_LINES> bodyLines;

	// What the script is currently waiting for, and a colour for it. Kept apart
	// from the numbers above because it answers a different question: not how
	// fast the engine is going, but where in the game it is.
	std::string sectionLabel;
	uchar3 sectionColor{0xff, 0xff, 0xff};
	uint64_t sectionSeenNanos{0};
	// Where the script is: the label it is running, which any script has, led
	// by the episode and chapter numbers when the stock Umineko script says so.
	std::string positionLine;

	uint64_t lastSlowSampleNanos{0};
	uint64_t lastProcessCpuNanos{0};
	uint64_t lastThreadCpuNanos{0};
	// Negative means the platform does not hand this out cheaply; the panel
	// prints "n/a" rather than a zero that would read as a measurement.
	double processCpuPercent{-1.0};
	double threadCpuPercent{-1.0};
	int64_t residentKb{-1};

	size_t liveImages{0};
	size_t liveTextureKb{0};
	size_t pooledImages{0};
	size_t pooledKb{0};

	unsigned cores{0};

	void push(double ms) {
		frameMs[samplesWritten % PERF_HISTORY_SAMPLES] = static_cast<float>(ms);
		++samplesWritten;
	}

	size_t filled() const {
		return std::min(samplesWritten, PERF_HISTORY_SAMPLES);
	}

	// Oldest first, so the graph reads left to right like every other one.
	float sampleAt(size_t index) const {
		const size_t oldest = samplesWritten > PERF_HISTORY_SAMPLES
		                          ? samplesWritten % PERF_HISTORY_SAMPLES
		                          : 0;
		return frameMs[(oldest + index) % PERF_HISTORY_SAMPLES];
	}
};

static PerfOverlayState perfOverlay;

/**
 * Process CPU time consumed so far, in nanoseconds, or 0 where the platform
 * does not offer it.
 *
 * Summed across threads, so a fully busy quad core reports four seconds per
 * elapsed second. That is the top(1) convention, and the one the numbers in
 * dumpsys and in Resources/Docs/Android.md are already quoted in, so the panel
 * can be compared against them directly.
 */
static uint64_t perfProcessCpuNanos() {
#if defined(WIN32)
	FILETIME creation, exit, kernel, user;
	if (!GetProcessTimes(GetCurrentProcess(), &creation, &exit, &kernel, &user))
		return 0;
	auto toNanos = [](const FILETIME &ft) {
		ULARGE_INTEGER value;
		value.LowPart  = ft.dwLowDateTime;
		value.HighPart = ft.dwHighDateTime;
		return static_cast<uint64_t>(value.QuadPart) * 100; // 100 ns ticks
	};
	return toNanos(kernel) + toNanos(user);
#elif defined(DROID) || defined(LINUX) || defined(MACOSX) || defined(IOS)
	rusage usage{};
	if (getrusage(RUSAGE_SELF, &usage) != 0)
		return 0;
	auto toNanos = [](const timeval &tv) {
		return static_cast<uint64_t>(tv.tv_sec) * 1000000000ULL +
		       static_cast<uint64_t>(tv.tv_usec) * 1000ULL;
	};
	return toNanos(usage.ru_utime) + toNanos(usage.ru_stime);
#else
	return 0;
#endif
}

/**
 * CPU time consumed by the calling thread, in nanoseconds.
 *
 * This is the engine main loop, and it is the number that made the background
 * spin obvious: a loop that is waiting costs nothing here, a loop that is
 * polling reads close to 100 per cent whatever the rest of the process does.
 */
static uint64_t perfThreadCpuNanos() {
#if defined(WIN32)
	FILETIME creation, exit, kernel, user;
	if (!GetThreadTimes(GetCurrentThread(), &creation, &exit, &kernel, &user))
		return 0;
	auto toNanos = [](const FILETIME &ft) {
		ULARGE_INTEGER value;
		value.LowPart  = ft.dwLowDateTime;
		value.HighPart = ft.dwHighDateTime;
		return static_cast<uint64_t>(value.QuadPart) * 100;
	};
	return toNanos(kernel) + toNanos(user);
#elif defined(CLOCK_THREAD_CPUTIME_ID)
	timespec ts{};
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0)
		return 0;
	return static_cast<uint64_t>(ts.tv_sec) * 1000000000ULL + static_cast<uint64_t>(ts.tv_nsec);
#else
	return 0;
#endif
}

/**
 * Resident set size in KB, or -1 where it cannot be had cheaply.
 *
 * Only the /proc platforms are covered. Windows would want psapi linked and
 * macOS would want the Mach headers, and neither is worth a link-time surprise
 * on a target this change cannot be tested on -- both have a task manager that
 * answers the same question. Android, which is what the counter is for, is
 * covered.
 */
static int64_t perfResidentKb() {
#if defined(DROID) || defined(LINUX)
	std::FILE *statm = std::fopen("/proc/self/statm", "r");
	if (!statm)
		return -1;
	unsigned long long totalPages = 0, residentPages = 0;
	const int parsed = std::fscanf(statm, "%llu %llu", &totalPages, &residentPages);
	std::fclose(statm);
	if (parsed != 2)
		return -1;
	const long pageSize = sysconf(_SC_PAGESIZE);
	if (pageSize <= 0)
		return -1;
	return static_cast<int64_t>(residentPages) * pageSize / 1024;
#else
	return -1;
#endif
}

// Formats a KB count the way the panel wants it, or "n/a" for an absent value.
static std::string perfFormatKb(int64_t kilobytes) {
	if (kilobytes < 0)
		return "n/a";
	char buffer[32];
	std::snprintf(buffer, sizeof(buffer), "%.0f MB", static_cast<double>(kilobytes) / 1024.0);
	return buffer;
}

/**
 * Names the input context the script is waiting in.
 *
 * The get*_flag set is the script declaring which keys a particular wait
 * accepts, and wh.txt raises each of these in exactly one place, so they name
 * the screen rather than merely hint at it:
 *   getmclick -> *log_button_loop   (the backlog)
 *   getpage   -> the backlog, the music box and the trophy list
 *   gettab    -> *text_cwlp         (the novel's own click-wait)
 *
 * Checked most specific first: the backlog raises getpage as well.
 *
 * When no wait is declared the engine is between waits, so the label falls back
 * to event_mode, which distinguishes running script from waiting on a timer.
 */
static const char *perfSectionName(int context, const char *screen, uchar3 &color) {
	// Most specific first: the backlog raises the paged flag as well.
	if (context & ONScripter::InputContextSettings) {
		color = {0xff, 0x90, 0xc0}; // pink
		return "SETTINGS";
	}
	// A menu whose stock label is known is named outright: TIPS, not SCROLLABLE.
	if ((context & ONScripter::InputContextMenu) && screen &&
	    !(context & (ONScripter::InputContextBacklog | ONScripter::InputContextNovel))) {
		color = {0xc0, 0xa0, 0xff}; // violet
		return screen;
	}
	if (context & ONScripter::InputContextBacklog) {
		color = {0xff, 0xc0, 0x40}; // amber
		return "BACKLOG";
	}
	if (context & ONScripter::InputContextPaged) {
		color = {0x60, 0xd0, 0xff}; // cyan
		return "SCROLLABLE";
	}
	if (context & ONScripter::InputContextNovel) {
		color = {0x80, 0xe0, 0x80}; // green
		return "NOVEL";
	}
	if (context & ONScripter::InputContextMenu) {
		color = {0xc0, 0xa0, 0xff}; // violet
		return "MENU";
	}
	if (context & ONScripter::InputContextText) {
		color = {0xa0, 0xd0, 0xa0};
		return "TEXT";
	}
	return nullptr; // nothing declared; the caller decides what to show
}

/**
 * Records the section for the panel, holding the last named one briefly.
 *
 * Called every frame rather than on the panel's own cadence. The script spends
 * a good part of its time between waits with nothing declared, so sampling this
 * four times a second lands in those gaps often enough to be misleading -- the
 * first version of this read SCRIPT while a menu was plainly on screen.
 */
static void perfNoteSection(int context, const char *screen, uint64_t nowNanos) {
	uchar3 color{0xff, 0xff, 0xff};
	if (const char *name = perfSectionName(context, screen, color)) {
		perfOverlay.sectionLabel     = name;
		perfOverlay.sectionColor     = color;
		perfOverlay.sectionSeenNanos = nowNanos;
		return;
	}

	if (perfOverlay.sectionSeenNanos != 0 &&
	    nowNanos - perfOverlay.sectionSeenNanos < PERF_SECTION_HOLD_NS)
		return; // still inside the hold; keep showing what it was

	perfOverlay.sectionLabel = (context & ONScripter::InputContextBusy) ? "WAIT" : "SCRIPT";
	perfOverlay.sectionColor = {0x90, 0x90, 0x90};
}

static std::string perfFormatPercent(double percent) {
	if (percent < 0.0)
		return "n/a";
	char buffer[32];
	std::snprintf(buffer, sizeof(buffer), "%.0f %%", percent);
	return buffer;
}

enum {
	ONS_MUSIC_EVENT,
	ONS_SEQMUSIC_EVENT,
};

static Direction getDirection(SDL_Scancode code) {
	switch (code) {
		case SDL_SCANCODE_RIGHT:
		case SDL_SCANCODE_KP_6:
			return Direction::RIGHT;
		case SDL_SCANCODE_UP:
		case SDL_SCANCODE_KP_8:
			return Direction::UP;
		case SDL_SCANCODE_DOWN:
		case SDL_SCANCODE_KP_2:
			return Direction::DOWN;
		default:
			return Direction::LEFT;
	}
}

extern bool ext_music_play_once_flag;
bool ext_music_play_once_flag = false;

/* **************************************** *
 * Callback functions
 * **************************************** */

extern "C" void musicFinishCallback();
void seqmusicCallback(int sig);
extern "C" void waveCallback(int channel);

extern "C" void musicFinishCallback() {
	SDL_Event event;
	event.type      = SDL_USEREVENT;
	event.user.code = ONS_MUSIC_EVENT;
	SDL_PushEvent(&event);
}

void seqmusicCallback(int /*sig*/) {
#ifdef LINUX
	int status;
	wait(&status);
#endif
	if (!ext_music_play_once_flag) {
		SDL_Event event;
		event.type      = SDL_USEREVENT;
		event.user.code = ONS_SEQMUSIC_EVENT;
		SDL_PushEvent(&event);
	}
}

extern "C" void waveCallback(int channel) {
	SDL_Event event;
	event.type      = ONS_CHUNK_EVENT;
	event.user.code = channel;
	SDL_PushEvent(&event);
}

void ONScripter::flushEventSub(SDL_Event &event) {
	//event related to streaming media
	if (event.user.code == ONS_MUSIC_EVENT && event.type == SDL_USEREVENT) {
		sendToLog(LogLevel::Info, "Music: %s finished, %s\n", music_file_name ? music_file_name : "track",
		          music_play_loop_flag || (cd_play_loop_flag && !cdaudio_flag) ? "restarting" : "stopping");
		if (music_play_loop_flag ||
		    (cd_play_loop_flag && !cdaudio_flag)) {
			stopBGM(true);
			if (music_file_name)
				playSoundThreaded(music_file_name, SOUND_MUSIC, true);
			else
				playCDAudio();
		} else {
			stopBGM(false);
		}
	} else if (event.user.code == ONS_SEQMUSIC_EVENT && event.type == SDL_USEREVENT) {
		ext_music_play_once_flag = !seqmusic_play_loop_flag;
		Mix_FreeMusic(seqmusic_info);
		playSequencedMusic(seqmusic_play_loop_flag);
	} else if (event.type == ONS_CHUNK_EVENT) { // for processing btntime2 and automode correctly
		uint32_t ch = event.user.code;
		if (wave_sample[ch]) {
			if (ch >= ONS_MIX_CHANNELS || !channel_preloaded[ch]) {
				//don't free preloaded channels
				wave_sample[ch] = nullptr;
			}
			if (ch == MIX_LOOPBGM_CHANNEL0 &&
			    loop_bgm_name[1] &&
			    wave_sample[MIX_LOOPBGM_CHANNEL1])
				Mix_PlayChannel(MIX_LOOPBGM_CHANNEL1,
				                wave_sample[MIX_LOOPBGM_CHANNEL1]->chunk, -1);
			if (ch == 0 && bgmdownmode_flag)
				setCurMusicVolume(music_volume);
		}
	}
}

static std::atomic<bool> eventsArrived{false};
static SDL_SpinLock fetchedEventQueueLock{0};

void ONScripter::flushEvent() {
	SDL_Event event{};

	while (!localEventQueue.empty() || updateEventQueue()) {
		event = localEventQueue.back();
		localEventQueue.pop_back();
		flushEventSub(event);
	}
	// A release may have been among what was thrown away.
	heldAction = {};
}

static uint64_t highResolutionTicksNanos() {
	return WorkSchedule::now();
}

void ONScripter::handleSDLEvents() {
	updateEventQueue();
	repeatHeldAction();
	steerPadPointer();

	// Process some checks before returning from runEventLoop (at least automode/voicewait related)
	SDL_Event event{};
	event.type      = ONS_UPKEEP_EVENT;
	event.user.code = -1;
	localEventQueue.emplace_front(event);

	// Make sure we return from runEventLoop when we run out of events
	event           = SDL_Event{};
	event.type      = ONS_EVENT_BATCH_END;
	event.user.code = -1;
	localEventQueue.emplace_front(event);

	runEventLoop();

	while (takeEventsOut(ONS_EVENT_BATCH_END))
		;
	while (takeEventsOut(ONS_UPKEEP_EVENT))
		;
}

void ONScripter::repeatHeldAction() {
	// The engine's side of a held action: whatever sent it, a controller
	// stick, a D-pad, a gesture, reports only the press and the release. The
	// backlog and the menus move once per press, so while a repeating action
	// is held it is performed again, sooner each time, as a held key is in
	// other games. The script sees the same presses a quick tapper would make.
	constexpr uint64_t StartIntervalNanos = 150'000'000;
	constexpr uint64_t MinIntervalNanos   = 40'000'000;

	if (heldAction.action == InputAction::None)
		return;
	uint64_t now = highResolutionTicksNanos();
	// Only while waiting on a menu or the backlog: while reading, Right can
	// advance the text, and a held stick must not race through the story.
	// The timing carries on meanwhile, since the script leaves the button
	// wait briefly after every press it handles.
	if (now < heldAction.nextNanos)
		return;
	// event_mode belongs to whichever handler is running; a button wait is a
	// handler of its own, so ask them all.
	bool waitingForButton = event_mode & WAIT_BUTTON_MODE;
	{
		Lock lock(&registeredCRActions);
		for (const auto &action : registeredCRActions)
			waitingForButton |= (action->eventMode() & WAIT_BUTTON_MODE) != 0;
	}
	if (!waitingForButton)
		return;

	SDL_Event press{};
	press.type       = ONS_ACTION_EVENT;
	press.user.code  = static_cast<int>(heldAction.action);
	press.user.data1 = reinterpret_cast<void *>(1);
	press.user.data2 = reinterpret_cast<void *>(static_cast<uintptr_t>(ActionOrigin::Repeat));
	localEventQueue.emplace_front(press);
	press.user.data1 = nullptr;
	localEventQueue.emplace_front(press);

	// A stick repeats at half a button's rate.
	const uint64_t scale = heldAction.fromStick ? 2 : 1;
	if (heldAction.intervalNanos == 0)
		heldAction.intervalNanos = StartIntervalNanos * scale;
	heldAction.nextNanos     = now + heldAction.intervalNanos;
	heldAction.intervalNanos = std::max(MinIntervalNanos * scale, heldAction.intervalNanos * 17 / 20);
}

bool ONScripter::takeEventsOut(uint32_t type) {
	auto it = localEventQueue.begin();
	bool has{false};
	while (it != localEventQueue.end()) {
		if (it->type == type) {
			it  = localEventQueue.erase(it);
			has = true;
		} else
			++it;
	}

	return has;
}

bool ONScripter::updateEventQueue() {
	if (!eventsArrived.load(std::memory_order_acquire))
		return false;

	SDL_AtomicLock(&fetchedEventQueueLock);
	if (fetchedEventQueue.empty()) {
		eventsArrived.store(false, std::memory_order_release);
		SDL_AtomicUnlock(&fetchedEventQueueLock);
		return false;
	}

	while (!fetchedEventQueue.empty()) {
		localEventQueue.emplace_front(fetchedEventQueue.back());
		fetchedEventQueue.pop_back();
	}

	eventsArrived.store(false, std::memory_order_release);
	SDL_AtomicUnlock(&fetchedEventQueueLock);
	return true;
}

void ONScripter::fetchEventsToQueue() {
	uint32_t lastTimeStamp{0};

	auto pushEvent = [this](const SDL_Event &event) {
		SDL_AtomicLock(&fetchedEventQueueLock);
		fetchedEventQueue.emplace_front(event);
		eventsArrived.store(true, std::memory_order_release);
		SDL_AtomicUnlock(&fetchedEventQueueLock);
		mainThreadWork.notify();
	};

	auto pushFingerEvents = [this, &lastTimeStamp, pushEvent](bool force = false) {
		for (size_t i = 0; i < 2; ++i) {
			if (fingerEventActive[i]) {
				auto &fingerEvent = fingerEvents[i];
				//sendToLog(LogLevel::Error, "Pushing finger event %s force %d at %d by %d, current %d\n",
				//			fingerEvent.type == SDL_FINGERUP ? "up" : "down", force,
				//			fingerEvent.common.timestamp, lastTimeStamp, SDL_GetTicks());
				if (force || onsEventTimestampMs(fingerEvent) + MAX_TOUCH_TAP_TIMESPAN <
				                 (lastTimeStamp == 0 ? (lastTimeStamp = static_cast<uint32_t>(SDL_GetTicks())) : lastTimeStamp)) {
					pushEvent(fingerEvent);
					fingerEventActive[i] = false;
				}
			}
		}
	};

	SDL_Event event{};
	SDL_Event tmp_event{};

	// Take the next event, parking this thread when there is nothing to take.
	//
	// SDL_WaitEventTimeout is the natural way to write that and is what every
	// other platform gets, but on Android it does not block -- it polls. The
	// thread reported sixteen voluntary context switches in five seconds, none
	// of them a wait, while burning a full core with the game sitting still on
	// the title screen. Polling and sleeping by hand costs the same 8ms of
	// latency and actually yields the CPU.
	auto nextEvent = [](SDL_Event *e) -> bool {
#if defined(MACOSX) || defined(IOS)
		// Cocoa events are pumped by the main loop. Waiting or polling here
		// would also pump AppKit from this worker thread.
		if (SDL_PeepEvents(e, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) > 0)
			return true;
		SDL_Delay(EVENT_QUEUE_IDLE_WAIT_MS);
		return false;
#elif defined(DROID)
		if (SDL_PollEvent(e))
			return true;
		SDL_Delay(EVENT_QUEUE_IDLE_WAIT_MS);
		return false;
#else
		return SDL_WaitEventTimeout(e, EVENT_QUEUE_IDLE_WAIT_MS) != 0;
#endif
	};

	while (nextEvent(&event)) {
		// ignore continuous SDL_MOUSEMOTION
		while (event.type == SDL_MOUSEMOTION) {
			if (SDL_PeepEvents(&tmp_event, 1, SDL_PEEKEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) == 0)
				break;
			if (tmp_event.type != SDL_MOUSEMOTION)
				break;
			SDL_PeepEvents(&tmp_event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT);
			event = tmp_event;
		}

		// group finger events
		bool queueEmpty{false};
		while (event.type == SDL_FINGERDOWN || event.type == SDL_FINGERUP) {
			const size_t fingerIndex = event.type == SDL_FINGERUP ? 1 : 0;
			auto &finger             = fingerEvents[fingerIndex];
			bool &fingerActive       = fingerEventActive[fingerIndex];
			//sendToLog(LogLevel::Error, "Found finger %s event %d from %lld (%f, %f, %f, %f, %f) current %d has %d fingers\n",
			//			event.type == SDL_FINGERUP ? "up" : "down",
			//			event->common.timestamp, event->tfinger.touchId, event->tfinger.x, event->tfinger.y,
			//			event->tfinger.dx, event->tfinger.dy, event->tfinger.pressure,
			//			fingerActive ? finger.common.timestamp : -1, fingerActive ? (uint32_t)onsTouchFingerId(finger.tfinger) : 0);
			if (fingerActive && onsEventTimestampMs(finger) + MAX_TOUCH_TAP_TIMESPAN >= onsEventTimestampMs(event)) {
				onsTouchFingerId(finger.tfinger)++;
			} else {
				if (fingerActive)
					pushFingerEvents(true);
				finger = event;
				fingerActive = true;
				onsTouchFingerId(finger.tfinger) = 1;
			}

			if (SDL_PeepEvents(&event, 1, SDL_GETEVENT, SDL_FIRSTEVENT, SDL_LASTEVENT) <= 0) {
				queueEmpty = true;
				break;
			}
		}

		if (!queueEmpty) {
			//sendToLog(LogLevel::Error, "Updating from %d last timestamp with %d current %d\n",
			//			event->type, event->common.timestamp, SDL_GetTicks());
			lastTimeStamp = onsEventTimestampMs(event);
			pushEvent(event);
		}
	}

	pushFingerEvents();
}

float ONScripter::effectiveRefreshRate() const {
	if (force_fps_override && game_fps > 0)
		return static_cast<float>(game_fps);

	float detected_fps = window.currentDisplayRefreshRate();
	if (detected_fps >= MIN_AUTO_FPS && detected_fps <= MAX_AUTO_FPS)
#if defined(DROID)
		return std::min(detected_fps, DROID_MAX_AUTO_FPS);
#else
		return detected_fps;
#endif

	if (game_fps > 0)
		return static_cast<float>(game_fps);
	return DEFAULT_FPS;
}

double ONScripter::currentScriptFrameDeltaScale() const {
	const int authoredFps = game_fps > 0 ? game_fps : DEFAULT_FPS;
	if (current_game_state_advance_nanos == 0 || authoredFps <= 0)
		return 1.0;

	return static_cast<double>(current_game_state_advance_nanos) *
	       static_cast<double>(authoredFps) / 1000000000.0;
}

void ONScripter::toggleFpsOverlay() {
	// The toggle only reaches an overlay the configuration asked for. Without
	// that there is nothing to show and no sampling running to show it from.
	if (!perf_overlay_enabled) {
		sendToLog(LogLevel::Info, "FPS overlay is off; enable it with --perf-overlay or a perf-overlay line in ons.cfg\n");
		return;
	}

	fps_overlay_visible          = !fps_overlay_visible;
	fps_overlay_dirty            = true;
	fps_overlay_refresh_required = true;

	if (fps_overlay_text.empty())
		fps_overlay_text = "FPS --.-";

#if defined(DROID)
	// Turning it on needs nothing here: the next panel update publishes. Turning
	// it off stops those updates, so the view has to be told directly.
	if (!fps_overlay_visible)
		droidPerfHide();
#endif

	sendToLog(LogLevel::Info, "turned %s FPS overlay\n", fps_overlay_visible ? "on" : "off");
}

/**
 * Takes one frame of samples and, four times a second, rebuilds the panel text.
 *
 * averageFrameMs is the smoothed value the headline fps is derived from, so the
 * number does not flicker. lastFrameMs is the frame that just went out, unsmoothed,
 * because a graph that averages away spikes is a graph that hides the only thing
 * worth looking at.
 */
void ONScripter::updateFpsCounter(double averageFrameMs, double lastFrameMs) {
	if (averageFrameMs <= 0.0)
		return;

	displayed_fps = 1000.0 / averageFrameMs;

	if (!perf_overlay_enabled) {
		// Plain counter: the headline only, and none of the sampling below.
		static uint64_t lastPlainUpdateNanos = 0;
		const uint64_t plainNowNanos         = highResolutionTicksNanos();
		if (!fps_overlay_text.empty() &&
		    plainNowNanos - lastPlainUpdateNanos < FPS_DISPLAY_UPDATE_INTERVAL_NS)
			return;
		lastPlainUpdateNanos = plainNowNanos;

		char label[32];
		std::snprintf(label, sizeof(label), "FPS %.1f", displayed_fps);
		if (fps_overlay_text != label) {
			fps_overlay_text  = label;
			fps_overlay_dirty = true;
		}
		return;
	}

	perfOverlay.push(lastFrameMs > 0.0 ? lastFrameMs : averageFrameMs);

	const uint64_t nowNanos = highResolutionTicksNanos();

	// The costly samples run on their own, slower cadence.
	if (perfOverlay.lastSlowSampleNanos == 0 ||
	    nowNanos - perfOverlay.lastSlowSampleNanos >= PERF_SLOW_SAMPLE_INTERVAL_NS) {
		const uint64_t elapsedNanos = nowNanos - perfOverlay.lastSlowSampleNanos;
		const uint64_t processNanos = perfProcessCpuNanos();
		const uint64_t threadNanos  = perfThreadCpuNanos();

		if (perfOverlay.lastSlowSampleNanos != 0 && elapsedNanos > 0) {
			if (processNanos > 0 && processNanos >= perfOverlay.lastProcessCpuNanos)
				perfOverlay.processCpuPercent =
				    static_cast<double>(processNanos - perfOverlay.lastProcessCpuNanos) * 100.0 /
				    static_cast<double>(elapsedNanos);
			if (threadNanos > 0 && threadNanos >= perfOverlay.lastThreadCpuNanos)
				perfOverlay.threadCpuPercent =
				    static_cast<double>(threadNanos - perfOverlay.lastThreadCpuNanos) * 100.0 /
				    static_cast<double>(elapsedNanos);
		}

		perfOverlay.lastProcessCpuNanos = processNanos;
		perfOverlay.lastThreadCpuNanos  = threadNanos;
		perfOverlay.lastSlowSampleNanos = nowNanos;
		perfOverlay.residentKb          = perfResidentKb();
		if (perfOverlay.cores == 0)
			perfOverlay.cores = std::thread::hardware_concurrency();

#if defined(ONS_USE_SDL3)
		// What the engine itself is holding, as opposed to what dumpsys attributes
		// to the process. The gap between the two is the driver allocation the
		// Android backlog is still trying to account for.
		size_t images = 0, textureBytes = 0, pixelBytes = 0;
		GPU_GetLiveImageMemory(images, textureBytes, pixelBytes);
		perfOverlay.liveImages    = images;
		perfOverlay.liveTextureKb = (textureBytes + pixelBytes) / 1024;
#endif
		const auto pooled        = gpu.pooledImageCensus();
		perfOverlay.pooledImages = pooled.images;
		perfOverlay.pooledKb     = pooled.bytes / 1024;
	}

	static uint64_t lastOverlayUpdateNanos = 0;
	if (lastOverlayUpdateNanos != 0 &&
	    nowNanos - lastOverlayUpdateNanos < FPS_DISPLAY_UPDATE_INTERVAL_NS)
		return;
	lastOverlayUpdateNanos = nowNanos;

	// Best and worst frame across the whole history, which is what the low and
	// high figures report -- an average would never show the frame that hitched.
	double bestMs = 0.0, worstMs = 0.0;
	for (size_t i = 0, count = perfOverlay.filled(); i < count; ++i) {
		const double ms = perfOverlay.sampleAt(i);
		if (ms <= 0.0)
			continue;
		if (bestMs == 0.0 || ms < bestMs)
			bestMs = ms;
		if (ms > worstMs)
			worstMs = ms;
	}

	const double targetMs = 1000.0 / std::max(1.0f, effectiveRefreshRate());

	char buffer[192];
	std::snprintf(buffer, sizeof(buffer), "FPS %.1f   low %.1f   high %.1f",
	              displayed_fps,
	              worstMs > 0.0 ? 1000.0 / worstMs : 0.0,
	              bestMs > 0.0 ? 1000.0 / bestMs : 0.0);
	fps_overlay_text = buffer;

	std::snprintf(buffer, sizeof(buffer), "FRAME %.1f ms   worst %.1f ms   target %.1f ms",
	              averageFrameMs, worstMs, targetMs);
	perfOverlay.bodyLines[0] = buffer;

	std::snprintf(buffer, sizeof(buffer), "CPU %s   loop %s   %u cores",
	              perfFormatPercent(perfOverlay.processCpuPercent).c_str(),
	              perfFormatPercent(perfOverlay.threadCpuPercent).c_str(),
	              perfOverlay.cores);
	perfOverlay.bodyLines[1] = buffer;

	std::snprintf(buffer, sizeof(buffer), "RSS %s   GPU %s",
	              perfFormatKb(perfOverlay.residentKb).c_str(),
	              perfFormatKb(static_cast<int64_t>(perfOverlay.liveTextureKb)).c_str());
	perfOverlay.bodyLines[2] = buffer;

	std::snprintf(buffer, sizeof(buffer), "IMG %llu live   POOL %llu img %s",
	              static_cast<unsigned long long>(perfOverlay.liveImages),
	              static_cast<unsigned long long>(perfOverlay.pooledImages),
	              perfFormatKb(static_cast<int64_t>(perfOverlay.pooledKb)).c_str());
	perfOverlay.bodyLines[3] = buffer;

	{
		std::string position;
		const UminekoStory story = uminekoStoryPosition(script_h);
		if (story.episode > 0)
			position = "EP " + std::to_string(story.episode);
		if (!story.chapterNumber.empty())
			position += (position.empty() ? "CH " : "  CH ") + story.chapterNumber;
		const char *current    = script_h.getCurrent(); // null until the script starts
		const LabelInfo *label = current ? script_h.getLabelByAddress(current) : nullptr;
		if (label && label->name) {
			if (!position.empty())
				position += "  ";
			position += '*';
			position += label->name;
		}
		// The panel is sized for the widest numbers row; a long label is cut.
		constexpr size_t PositionChars = 44;
		if (position.size() > PositionChars)
			position.resize(PositionChars);
		perfOverlay.positionLine = std::move(position);
	}

	fps_overlay_dirty = true;

#if defined(DROID)
	// Hand the Java panel everything it draws, on the cadence the engine-side
	// texture would have been rebuilt at.
	{
		std::vector<std::string> lines{fps_overlay_text};
		lines.insert(lines.end(), perfOverlay.bodyLines.begin(), perfOverlay.bodyLines.end());
		lines.push_back(perfOverlay.sectionLabel);
		lines.push_back(perfOverlay.positionLine);
		const uint32_t sectionColor = (static_cast<uint32_t>(perfOverlay.sectionColor.x) << 16) |
		                              (static_cast<uint32_t>(perfOverlay.sectionColor.y) << 8) |
		                              static_cast<uint32_t>(perfOverlay.sectionColor.z);
		std::vector<float> frames(perfOverlay.filled());
		for (size_t i = 0; i < frames.size(); ++i)
			frames[i] = perfOverlay.sampleAt(i);
		droidPerfPublish(std::move(lines), sectionColor, static_cast<float>(targetMs), std::move(frames));
	}
#endif
}

void ONScripter::printFramePacingTelemetry() const {
	if (!framePacingTelemetryEnabled() || framePacingTelemetry.frames == 0)
		return;

	const double averageFrameMs = static_cast<double>(framePacingTelemetry.totalFrameNanos) /
	                              static_cast<double>(framePacingTelemetry.frames) /
	                              static_cast<double>(NANOS_PER_MILLISECOND);
	const double maxFrameMs = static_cast<double>(framePacingTelemetry.maxFrameNanos) /
	                          static_cast<double>(NANOS_PER_MILLISECOND);
	const double targetFrameMs = static_cast<double>(framePacingTelemetry.targetFrameNanos) /
	                             static_cast<double>(NANOS_PER_MILLISECOND);
	const double waitTargetMs = static_cast<double>(framePacingTelemetry.waitTargetNanos) /
	                            static_cast<double>(NANOS_PER_MILLISECOND);
	const double fpsDisplayAverageFrameMs = framePacingTelemetry.fpsDisplaySamples
	                                            ? static_cast<double>(framePacingTelemetry.fpsDisplayTotalFrameNanos) /
	                                                  static_cast<double>(framePacingTelemetry.fpsDisplaySamples) /
	                                                  static_cast<double>(NANOS_PER_MILLISECOND)
	                                            : 0.0;
	const double fpsDisplayMaxFrameMs = static_cast<double>(framePacingTelemetry.fpsDisplayMaxFrameNanos) /
	                                    static_cast<double>(NANOS_PER_MILLISECOND);
	std::printf("Frame pacing telemetry: frames=%llu average_frame_ms=%.3f max_frame_ms=%.3f "
	            "target_frame_ms=%.3f wait_target_ms=%.3f overshoot_frames=%llu overshoot_ms=%.3f "
	            "downtime_polls=%llu downtime_work_polls=%llu precise_sleep_calls=%llu "
	            "coarse_sleep_calls=%llu spin_polls=%llu fps_display_samples=%llu "
	            "fps_display_average_frame_ms=%.3f fps_display_max_frame_ms=%.3f "
	            "last_fps_display_frame_ms=%.3f last_fps_display_value=%.3f "
	            "min_fps_display_value=%.3f max_fps_display_value=%.3f "
	            "idle_waits=%llu idle_ms=%.3f\n",
	            static_cast<unsigned long long>(framePacingTelemetry.frames),
	            averageFrameMs,
	            maxFrameMs,
	            targetFrameMs,
	            waitTargetMs,
	            static_cast<unsigned long long>(framePacingTelemetry.overshootFrames),
	            static_cast<double>(framePacingTelemetry.overshootNanos) /
	                static_cast<double>(NANOS_PER_MILLISECOND),
	            static_cast<unsigned long long>(framePacingTelemetry.downtimePolls),
	            static_cast<unsigned long long>(framePacingTelemetry.downtimeWorkPolls),
	            static_cast<unsigned long long>(framePacingTelemetry.preciseSleepCalls),
	            static_cast<unsigned long long>(framePacingTelemetry.coarseSleepCalls),
	            static_cast<unsigned long long>(framePacingTelemetry.spinPolls),
	            static_cast<unsigned long long>(framePacingTelemetry.fpsDisplaySamples),
	            fpsDisplayAverageFrameMs,
	            fpsDisplayMaxFrameMs,
	            framePacingTelemetry.lastFpsDisplayFrameMs,
	            framePacingTelemetry.lastFpsDisplayValue,
	            framePacingTelemetry.minFpsDisplayValue,
	            framePacingTelemetry.maxFpsDisplayValue,
	            static_cast<unsigned long long>(framePacingTelemetry.idleWaits),
	            static_cast<double>(framePacingTelemetry.idleNanos) / NANOS_PER_MILLISECOND);
}

/**
 * Draws the counter into its own cached texture and blits that to the screen.
 *
 * The texture is rebuilt only when the text changes, which is four times a
 * second. That matters more than it looks: a counter that costs a text layout
 * and a few hundred rectangles every frame changes the frame time it is there to
 * report. The graph still shows every frame, because the history is sampled per
 * frame and only drawn on the slower cadence.
 */
void ONScripter::drawFpsOverlay() {
	if (!fps_overlay_visible || !screen_target)
		return;

	const bool detailed = perf_overlay_enabled;

	// Sized from the monospace advance, 0.6 em: the longest row is 46 characters,
	// so at 17 px that is 460 px of text and the panel has to be at least 484
	// wide. Undersizing it does not merely crop -- the row wraps, and the wrapped
	// remainder lands on top of the row below. The fallback face measures 0.603,
	// which the 500 here absorbs.
	constexpr uint16_t padding      = 12;
	constexpr uint16_t headlineY    = 8;
	constexpr uint16_t headlineSize = 22;
	constexpr uint16_t graphY       = 38;
	constexpr uint16_t graphHeight  = 40;
	constexpr uint16_t bodyY        = graphY + graphHeight + 10;
	constexpr uint16_t bodySize     = 17;
	constexpr uint16_t bodyStep     = 22;
	// The section sits below the numbers and is set larger, because it is the one
	// line worth finding without reading.
	constexpr uint16_t sectionSize  = 20;
	constexpr uint16_t sectionGap   = 8;

	const uint16_t overlayWidth  = detailed ? 500 : 170;
	const uint16_t sectionY = static_cast<uint16_t>(bodyY + PERF_BODY_LINES * bodyStep + sectionGap);
	const uint16_t positionY = static_cast<uint16_t>(sectionY + sectionSize + 6);
	const uint16_t overlayHeight =
	    detailed ? static_cast<uint16_t>(positionY + bodySize + 10) : 44;
	constexpr float overlayX = 16.0f;
	constexpr float overlayY = 16.0f;

	if (fps_overlay_text.empty())
		fps_overlay_text = "FPS --.-";

	if (!fps_overlay_gpu || fps_overlay_gpu->w != overlayWidth || fps_overlay_gpu->h != overlayHeight) {
		if (fps_overlay_gpu)
			gpu.freeImage(fps_overlay_gpu);
		fps_overlay_gpu = gpu.createImage(overlayWidth, overlayHeight, 4);
		GPU_GetTarget(fps_overlay_gpu);
		fps_overlay_dirty = true;
	}

	if (fps_overlay_dirty) {
		auto *target = GPU_GetTarget(fps_overlay_gpu);

		// The panel background is translucent, so it tints what is underneath
		// rather than replacing it. Without a clear first, the previous reading
		// stays visible under the new one.
		gpu.clearWholeTarget(target);
		SDL_Color background{0, 0, 0, 180};
		GPU_Rect backgroundRect{0, 0, static_cast<float>(overlayWidth), static_cast<float>(overlayHeight)};
		GPU_RectangleFilled2(target, backgroundRect, background);

		Fontinfo font      = sentence_font;
		font.reset();
		font.borderPadding = 2;

		// A counter whose columns shift about as the digits change is hard to read
		// at a glance, so take the host's monospace face when there is one.
		//
		// Font 0 when there is not. That is the game's default.ttf, and in Umineko
		// it happens to serve: Sazanami Gothic's halfwidth Latin is fixed width
		// even though the face as a whole is not. See loadMonospaceFont.
		//
		// preset_id is cleared because a preset override would otherwise redirect
		// the slot back to a game font.
		const bool monospace = fonts.monospaceLoaded;

		auto &style              = font.changeStyle();
		style.font_number        = monospace ? FontsController::MonospaceSlot : 0;
		style.preset_id          = -1;
		style.color              = {0xff, 0xff, 0xff};
		style.is_gradient        = false;
		style.is_centered        = false;
		style.is_fitted          = false;
		// The monospace face has no bold companion, and asking for one only sends
		// Font::setBold down the alias path. The border already carries the contrast.
		style.is_bold            = !monospace;
		style.is_italic          = false;
		style.is_shadow          = false;
		style.shadow_distance[0] = 0;
		style.shadow_distance[1] = 0;
		style.is_border          = true;
		style.border_width       = 40;
		style.border_color       = {0, 0, 0};
		style.character_spacing  = 0;
		style.no_break           = true;
		style.wrap_limit         = overlayWidth * 4;

		RenderRect clip{0, 0, static_cast<float>(overlayWidth), static_cast<float>(overlayHeight)};

		// renderToTarget takes its own copy of the Fontinfo, so each line is laid
		// out independently and placing them is just a matter of the y origin.
		auto drawLine = [&](const std::string &text, int y, int size) {
			if (text.empty())
				return;
			font.top_xy[0]    = padding;
			font.top_xy[1]    = y;
			style.font_size   = size;
			style.line_height = size + 6;
			dlgCtrl.renderToTarget(target, &clip, const_cast<char *>(text.c_str()), &font, false,
			                       FIT_MODE::FIT_BOTH);
		};

		drawLine(fps_overlay_text, detailed ? headlineY : 7, detailed ? headlineSize : 24);

		if (detailed) {
			// Frame time history. Full scale is twice the target frame time, so the
			// midline is the frame budget and a bar above it is a frame that missed.
			const float graphX     = padding;
			const float graphWidth = static_cast<float>(overlayWidth - 2 * padding);
			GPU_RectangleFilled2(target, GPU_Rect{graphX, static_cast<float>(graphY), graphWidth,
			                                      static_cast<float>(graphHeight)},
			                     SDL_Color{16, 16, 16, 210});

			const double targetMs    = 1000.0 / std::max(1.0f, effectiveRefreshRate());
			const double fullScaleMs = targetMs * 2.0;
			const size_t count       = perfOverlay.filled();
			const float barWidth     = graphWidth / static_cast<float>(PERF_HISTORY_SAMPLES);

			for (size_t i = 0; i < count; ++i) {
				const double ms = perfOverlay.sampleAt(i);
				if (ms <= 0.0)
					continue;
				const double normalised = std::min(1.0, ms / fullScaleMs);
				const float barHeight   = static_cast<float>(normalised * graphHeight);

				SDL_Color bar{80, 220, 110, 235};
				if (ms > targetMs * 1.5)
					bar = SDL_Color{230, 80, 70, 235};
				else if (ms > targetMs * 1.05)
					bar = SDL_Color{235, 200, 60, 235};

				GPU_RectangleFilled2(target,
				                     GPU_Rect{graphX + static_cast<float>(i) * barWidth,
				                              static_cast<float>(graphY + graphHeight) - barHeight,
				                              barWidth, barHeight},
				                     bar);
			}

			// The budget line, so a frame that overran is visible without reading numbers.
			GPU_RectangleFilled2(target,
			                     GPU_Rect{graphX, static_cast<float>(graphY + graphHeight / 2), graphWidth, 1.0f},
			                     SDL_Color{255, 255, 255, 90});

			for (size_t i = 0; i < PERF_BODY_LINES; ++i)
				drawLine(perfOverlay.bodyLines[i], bodyY + static_cast<int>(i) * bodyStep, bodySize);

			// Coloured, so the section reads at a glance rather than being one more
			// row of text. The colour is restored afterwards in case anything else
			// is ever drawn from this Fontinfo.
			if (!perfOverlay.sectionLabel.empty()) {
				const uchar3 previous = style.color;
				style.color           = perfOverlay.sectionColor;
				drawLine(perfOverlay.sectionLabel, sectionY, sectionSize);
				style.color = previous;
			}
			if (!perfOverlay.positionLine.empty()) {
				const uchar3 previous = style.color;
				style.color           = {0xb0, 0xb0, 0xb0};
				drawLine(perfOverlay.positionLine, positionY, bodySize);
				style.color = previous;
			}
		}

		fps_overlay_dirty = false;
	}

	gpu.copyGPUImage(fps_overlay_gpu, nullptr, nullptr, screen_target, overlayX, overlayY);
	screenChanged = true;
}

uint64_t ONScripter::nextUpdateNanos() {
	WorkSchedule schedule;
	if (effect_current || save_load_overlay_active || request_video_shutdown ||
	    video_skip_mode != VideoSkip::NotPlaying || dynamicProperties.hasPending() ||
	    camera.isMoving() || camera.has_moved || warpAmplitude != 0 ||
	    onionAlphaFactor != 0 || onionAlphaCooldown != 0 || dlgCtrl.hasRenderingWork() ||
	    !before_dirty_rect_scene.isEmpty() || !before_dirty_rect_hud.isEmpty() ||
	    constant_refresh_mode != REFRESH_NONE_MODE || screenChanged ||
	    (skip_mode & (SKIP_NORMAL | SKIP_TO_WAIT | SKIP_SUPERSKIP)) || keyState.ctrl ||
	    fps_overlay_refresh_required || joyCtrl.needsPolling())
		return 0;
	for (const auto &ss : spritesets)
		if (ss.second.warpAmplitude != 0)
			return 0;
	{
		Lock lock(&registeredCRActions);
		for (const auto &action : registeredCRActions)
			schedule.requireAfter(action->terminated ? 0 : action->nextUpdateNanos());
	}
	schedule.requireAfter(nextAnimationUpdateNanos());
	// A held action repeats from the frame loop, so wake for its next repeat;
	// an idle backlog otherwise sleeps far longer than one repeat.
	{
		float dx, dy;
		if (joyCtrl.pointerStick(dx, dy))
			return 0; // the pointer is being steered
	}
	if (padPointerDrawn) {
		// Wake to take the pointer away once it has lingered.
		const uint64_t now = highResolutionTicksNanos();
		schedule.requireAfter(padPointerVisibleUntilNanos > now ? padPointerVisibleUntilNanos - now : 0);
	}
	if (heldAction.action != InputAction::None) {
		const uint64_t now = highResolutionTicksNanos();
		schedule.requireAfter(heldAction.nextNanos > now ? heldAction.nextNanos - now : 0);
	}
	if (fps_overlay_visible || show_fps_counter)
		schedule.requireAfter(FPS_DISPLAY_UPDATE_INTERVAL_NS);
	if (allow_rendering) {
		if (gpu.hasScheduledJobs())
			schedule.requireAfter(0);
		for (const auto &entry : imageAssets.pending)
			if (!entry.second->claimed && entry.second->ready())
				schedule.requireAfter(16 * NANOS_PER_MILLISECOND);
	}
	if (cursorAutoHide && cursorVisible) {
		const uint32_t elapsed = static_cast<uint32_t>(SDL_GetTicks()) - lastCursorMove;
		schedule.requireAfter((elapsed >= 5000 ? 0 : 5000 - elapsed) * NANOS_PER_MILLISECOND);
	}
	return schedule.delay(WorkSchedule::Never);
}

void ONScripter::waitForPendingWork(uint64_t maximumNanos) {
	const auto observed = mainThreadWork.snapshot();
	if (eventsArrived.load(std::memory_order_acquire) || !localEventQueue.empty() ||
	    dlgCtrl.wantsControl() || exitCode.load(std::memory_order_relaxed) != ExitType::None)
		return;
	// The next normal update already advances one frame. Sleep only the extra
	// time, then carry the actual elapsed time into that update exactly once.
	const uint64_t next = nextUpdateNanos();
	if (next <= current_frame_nanos)
		return;
	const uint64_t start = WorkSchedule::now();
	const uint64_t deadline = start + std::min(next - current_frame_nanos, maximumNanos);
	while (WorkSchedule::now() < deadline) {
#ifndef DROID
		// Native window messages must still be pumped on the video thread.
		// Only this cheap input service runs here; scene work stays asleep.
		SDL_PumpEvents();
		const uint64_t until = std::min(deadline, WorkSchedule::now() + EVENT_QUEUE_IDLE_WAIT_MS * NANOS_PER_MILLISECOND);
#else
		const uint64_t until = deadline;
#endif
		if (mainThreadWork.waitUntil(observed, until))
			break;
	}
	const uint64_t elapsed = WorkSchedule::now() - start;
	idle_game_state_advance_nanos += elapsed;
	if (framePacingTelemetryEnabled()) {
		++framePacingTelemetry.idleWaits;
		framePacingTelemetry.idleNanos += elapsed;
	}
}

void ONScripter::waitForAsync(const std::function<bool()> &ready) {
	// Some completion checks consume a semaphore. Keep the result if the
	// worker finishes while the event loop is servicing a frame.
	bool completed = false;
	const std::function<bool()> completion = [&] { return completed || (completed = ready()); };
	uint64_t serviceAt = WorkSchedule::now() + 5 * NANOS_PER_MILLISECOND;
	for (;;) {
		const auto observed = mainThreadWork.snapshot();
		if (completion())
			return;
		// Keep servicing animation and input during a long load. Short loads
		// wake this wait directly, with no millisecond polling loop.
		if (WorkSchedule::now() >= serviceAt) {
			waitEvent(0, true, completion);
			serviceAt = WorkSchedule::now() + 5 * NANOS_PER_MILLISECOND;
		} else {
			mainThreadWork.waitUntil(observed, serviceAt);
		}
	}
}

void ONScripter::waitEvent(int count, bool nopPreferred, const std::function<bool()> &asyncComplete) {
	//sendToLog(LogLevel::Info, "----waitEventSub(%i)\n", count);
	static unsigned int lastExitTime   = 0;
	unsigned int externalTimeThreshold = 5; // for instance

	unsigned int thisCallTime = SDL_GetTicks();
	if (!(skip_mode & SKIP_SUPERSKIP) && lastExitTime) {
		if (nopPreferred && thisCallTime - lastExitTime < externalTimeThreshold) {
			return;
		}
	}

	bool timerBreakout = count >= 0;
	//TODO: remove me, when done with constant_refresh
	static int nested_calls = 0;
	nested_calls++;

	if (nested_calls != 1) {
		errorAndExit("You are completely mad to use SDL_Events like that");
	}

	static float active_fps_rate       = 0.0f;
	static unsigned int last_fps_probe = 0;
	static FPSTimeGenerator *fps_timer = nullptr;
	static uint64_t accumulatedOvershootNanos = 0;
	static uint64_t lastFlipTimeNanos         = 0;
	static uint64_t frameTailEstimateNanos    = 0;

	if (!fps_timer || thisCallTime - last_fps_probe >= 1000) {
		float detected_fps = effectiveRefreshRate();
		float fps_diff = detected_fps - active_fps_rate;
		if (fps_diff < 0.0f)
			fps_diff = -fps_diff;
		if (!fps_timer || fps_diff > 0.01f) {
			delete fps_timer;
			fps_timer       = new FPSTimeGenerator(detected_fps);
			active_fps_rate = detected_fps;
			accumulatedOvershootNanos = 0;
			lastFlipTimeNanos         = 0;
			frameTailEstimateNanos    = 0;
		}
		last_fps_probe = thisCallTime;
	}
	auto fps = fps_timer;

	unsigned int ticks = thisCallTime; // SDL_GetTicks()
	uint64_t thisCallTimeNanos = highResolutionTicksNanos();
	bool resetFramePacing      = lastFlipTimeNanos == 0 || thisCallTimeNanos - lastFlipTimeNanos > STALE_FRAME_BASELINE_NS;

	do {
		const uint64_t idleAdvance = idle_game_state_advance_nanos;
		idle_game_state_advance_nanos = 0;
		if (idleAdvance) {
			thisCallTimeNanos = highResolutionTicksNanos();
			resetFramePacing = true;
		}
#if defined(DROID)
		// Android has the surface, so nothing drawn from here can be seen.
		//
		// This has to be tested inside the loop, not once on the way in: the
		// idle wait for a click is the count < 0 case, which never returns, and
		// that is exactly when the player switches away. The flag comes from the
		// lifecycle watch because the queued SDL_APP_WILLENTERBACKGROUND that
		// used to clear allow_rendering never arrives -- SDL blocks the thread
		// that would pump it, so the engine kept rendering the scene at the
		// panel's refresh rate for an invisible window until Android killed it
		// for burning CPU while cached.
		//
		// allow_rendering is restored by the resume block further down, which
		// already forces the repaint the returning surface needs.
		const auto backgroundWake = mainThreadWork.snapshot();
		if (droidInBackground.load(std::memory_order_acquire)) {
			allow_rendering = false;
			// The global data -- global variables, read text, settings -- is
			// otherwise written only by a slot save and on quit. Android ends a
			// backgrounded app without running the quit: a recents swipe kills
			// it about 100 ms after onDestroy, a low-memory kill with no warning
			// at all. So write it once on the way into the background, the last
			// point where this thread reliably still runs.
			if (!droidSavedForBackground && initialised()) {
				saveAll(true);
				droidSavedForBackground = true;
			}
			mainThreadWork.waitUntil(backgroundWake, WorkSchedule::now() + DROID_BACKGROUND_IDLE_MS * NANOS_PER_MILLISECOND);
		} else {
			droidSavedForBackground = false;
		}

		// Android asks for memory back on its own schedule, including as the
		// app leaves the screen. This is the only thread that may free GPU
		// objects, so the watch only raises the request and it is served here.
		if (droidTrimRequested.exchange(false, std::memory_order_acq_rel))
			droidTrimMemory();
#endif

		// Both consumers want this per frame: Java reads it whenever a finger
		// goes down, and the panel needs to see the waits rather than the gaps
		// between them. It is only a handful of branches.
		if (perf_overlay_enabled || ONS_DROID_PUBLISHES_INPUT_CONTEXT) {
			const int context = currentInputContext();
#if defined(DROID)
			androidInputContext.store(context, std::memory_order_release);
#endif
			if (perf_overlay_enabled)
				perfNoteSection(context, uminekoScreenTag(button_wait_screen), highResolutionTicksNanos());
		}
		uint64_t framesOvershoot = 0;
		uint64_t nanosPerFrame   = fps->nanosPerFrame();
		current_frame_nanos = nanosPerFrame;
		uint64_t timeThisFrame{nanosPerFrame};
		uint64_t waitThisFrame{timeThisFrame};
		const bool collectFramePacingTelemetry = framePacingTelemetryEnabled();
		const uint64_t maxTailCompensation = std::min(timeThisFrame / 2, MAX_FRAME_TAIL_COMPENSATION_NS);
		const uint64_t tailCompensation    = std::min(frameTailEstimateNanos, maxTailCompensation);
		if (tailCompensation < waitThisFrame)
			waitThisFrame -= tailCompensation;
		if (collectFramePacingTelemetry) {
			framePacingTelemetry.targetFrameNanos = timeThisFrame;
			framePacingTelemetry.waitTargetNanos  = waitThisFrame;
		}
		if (resetFramePacing) {
			accumulatedOvershootNanos = 0;
			lastFlipTimeNanos         = thisCallTimeNanos;
			frameTailEstimateNanos    = 0;
			resetFramePacing          = false;
		}
		while (accumulatedOvershootNanos > timeThisFrame) {
			// must skip this frame :(
			accumulatedOvershootNanos -= timeThisFrame;
			framesOvershoot++;
		}
		// Recover sub-frame sleep overshoot on the next deadline as well. A
		// blocking timer need not be exact to maintain the requested frame rate.
		const uint64_t recoveredNanos = std::min(accumulatedOvershootNanos, waitThisFrame);
		accumulatedOvershootNanos -= recoveredNanos;
		waitThisFrame -= recoveredNanos;
		const uint64_t targetThisFrame = timeThisFrame - recoveredNanos;
		if (collectFramePacingTelemetry)
			framePacingTelemetry.waitTargetNanos = waitThisFrame;

		advanceGameState(nanosPerFrame * (framesOvershoot + 1) + idleAdvance);
		if (save_load_overlay_active) {
			stepSaveLoadOverlay();
		} else if (allow_rendering) {
			constantRefresh();
		}
		handleSDLEvents();
		joyCtrl.handleUsbEvents();
		mainThreadDowntimeProcessing(true); // we must unfortunately call it at least once (and don't care whether it did anything, ignore return value)

		if (request_video_shutdown) {
			auto vidLayer = getLayer<MediaLayer>(video_layer);
			if (vidLayer && vidLayer->isPlaying(true)) {
				if (vidLayer->stopPlayback(MediaLayer::FinishMode::Normal)) {
					request_video_shutdown = false;
				}
			} else {
				request_video_shutdown = false;
			}
		}

		if (allow_rendering && !save_load_overlay_active && !(skip_mode & SKIP_SUPERSKIP) && !deferredLoadingEnabled) {
			// A panel drawn into the scene changes it every frame, so the whole scene
			// is redrawn under it -- and that redraw is in the frame times the panel
			// reports. Where the panel is an Android view composited above the
			// surface, a visible counter is no reason to redraw anything.
			// The focus frame is drawn over the finished scene, so the scene is
			// redrawn whenever the frame moves or goes, to clear the old one.
			RenderRect focus{};
			const bool focusWanted = padPointer && !padPointerSteered && joyCtrl.hasDevice() && focusNeedsFrame(focus);
			const bool focusChanged =
			    focusWanted != focusFrameShown ||
			    (focusWanted && (focus.x != focusFrameRect.x || focus.y != focusFrameRect.y || focus.w != focusFrameRect.w ||
			                     focus.h != focusFrameRect.h));
			focusFrameShown = focusWanted;
			if (focusWanted)
				focusFrameRect = focus;
			// The right stick steers a pointer. Where the system draws none
			// (Android), it is drawn here, likewise over the finished scene.
			bool pointerChanged = false;
#if defined(IOS) || defined(DROID)
			{
				// Shown while the stick moves it and for a moment after.
				const bool shown = padPointer && padPointerSteered && joyCtrl.hasDevice() &&
				                   highResolutionTicksNanos() < padPointerVisibleUntilNanos;
				int x = 0, y = 0;
				if (shown)
					onsGetMouseState(&x, &y);
				pointerChanged   = shown != padPointerDrawn || (shown && (x != padPointerDrawnX || y != padPointerDrawnY));
				padPointerDrawn  = shown;
				padPointerDrawnX = x;
				padPointerDrawnY = y;
			}
#endif
			if (((PERF_OVERLAY_DRAWN_BY_ENGINE && fps_overlay_visible) || fps_overlay_refresh_required || focusChanged ||
			     pointerChanged) &&
			    !screenChanged) {
				RenderRect fullRect = full_script_clip;
				flushDirect(fullRect, fullRect, refreshMode() | CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE);
			}

			if (cursor_gpu) {
				int x, y;
				onsGetMouseState(&x, &y);
				gpu.copyGPUImage(cursor_gpu, nullptr, nullptr, screen_target, x, y);
			}

			if (focusFrameShown)
				drawFocusFrame();
			if (padPointerDrawn)
				drawPadPointer();

			if (PERF_OVERLAY_DRAWN_BY_ENGINE)
				drawFpsOverlay();

			// Drawing is done: let the GPU work through the wait below rather
			// than receive the whole frame at the flip.
			GPU_SubmitFrame();
		}

		if (cursorAutoHide && cursorVisible && ticksNow - lastCursorMove >= 5000) {
			cursorState(false);
		}

		// Optional uploads may use a small slice of spare frame time. Once the
		// slice is spent, or the queues are empty, park until work or the frame
		// deadline arrives. There is deliberately no busy-spin precision tail.
		const uint64_t waitStartNanos = highResolutionTicksNanos();
		const uint64_t workBudgetEnd  = waitStartNanos + 2 * NANOS_PER_MILLISECOND;
		while (true) {
			const auto observed = mainThreadWork.snapshot();
			ticksNow = SDL_GetTicks();
			// An image/sound waiter needs frame service, but must resume as soon
			// as its worker finishes instead of sleeping out the remaining frame.
			if (asyncComplete && asyncComplete())
				break;
			uint64_t ticksNowNanos = highResolutionTicksNanos();
			uint64_t frameElapsed  = ticksNowNanos - lastFlipTimeNanos;
			// Lateness is charged once the whole frame is out, below. Charging
			// it here only caught a wake-up later than the tail estimate, so a
			// wake-up a fraction of a millisecond late -- the usual case -- was
			// never paid back and every frame ran that much long.
			if (frameElapsed >= waitThisFrame)
				break;
			// We don't want to be precise in SSKIP mode
			if (skip_mode & SKIP_SUPERSKIP)
				break;
			// we still have time, do some downtime processing
			bool processed = ticksNowNanos < workBudgetEnd && mainThreadDowntimeProcessing(false);
			if (collectFramePacingTelemetry) {
				++framePacingTelemetry.downtimePolls;
				if (processed)
					++framePacingTelemetry.downtimeWorkPolls;
			}
			if (!processed) {
				if (collectFramePacingTelemetry)
					++framePacingTelemetry.preciseSleepCalls;
				mainThreadWork.waitUntil(observed, lastFlipTimeNanos + waitThisFrame);
			}
		}

		const uint64_t frameTailStartNanos = highResolutionTicksNanos();

#if defined(DROID)
		// A resize event is not the only way the canvas and the surface can end
		// up disagreeing. At startup the window can still be settling after the
		// first geometry sample, with no later resize event to react to. The
		// renderer notices the mismatch directly and it is corrected here.
		if (GPU_TakeSurfaceGeometryStale()) {
			window.applySurfaceGeometry();
			droidResumeRedraw.store(true, std::memory_order_release);
		}

		if (droidResumeRedraw.exchange(false, std::memory_order_acq_rel)) {
			// Android handed back a fresh surface. The scene itself did not
			// change, so without forcing one frame nothing would ever be
			// presented: the screen stays black while audio keeps playing.
			allow_rendering = true;
			markRetainedRainSceneStaticDirty();
			before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
			screenChanged = true;
		}
#endif

		if (allow_rendering && !save_load_overlay_active && !(skip_mode & SKIP_SUPERSKIP) && !deferredLoadingEnabled) {
			if (cursor)
				SDL_SetCursor(nullptr);
			if (screenChanged && !window.getFullscreenFix() && should_flip) {
				GPU_Flip(screen_target);
				screenChanged = false;
				gpu.clearWholeTarget(screen_target);
				fps_overlay_refresh_required = false;
			} else {
				// We didn't update, assume screenChanged to be false
				screenChanged = false;
			}
		}

#ifndef DROID
		// We still must invoke this on many platforms to prevent "not responding" issues.
		// On droid it is not necessary and it additionally breaks background app handling in Android_PumpEvents
		SDL_PollEvent(nullptr);
#endif

		//sendToLog(LogLevel::Info,"  flipped -- aimed for %i ms, took %i ms\n", constant_refresh_interval, ticksNow - lastFlipTime);
		const uint64_t frameEndNanos = highResolutionTicksNanos();
		const uint64_t frameNanos    = (frameEndNanos >= lastFlipTimeNanos ? frameEndNanos - lastFlipTimeNanos : 0) + idleAdvance;
		if (collectFramePacingTelemetry && frameEndNanos >= lastFlipTimeNanos) {
			++framePacingTelemetry.frames;
			framePacingTelemetry.totalFrameNanos += frameNanos;
			framePacingTelemetry.maxFrameNanos = std::max(framePacingTelemetry.maxFrameNanos, frameNanos);
		}

		// Whatever this frame ran over its target -- a late wake-up, or a tail
		// longer than the estimate -- comes off the next deadline, so the frames
		// average out at the requested rate. Capped at one frame: this is for
		// jitter, and a genuine stall such as a scene load should not be paid
		// back by advancing the game in jumps afterwards. Not in superskip,
		// which does not wait at all and would only pile up debt.
		if (!(skip_mode & SKIP_SUPERSKIP) && frameEndNanos >= lastFlipTimeNanos) {
			const uint64_t elapsed = frameEndNanos - lastFlipTimeNanos;
			if (elapsed > targetThisFrame) {
				const uint64_t late = std::min(elapsed - targetThisFrame, timeThisFrame);
				accumulatedOvershootNanos += late;
				if (collectFramePacingTelemetry) {
					++framePacingTelemetry.overshootFrames;
					framePacingTelemetry.overshootNanos += late;
				}
			}
		}

		if ((show_fps_counter || fps_overlay_visible) && !(skip_mode & SKIP_SUPERSKIP) && frameNanos > 0) {
			static std::deque<double> ticksList;
			static uint64_t lastTitleUpdateNanos = 0;
			// Display FPS from the same completed-frame interval used by pacing telemetry.
			double elapsedMillis = static_cast<double>(frameNanos) / NANOS_PER_MILLISECOND;
			ticksList.push_front(elapsedMillis);
			if (ticksList.size() > 30)
				ticksList.pop_back();
			double av = std::accumulate(ticksList.begin(), ticksList.end(), 0.0) / ticksList.size();
			if (collectFramePacingTelemetry) {
				++framePacingTelemetry.fpsDisplaySamples;
				framePacingTelemetry.fpsDisplayTotalFrameNanos += frameNanos;
				framePacingTelemetry.fpsDisplayMaxFrameNanos = std::max(framePacingTelemetry.fpsDisplayMaxFrameNanos, frameNanos);
				framePacingTelemetry.lastFpsDisplayFrameMs = av;
				framePacingTelemetry.lastFpsDisplayValue   = 1000.0 / av;
				if (framePacingTelemetry.minFpsDisplayValue == 0.0 ||
				    framePacingTelemetry.lastFpsDisplayValue < framePacingTelemetry.minFpsDisplayValue)
					framePacingTelemetry.minFpsDisplayValue = framePacingTelemetry.lastFpsDisplayValue;
				framePacingTelemetry.maxFpsDisplayValue = std::max(framePacingTelemetry.maxFpsDisplayValue,
				                                                   framePacingTelemetry.lastFpsDisplayValue);
			}
			if (fps_overlay_visible)
				updateFpsCounter(av, elapsedMillis);
			if (show_fps_counter && (lastTitleUpdateNanos == 0 || frameEndNanos - lastTitleUpdateNanos >= FPS_DISPLAY_UPDATE_INTERVAL_NS)) {
				char titlestring[512];
				std::snprintf(titlestring, sizeof(titlestring), "[Renderer: %s / TPF: %.3f ms / FPS: %.3f] %s%s",
				              gpu.current_renderer->name, av, 1000.0 / av, volume_on_flag ? "" : "[Sound: Off] ", wm_title_string);
				window.setTitle(titlestring);
				lastTitleUpdateNanos = frameEndNanos;
			}
		}
		if (!(skip_mode & SKIP_SUPERSKIP) && frameEndNanos >= frameTailStartNanos) {
			const uint64_t frameTailNanos = std::min(frameEndNanos - frameTailStartNanos, maxTailCompensation);
			if (frameTailEstimateNanos == 0)
				frameTailEstimateNanos = frameTailNanos;
			else
				frameTailEstimateNanos = (frameTailEstimateNanos * 7 + frameTailNanos) / 8;
		}
#if defined(DROID)
		// The frame's own work: everything up to its wait, and the flip after it.
		// The optional uploads inside the wait are left out, as they only use
		// time that is spare anyway.
		if (!(skip_mode & SKIP_SUPERSKIP) && waitStartNanos >= lastFlipTimeNanos && frameEndNanos >= frameTailStartNanos)
			droidReportFrameWork(timeThisFrame, (waitStartNanos - lastFlipTimeNanos) + (frameEndNanos - frameTailStartNanos));
#endif
		lastFlipTimeNanos = frameEndNanos;
		if (asyncComplete && asyncComplete())
			break;

		//printClock("(next iteration)");

		if (!endOfEventBatch) {
			// we were broken out prematurely by some condition we were waiting for, so we should return.
			if (count > 0) {
				dynamicProperties.advance(count); // advance the time we skipped
				dynamicProperties.apply();
			}
			break;
		}

		count -= (ticksNow - ticks);
		ticks = ticksNow;
		if (!timerBreakout) {
			waitForPendingWork(250 * NANOS_PER_MILLISECOND);
		} else if (count > 0) {
			const uint64_t remaining = static_cast<uint64_t>(count) * NANOS_PER_MILLISECOND;
			if (remaining > nanosPerFrame)
				waitForPendingWork(std::min(remaining - nanosPerFrame, 250 * NANOS_PER_MILLISECOND));
		}
		//sendToLog(LogLevel::Info,"  next iteration\n");
	} while (count > 0 || !timerBreakout); // if we are told not to break out by timer, this is an infinite loop
	//sendToLog(LogLevel::Info, "-----------------\n");
	nested_calls--;

	lastExitTime = SDL_GetTicks();

	// New process --
	// ConstantUpdate
	// ConstantRefresh
	// Process current events (if we are provided with a timer don't leave the function after flipping, instead return to step 1)
	// Wait until n ms since last flip (interleave loading). Or -- do some loading, then wait for vsync (if we decide to use that?)
	// Flip
	// Return -- here we assume that we are not going to be gone long but that isn't respected atm
	// need to check in during label execute and this fn return back if we've not been gone long
}

void ONScripter::trapHandler() {
	// End video if we are allowed to skip
	if (video_skip_mode == VideoSkip::Normal) {
		request_video_shutdown = true;
		// Script is responsible for handling trap-based exits
	} else if (video_skip_mode == VideoSkip::Trap) {
		video_skip_mode = VideoSkip::NotPlaying;
	}

	stopCursorAnimation(clickstr_state);
	setCurrentLabel(lrTrap.dest);
	lrTrap = LRTrap();
}

/* **************************************** *
 * Event handlers
 * **************************************** */
bool ONScripter::beginScrollableScrollbarDrag(int x, int y) {
	for (int i = MAX_SPRITE_NUM - 1; i >= 0; --i) {
		AnimationInfo &ai                 = sprite_info[i];
		AnimationInfo::ScrollableInfo &si = ai.scrollableInfo;
		if (!ai.visible || !ai.exists || !si.isSpecialScrollable || !si.respondsToMouseOver || !si.scrollbar)
			continue;
		if (si.totalHeight <= ai.scrollable.h || si.scrollbarHeight <= 0)
			continue;

		AnimationInfo *scrollbar = si.scrollbar;
		if (!scrollbar->visible || !scrollbar->exists)
			continue;
		if (x < scrollbar->pos.x || x >= scrollbar->pos.x + scrollbar->pos.w ||
		    y < scrollbar->pos.y || y >= scrollbar->pos.y + scrollbar->pos.h)
			continue;

		scrollbarDragState.scrollableSprite = i;
		scrollbarDragState.grabOffsetY      = y - scrollbar->pos.y;
		return true;
	}

	return false;
}

bool ONScripter::updateScrollableScrollbarDrag(int x, int y) {
	if (!scrollbarDragState.active())
		return false;

	if (scrollbarDragState.scrollableSprite < 0 || scrollbarDragState.scrollableSprite >= MAX_SPRITE_NUM) {
		endScrollableScrollbarDrag();
		return false;
	}

	AnimationInfo &ai                 = sprite_info[scrollbarDragState.scrollableSprite];
	AnimationInfo::ScrollableInfo &si = ai.scrollableInfo;
	if (!ai.visible || !ai.exists || !si.isSpecialScrollable || !si.scrollbar ||
	    si.totalHeight <= ai.scrollable.h || si.scrollbarHeight <= 0) {
		endScrollableScrollbarDrag();
		return false;
	}

	const int thumbY    = std::clamp(y - scrollbarDragState.grabOffsetY, si.scrollbarTop, si.scrollbarTop + si.scrollbarHeight);
	const int maxScroll = si.totalHeight - ai.scrollable.h;
	const int targetY   = ((thumbY - si.scrollbarTop) * maxScroll + si.scrollbarHeight / 2) / si.scrollbarHeight;

	dynamicProperties.addSpriteProperty(&ai, scrollbarDragState.scrollableSprite, false, true,
	                                    SPRITE_PROPERTY_SCROLLABLE_Y, targetY, 0, MOTION_EQUATION_LINEAR, true);
	si.snapType = AnimationInfo::ScrollSnap::NONE;
	mouseOverCheck(x, y, true);
	flush(refreshMode());
	return true;
}

void ONScripter::endScrollableScrollbarDrag() {
	scrollbarDragState = ScrollbarDragState();
}

/**
 * Which input context the script is waiting in.
 *
 * This replaced a scan of both sprite arrays looking for a visible scrollbar.
 * That worked, but it walked 2000 AnimationInfo of 880 bytes with the two fields
 * it wanted on different cache lines, and measured 81 us -- half a frame's
 * budget at 60 fps -- to answer a question that changes when somebody opens the
 * backlog. Asking the script instead costs a handful of predictable branches.
 */
int ONScripter::currentInputContext() const {
	int context = InputContextNone;
	if (gettab_flag)
		context |= InputContextNovel;
	if (getmclick_flag)
		context |= InputContextBacklog;
	if (getpageup_flag)
		context |= InputContextPaged;
	if (event_mode & WAIT_BUTTON_MODE)
		context |= InputContextMenu;
	if (event_mode & WAIT_TEXT_MODE)
		context |= InputContextText;
	if (event_mode != IDLE_EVENT_MODE)
		context |= InputContextBusy;
	// btnwait keeps its wait mode on its ButtonWaitAction, not in event_mode,
	// so these flags' own lifetime (set as the wait starts, cleared as it ends)
	// is what bounds them.
	if (button_wait_active)
		context |= InputContextMenu;
	if (button_wait_screen == UminekoScreen::Settings)
		context |= InputContextSettings;
	return context;
}

bool ONScripter::mouseMoveEvent(SDL_MouseMotionEvent &event, EventProcessingState &state) {
	controlMode = ControlMode::Mouse;

	state.buttonState.x = event.x;
	state.buttonState.y = event.y;
	window.translateWindowToScriptCoords(state.buttonState.x, state.buttonState.y);

	if (event_mode & WAIT_BUTTON_MODE) {
		if (updateScrollableScrollbarDrag(state.buttonState.x, state.buttonState.y))
			return false;

		mouseOverCheck(state.buttonState.x, state.buttonState.y);
		if (getmouseover_flag && hoveringButton &&
		    (hoveredButtonNumber >= getmouseover_min) &&
		    (hoveredButtonNumber <= getmouseover_max)) {
			// Both NScripter and ONScripter do not distinguish mouse over from a click.
			// This is nonsense, so we add a magic value large enough (10000) to do so.
			// Since the buttons are normally expected to be within 1~999 range and negative ones are
			// usually reserved for hardware keys, this sounds like a reasonable solution.
			state.buttonState.set(10000 + hoveredButtonNumber);
			playClickVoice();
			stopCursorAnimation(clickstr_state);
			return true;
		}
		if (btnarea_flag &&
		    (((btnarea_pos < 0) && (event.y > -btnarea_pos)) ||
		     ((btnarea_pos > 0) && (event.y < btnarea_pos)))) {
			state.buttonState.set(-4);
			playClickVoice();
			stopCursorAnimation(clickstr_state);
			return true;
		}
	}
	return false;
}

bool ONScripter::mouseButtonDecision(EventProcessingState &state, bool left, bool right, bool middle, bool up, bool down) {
	auto rclick = [&](EventProcessingState &state) {
		if ((rmode_flag && (event_mode & WAIT_TEXT_MODE)) ||
		    (event_mode & (WAIT_BUTTON_MODE | WAIT_RCLICK_MODE))) {
			state.buttonState.set(-1);
			for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
				AnimationInfo *ai = &sprite_info[i];
				if (!ai->exists)
					continue;
				if (ai->scrollableInfo.isSpecialScrollable && ai->scrollableInfo.respondsToClick && ai->scrollableInfo.mouseCursorIsOverHoveredElement) {
					state.buttonState.set(-81);
					break;
				}
			}
			return true;
		}
		return false;
	};

	auto lclick = [&](EventProcessingState &state, bool down) {
		if (hoveringButton) {
			state.buttonState.set(hoveredButtonNumber);
		} else {
			state.buttonState.set(0);
			for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
				AnimationInfo *ai = &sprite_info[i];
				if (!ai->exists)
					continue;
				if (ai->scrollableInfo.isSpecialScrollable && ai->scrollableInfo.respondsToClick && ai->scrollableInfo.mouseCursorIsOverHoveredElement) {
					state.buttonState.set(-80);
					break;
				}
			}
		}
		if (event_mode & WAIT_TEXTOUT_MODE && skip_enabled) {
			state.skipMode |= (SKIP_TO_WAIT | SKIP_TO_EOL);
			// script cannot detect _TO_WAIT or _TO_EOL using isskip etc -- at best TO_EOP page,
			// so from script POV this is not a change in its state, so, no eventCallbackRequired here
		}
		skip_effect = true;
		if (video_skip_mode == VideoSkip::Normal) {
			request_video_shutdown = true;
		}
		if (down)
			state.buttonState.down_flag = true;

		if (state.buttonState.valid_flag && (event_mode & WAIT_INPUT_MODE) && WaitVoiceAction::isCurrent(state.handler)) {
			currentAction(state.handler)->terminate();
		}

		return true;
	};

	auto mclick = [&](EventProcessingState &state, bool down) {
		if (!getmclick_flag)
			return false;
		state.buttonState.set(-70);
		if (down)
			state.buttonState.down_flag = true;
		return true;
	};

	return (right && up && rclick(state)) || //right-click
	       (left && lclick(state, down)) ||  //left-click
	       (middle && mclick(state, down));  //middle-click
}

bool ONScripter::checkClearAutomode(EventProcessingState &state, bool up) {
	//any mousepress clears automode, on the release
	if (up) {
		sendToLog(LogLevel::Info, "automode cleared by input\n");
		addToPostponedEventChanges([this]() { eventCallbackRequired = true; automode_flag = false; });
		if (getskipoff_flag && (event_mode & WAIT_BUTTON_MODE)) {
			state.buttonState.set(-61);
			return true;
		}
	}
	return false;
}

bool ONScripter::checkClearTrap(bool left, bool right) {
	if (lrTrap.enabled) {
		//trap that mouseclick!
		if ((right && lrTrap.right) || (left && lrTrap.left)) {

			addToPostponedEventChanges("trapHandler", [this]() { trapHandler(); });

			/* This one might have returned us during waitCommand, so it needs to signal now as well */
			if (event_mode & WAIT_WAIT_MODE) {
				for (const auto &a : fetchConstantRefreshActions<WaitAction>()) a->terminate();
			}
			if (event_mode & WAIT_DELAY_MODE) {
				for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
			}

			return true;
		}
	}
	return false;
}

bool ONScripter::checkClearSkip(EventProcessingState &state) {
	if (getskipoff_flag && (state.skipMode & SKIP_NORMAL) && (event_mode & WAIT_BUTTON_MODE)) {
		eventCallbackRequired = true;
		state.skipMode &= ~SKIP_NORMAL;
		state.buttonState.set(-60);
		return true;
	}

	if (state.skipMode & SKIP_NORMAL)
		eventCallbackRequired = true;
	state.skipMode &= ~SKIP_NORMAL;
	return false;
}

bool ONScripter::checkClearVoice() {
	if (event_mode & (WAIT_INPUT_MODE | WAIT_BUTTON_MODE)) {
		addToPostponedEventChanges("play click voice", [this] { playClickVoice(); });
		addToPostponedEventChanges([this] { stopCursorAnimation(clickstr_state); });
		if (event_mode & WAIT_DELAY_MODE) {
			for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
		}
		return true;
	}

	return false;
}

/**
 * A click, however it arrived: a mouse button, a grouped touch, or a Back,
 * Menu or JumpToLine action. x and y are script coordinates.
 *
 * scrollbarDrag lets a left press start dragging a scrollbar thumb, which only
 * the mouse has ever done; touch and actions pass false and behave as before.
 */
bool ONScripter::clickEvent(EventProcessingState &state, bool left, bool right, bool middle, bool up, bool down,
                            int x, int y, bool scrollbarDrag) {
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = SDL_NUM_SCANCODES;

	if (automode_flag)
		return checkClearAutomode(state, up);

	if (checkClearTrap(left, right))
		return true;

	state.buttonState.reset();
	state.buttonState.x         = x;
	state.buttonState.y         = y;
	state.buttonState.down_flag = false;

	if (checkClearSkip(state))
		return true;

	if (scrollbarDrag && (event_mode & WAIT_BUTTON_MODE) && left && down &&
	    beginScrollableScrollbarDrag(x, y))
		return false;

	if (!mouseButtonDecision(state, left, right, middle, up, down))
		return false;

	return checkClearVoice();
}

// returns true if should break out of the event loop
bool ONScripter::mousePressEvent(SDL_MouseButtonEvent &event, EventProcessingState &state) {
	padPointer = false;
	bool type_up    = event.type == SDL_MOUSEBUTTONUP;
	bool type_down  = event.type == SDL_MOUSEBUTTONDOWN;
	bool btn_left   = event.button == SDL_BUTTON_LEFT;
	bool btn_right  = event.button == SDL_BUTTON_RIGHT;
	bool btn_middle = event.button == SDL_BUTTON_MIDDLE;

	if (btn_left && type_up && scrollbarDragState.active()) {
		if (event_mode & WAIT_BUTTON_MODE)
			last_keypress = SDL_NUM_SCANCODES;
		endScrollableScrollbarDrag();
		return false;
	}

	int x = event.x;
	int y = event.y;
	window.translateWindowToScriptCoords(x, y);
	return clickEvent(state, btn_left, btn_right, btn_middle, type_up, type_down, x, y, true);
}

bool ONScripter::touchEvent(SDL_Event &event, EventProcessingState &state) {
	padPointer = false;
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = SDL_NUM_SCANCODES;

	bool btn_left   = false;
	bool btn_right  = false;
	bool btn_middle = false;
	bool type_up    = event.type == SDL_FINGERUP || event.type == ONS_MULTIGESTURE_EVENT;
	bool type_down  = event.type == SDL_FINGERDOWN;
	float event_x = 0, event_y = 0;

	if (event.type == ONS_MULTIGESTURE_EVENT) {
#if defined(ONS_USE_SDL3)
		return false;
#else
		auto sendKeyEvent = [this](SDL_Scancode c) {
			SDL_Event k{};
			onsKeyboardScancode(k.key) = c;
			k.type                     = SDL_KEYUP;
			localEventQueue.emplace_front(k);
		};
		auto sendAction = [this](InputAction a) {
			SDL_Event e{};
			e.type      = ONS_ACTION_EVENT;
			e.user.code = static_cast<int>(a);
			localEventQueue.emplace_front(e);
		};

		SDL_MultiGestureEvent &gesture = event.mgesture;

		//sendToLog(LogLevel::Error, "Multiguesture %d last %d, num %d (%f, %f)\n",
		//			event.common.timestamp, last_touchswipe_time,
		//			event.mgesture.numFingers, event.mgesture.dDist, event.mgesture.dTheta);

		// New movement
		if (last_touchswipe_time + MAX_TOUCH_SWIPE_TIMESPAN < gesture.timestamp) {
			last_touchswipe.x = gesture.x;
			last_touchswipe.y = gesture.y;
			last_touchswipe.w = last_touchswipe.h = 0;
			last_touchswipe_time                  = gesture.timestamp;
		}

		// We are applying the action, ignore the rest of the swipe
		if (last_touchswipe_time <= gesture.timestamp) {
			if (gesture.numFingers == 2) {
				SDL_MouseWheelEvent wheel{};
				wheel.type = SDL_MOUSEWHEEL;
				wheel.x    = 0;
				wheel.y    = (last_touchswipe.y - gesture.y) * touch_scroll_mul;
				return mouseScrollEvent(wheel, state);
			}
			if (gesture.numFingers == 3) {
				last_touchswipe.w = gesture.x - last_touchswipe.x; // w > 0 -> right
				last_touchswipe.h = gesture.y - last_touchswipe.y; // h > 0 -> down

				if (last_touchswipe.w > TOUCH_ACTION_THRESHOLD_X) { // right
					sendAction(InputAction::Skip);
				} else if (last_touchswipe.w < -TOUCH_ACTION_THRESHOLD_X) { // left
					sendKeyEvent(SDL_SCANCODE_A);
				} else if (last_touchswipe.h > TOUCH_ACTION_THRESHOLD_Y) { // down
					sendKeyEvent(SDL_SCANCODE_TAB);
				} else if (last_touchswipe.h < -TOUCH_ACTION_THRESHOLD_Y) { // up
					sendAction(InputAction::Mute);
				} else {
					return false;
				}

				// Ignore later events for some time
				last_touchswipe_time = gesture.timestamp + MAX_TOUCH_SWIPE_TIMESPAN;
			}
		}
		return false;
#endif
	}

	//sendToLog(LogLevel::Error, "Finger prevention %d %d (num %d)\n",
	//			last_touchswipe_time, event.tfinger.timestamp, onsTouchFingerId(event.tfinger));

	// Prevent extra clicks right after scrolling
	if (last_touchswipe_time + MAX_TOUCH_SWIPE_TIMESPAN >= event.tfinger.timestamp)
		return false;

	// fingerId contains grouped finger amount after tapping
	if (onsTouchFingerId(event.tfinger) == 1)
		btn_left = true;
	else if (onsTouchFingerId(event.tfinger) == 2)
		btn_right = true;
	else
		btn_middle = true;

	event_x = static_cast<int>(event.tfinger.x * window.script_width);
	event_y = static_cast<int>(event.tfinger.y * window.script_height);

	return clickEvent(state, btn_left, btn_right, btn_middle, type_up, type_down,
	                  static_cast<int>(event_x), static_cast<int>(event_y), false);
}

bool ONScripter::mouseScrollEvent(SDL_MouseWheelEvent &event, EventProcessingState &state) {
	// Under SDL3 a wheel event carries a float, and a touchpad or a two-finger
	// drag sends fractions of a tick many times a second. Keep that precision
	// for the distance scrolled: rounding each one to a whole tick first is what
	// makes touch scrolling move in visible jumps.
	const float scrollTicks = static_cast<float>(event.y);

	// The script-visible value stays whole ticks, unchanged: a drag that has not
	// yet added up to one tick has not scrolled one.
	last_wheelscroll = static_cast<int>(scrollTicks);

	// Resolved here rather than inside the lambda. The lambda runs later, and it
	// used to read last_wheelscroll at that point -- so when several wheel events
	// arrived in one batch, every queued scroll used the last one's value.
	const int scrollDistance = static_cast<int>(mouse_scroll_mul * scrollTicks);

	addToPostponedEventChanges("scroll scrollables", [this, scrollDistance]() {
		auto scrollSprites = [&](AnimationInfo *sprites) {
			for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
				AnimationInfo *scrollElem = &sprites[i];
				if (!scrollElem->exists)
					continue;
				if (scrollElem->scrollable.h > 0 && scrollElem->scrollableInfo.respondsToMouseOver) {
					dynamicProperties.addSpriteProperty(scrollElem, scrollElem->id, scrollElem->type == SPRITE_LSP2, false,
					                                    SPRITE_PROPERTY_SCROLLABLE_Y, scrollDistance, 100, 1, true);
					scrollElem->scrollableInfo.snapType = AnimationInfo::ScrollSnap::NONE;
				}
			}
		};
		scrollSprites(sprite_info);
		scrollSprites(sprite2_info);
	});

	if (scrollTicks > 0 &&
	    ((event_mode & WAIT_TEXT_MODE) ||
	     (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
		state.buttonState.set(-2);
	} else if (scrollTicks < 0 &&
	           ((enable_wheeldown_advance_flag && (event_mode & WAIT_TEXT_MODE)) ||
	            (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
		state.buttonState.set((event_mode & WAIT_TEXT_MODE) ? 0 : -3);
	} else
		return false;

	return checkClearVoice();
}

void ONScripter::shiftHoveredButtonInDirection(int diff) {
	// If we are in this function, our buttons are valid, and a valid default is set.
	int totalButtonCount           = getTotalButtonCount();
	ONScripter::ButtonLink *button = root_button_link.next;

	// If the last known hovered button number is nowhere to be found, then we need to set the link index to the default (0 unless declared with btnhover_d).
	if (buttonNumberToLinkIndex(lastKnownHoveredButtonNumber) == -1) {
		lastKnownHoveredButtonLinkIndex = buttonNumberToLinkIndex(hoveredButtonDefaultNumber);
	}

	auto newLinkIndex = lastKnownHoveredButtonLinkIndex;
	newLinkIndex += diff;
	if (newLinkIndex < 0)
		newLinkIndex = totalButtonCount - 1;
	else if (newLinkIndex >= totalButtonCount)
		newLinkIndex = 0;

	for (int i = 0; i < newLinkIndex; ++i) {
		button = button->next;
	}

	if (button) {
		// Trigger the same code that mouseOverCheck triggers on button hover.
		controlMode = ControlMode::Arrow;
		doHoverButton(true, button->no, newLinkIndex, button);
	}
}

namespace {

/**
 * Where one D-pad press goes among the buttons, by their positions alone.
 *
 * rects are the buttons' areas on screen, from the index of the highlighted
 * one or -1, origin the point to look from (the highlighted button, or the
 * pointer the right stick left between buttons). direction is the
 * PadDirection the player pressed.
 *
 * In order:
 *   1. the nearest button further along the same lane -- a column for Up and
 *      Down, a row for Left and Right;
 *   2. at the end of the highlighted button's own column or row, a button
 *      off to the side that lies at least twice as far ahead as aside -- Right from the end
 *      of a grid onto scroll arrows beyond it -- or else one in rescue, which
 *      no press could otherwise reach from here, lying the way the player
 *      pressed;
 *   3. otherwise round that column or row: Up from the top of a menu lands on
 *      its last entry, not on a button far off to the side;
 *   4. the nearest button that way, wherever it is, for a button standing
 *      alone or the pointer between buttons;
 *   5. onto the longest line on screen -- the save screen's page numbers for
 *      Left and Right, its slots for Up and Down.
 *
 * Returns an index into rects; rects must not be empty.
 */
int padNavStep(const std::vector<RenderRect> &rects, int from, const RenderRect &origin, bool haveOrigin,
               int direction, const std::vector<char> *rescue) {
	const bool horizontal = direction == PadLeft || direction == PadRight;
	const bool forward    = direction == PadRight || direction == PadDown;

	// Positions along the direction of travel and across it.
	auto along       = [horizontal](const RenderRect &r) { return horizontal ? r.x + r.w / 2 : r.y + r.h / 2; };
	auto acrossStart = [horizontal](const RenderRect &r) { return horizontal ? r.y : r.x; };
	auto acrossSize  = [horizontal](const RenderRect &r) { return horizontal ? r.h : r.w; };
	// Two buttons share a line when each one's middle falls within the other's
	// extent across the direction of travel.
	auto lined = [&](const RenderRect &a, const RenderRect &b) {
		float aStart = acrossStart(a), aSize = acrossSize(a);
		float bStart = acrossStart(b), bSize = acrossSize(b);
		float aMiddle = aStart + aSize / 2, bMiddle = bStart + bSize / 2;
		return aMiddle >= bStart && aMiddle <= bStart + bSize && bMiddle >= aStart && bMiddle <= aStart + aSize;
	};

	// The nearest button the way the player pressed: distance along the
	// direction, plus twice the gap across it, so a button straight ahead beats
	// a nearer one off to the side. ownLane admits only buttons overlapping the
	// origin across the direction of travel; ahead admits, off the lane, only
	// buttons at least twice as far ahead as aside; only, when given, limits the search
	// to the buttons it marks. Off the lane a button counts as that way only
	// when it lies wholly past the origin's middle: one beside the origin and
	// barely further along is not "to the right" of it.
	enum class Reach { Lane, Cone, Anywhere };
	auto nearestAhead = [&](Reach reach, const std::vector<char> *only) {
		int nearest = -1;
		float best  = 0;
		for (int i = 0; i < static_cast<int>(rects.size()); i++) {
			if (i == from || (only && !(*only)[i]))
				continue;
			const RenderRect &to = rects[i];
			float ahead = (along(to) - along(origin)) * (forward ? 1 : -1);
			if (ahead < 1)
				continue;
			float gap = std::max({0.0f, acrossStart(to) - (acrossStart(origin) + acrossSize(origin)),
			                      acrossStart(origin) - (acrossStart(to) + acrossSize(to))});
			if (reach == Reach::Lane) {
				// Sharing the lane takes real overlap: more than a quarter of
				// the smaller of the two. Staggered rows of portraits touch,
				// and a neighbour half a step along the row above is not in
				// this row; an option half over a button below it is above it.
				float overlap = std::min(acrossStart(to) + acrossSize(to), acrossStart(origin) + acrossSize(origin)) -
				                std::max(acrossStart(to), acrossStart(origin));
				if (overlap * 4 <= std::min(acrossSize(to), acrossSize(origin)))
					continue;
			}
			if (reach != Reach::Lane) {
				float nearEdge = forward ? along(to) - (horizontal ? to.w : to.h) / 2
				                         : along(to) + (horizontal ? to.w : to.h) / 2;
				if ((nearEdge - along(origin)) * (forward ? 1 : -1) < 0)
					continue;
			}
			if (reach == Reach::Cone) {
				// Leaving the line at its end is for a button wholly past the
				// origin's leading edge that either partly shares its lane --
				// overlapping by over a quarter, like an option sitting above
				// the space between two buttons below it -- or is set clear
				// of it by a quarter of its size. A neighbouring row of the
				// same grid, touching or tightly packed, is neither: there
				// the line goes round instead.
				float lead     = along(origin) + (forward ? 1 : -1) * (horizontal ? origin.w : origin.h) / 2;
				float nearEdge = forward ? along(to) - (horizontal ? to.w : to.h) / 2
				                         : along(to) + (horizontal ? to.w : to.h) / 2;
				float overlap  = std::min(acrossStart(to) + acrossSize(to), acrossStart(origin) + acrossSize(origin)) -
				                std::max(acrossStart(to), acrossStart(origin));
				bool sharesLane = overlap * 4 > std::min(acrossSize(to), acrossSize(origin));
				bool setApart   = gap * 4 >= acrossSize(origin);
				if ((nearEdge - lead) * (forward ? 1 : -1) < 0 || 2 * gap > ahead || !(sharesLane || setApart))
					continue;
			}
			float middles = std::abs((acrossStart(to) + acrossSize(to) / 2) - (acrossStart(origin) + acrossSize(origin) / 2));
			float score   = ahead + 2 * gap + middles / 100;
			if (nearest < 0 || score < best) {
				best    = score;
				nearest = i;
			}
		}
		return nearest;
	};
	auto lineThrough = [&](int a) {
		std::vector<int> members;
		for (int i = 0; i < static_cast<int>(rects.size()); i++) {
			if (lined(rects[a], rects[i]))
				members.push_back(i);
		}
		std::sort(members.begin(), members.end(), [&](int x, int y) { return along(rects[x]) < along(rects[y]); });
		return members;
	};
	// The next one round a line from the highlighted button, or the line's
	// first (last, going back) when the highlighted button is not on it.
	auto roundLine = [&](const std::vector<int> &line) {
		auto at = std::find(line.begin(), line.end(), from);
		if (at == line.end())
			return forward ? line.front() : line.back();
		return line[(static_cast<size_t>(at - line.begin()) + (forward ? 1 : line.size() - 1)) % line.size()];
	};

	if (haveOrigin) {
		int next = nearestAhead(Reach::Lane, nullptr);
		if (next >= 0)
			return next;
	}

	if (from >= 0) {
		auto line = lineThrough(from);
		if (line.size() >= 2) {
			int next = nearestAhead(Reach::Cone, nullptr);
			if (next < 0 && rescue)
				next = nearestAhead(Reach::Anywhere, rescue);
			return next >= 0 ? next : roundLine(line);
		}
	}

	if (haveOrigin) {
		int next = nearestAhead(Reach::Anywhere, nullptr);
		if (next >= 0)
			return next;
	}

	std::vector<int> longest;
	for (int i = 0; i < static_cast<int>(rects.size()); i++) {
		auto line = lineThrough(i);
		if (line.size() > longest.size())
			longest = std::move(line);
	}
	return roundLine(longest);
}

bool sameRects(const std::vector<RenderRect> &a, const std::vector<RenderRect> &b) {
	if (a.size() != b.size())
		return false;
	for (size_t i = 0; i < a.size(); i++) {
		if (a[i].x != b[i].x || a[i].y != b[i].y || a[i].w != b[i].w || a[i].h != b[i].h)
			return false;
	}
	return true;
}

} // namespace

void ONScripter::moveButtonFocus(bool horizontal, bool forward) {
	// The buttons as they are on screen. The script's order is the order it
	// made them in, which rarely matches the layout: the backlog's runs from
	// its scroll arrows to Exit backwards.
	std::vector<ButtonLink *> links;
	std::vector<RenderRect> rects;
	for (auto *b = root_button_link.next; b; b = b->next) {
		if (b->select_rect.w <= 0 || b->select_rect.h <= 0)
			continue;
		if ((b->button_type == ButtonLink::SPRITE_BUTTON || b->button_type == ButtonLink::EX_SPRITE_BUTTON) &&
		    !sprite_info[b->sprite_no].visible)
			continue;
		// Off the picture, though shown: the Config screen lays its pages side
		// by side and slides them across, so the other pages' buttons are still
		// there, a screen to the left or right. A press must not land on one.
		const float centreX = b->select_rect.x + b->select_rect.w / 2, centreY = b->select_rect.y + b->select_rect.h / 2;
		if (centreX < 0 || centreY < 0 || centreX >= window.script_width || centreY >= window.script_height)
			continue;
		links.push_back(b);
		rects.push_back(b->select_rect);
	}
	if (links.empty())
		return;

	const int direction = horizontal ? (forward ? PadRight : PadLeft) : (forward ? PadDown : PadUp);

	int current = -1;
	if (hoveringButton && previouslyHoveredButtonLink) {
		auto it = std::find(links.begin(), links.end(), previouslyHoveredButtonLink);
		if (it != links.end())
			current = static_cast<int>(it - links.begin());
	}

	// Where to look from: the highlighted button, or else the controller's
	// pointer, wherever the right stick left it.
	RenderRect origin{};
	bool haveOrigin = current >= 0;
	if (current >= 0) {
		origin = rects[current];
	} else if (padPointer) {
		int x, y;
		onsGetMouseState(&x, &y);
		window.translateWindowToScriptCoords(x, y);
		origin     = RenderRect{static_cast<float>(x), static_cast<float>(y), 1, 1};
		haveOrigin = true;
	}

	// Going round a column or row can leave a button that no press reaches,
	// such as a lone pair of scroll arrows beside a grid whose every button
	// has a row and a column of its own. So each press first finds what the
	// presses reach from here, and a wrap gives way to anything they do not.
	//
	// Where each press goes from each button depends only on where the buttons
	// are, so that table is kept until they move; a press then costs a walk
	// over a few dozen buttons. This runs per press, never per frame.
	std::vector<char> rescue;
	int unaided = -1;
	if (current >= 0) {
		if (!sameRects(padNavRects, rects)) {
			padNavRects = rects;
			padNavSteps.assign(rects.size(), {});
			for (int i = 0; i < static_cast<int>(rects.size()); i++) {
				for (int d = 0; d < PadDirections; d++)
					padNavSteps[i][d] = padNavStep(rects, i, rects[i], true, d, nullptr);
			}
		}
		std::vector<char> reached(rects.size(), 0);
		std::vector<int> queue{current};
		reached[current] = 1;
		for (size_t q = 0; q < queue.size(); q++) {
			for (int next : padNavSteps[queue[q]]) {
				if (!reached[next]) {
					reached[next] = 1;
					queue.push_back(next);
				}
			}
		}
		if (std::find(reached.begin(), reached.end(), 0) != reached.end()) {
			rescue.resize(reached.size());
			for (size_t i = 0; i < reached.size(); i++)
				rescue[i] = !reached[i];
		}
		unaided = padNavSteps[current][direction];
	}

	int target = padNavStep(rects, current, origin, haveOrigin, direction, rescue.empty() ? nullptr : &rescue);
	if (unaided >= 0 && target != unaided)
		sendToLog(LogLevel::Info, "Controller focus: reached a button no press led to, at %.0f,%.0f %.0fx%.0f\n",
		          rects[target].x, rects[target].y, rects[target].w, rects[target].h);

	// The pointer goes to the button, and the button is highlighted the way a
	// mouse arriving there highlights it -- whatever the script made of that.
	const RenderRect &to = rects[target];
	float x = to.x + to.w / 2, y = to.y + to.h / 2;
	addToPostponedEventChanges("move pointer to button", [this, x, y]() { movePadPointer(x, y, false); });
}

void ONScripter::movePadPointer(float x, float y, bool steered) {
	// Clamped to the picture: the script's areas are all inside it.
	x = std::clamp(x, 0.0f, static_cast<float>(window.script_width - 1));
	y = std::clamp(y, 0.0f, static_cast<float>(window.script_height - 1));
	padPointerX = x;
	padPointerY = y;
	padPointer        = true;
	padPointerSteered = steered;
	int wx = static_cast<int>(x), wy = static_cast<int>(y);
	window.translateScriptToWindowCoords(wx, wy);
	// SDL reports this as an ordinary mouse motion -- on Android too, where
	// it moves SDL's own pointer -- so everything that follows the mouse
	// follows the controller.
	window.setMousePosition(wx, wy);
}

void ONScripter::steerPadPointer() {
	float dx, dy;
	if (!joyCtrl.pointerStick(dx, dy)) {
		padPointerSteerNanos = 0;
		return;
	}
	const uint64_t now = highResolutionTicksNanos();
	padPointerVisibleUntilNanos = now + PadPointerLingerNanos;
	if (padPointerSteerNanos == 0 || !padPointer) {
		// Pick up from wherever the pointer is now.
		int x, y;
		onsGetMouseState(&x, &y);
		window.translateWindowToScriptCoords(x, y);
		padPointerX          = static_cast<float>(x);
		padPointerY          = static_cast<float>(y);
		padPointerSteerNanos = now;
		return;
	}
	const float seconds   = std::min(0.1f, static_cast<float>(now - padPointerSteerNanos) / 1e9f);
	padPointerSteerNanos  = now;
	// A gentle push for fine aim, a full one to cross the screen in about
	// a second: speed grows with the square of the deflection.
	const float magnitude = std::min(1.0f, std::sqrt(dx * dx + dy * dy));
	const float speed     = static_cast<float>(window.script_width) * magnitude * magnitude;
	if (magnitude <= 0)
		return;
	movePadPointer(padPointerX + dx / magnitude * speed * seconds, padPointerY + dy / magnitude * speed * seconds, true);
}

bool ONScripter::focusNeedsFrame(RenderRect &rect) {
	// Most buttons show they are highlighted: a sprite button with a second
	// cell switches to it, other buttons draw their highlighted image. A
	// sprite button with one cell -- the character portraits -- looks the
	// same either way, and a controller shows no pointer to tell where it is.
	if (!hoveringButton || !previouslyHoveredButtonLink)
		return false;
	ButtonLink *b = root_button_link.next;
	while (b && b != previouslyHoveredButtonLink)
		b = b->next;
	if (!b || b->select_rect.w <= 0 || b->select_rect.h <= 0)
		return false;
	if (b->button_type != ButtonLink::SPRITE_BUTTON && b->button_type != ButtonLink::EX_SPRITE_BUTTON)
		return false;
	if (b->button_type == ButtonLink::EX_SPRITE_BUTTON && b->exbtn_ctl)
		return false;
	AnimationInfo *anim = b->anim ? b->anim : &sprite_info[b->sprite_no];
	if (anim->num_of_cells >= 2)
		return false;
	rect = b->select_rect;
	return true;
}

void ONScripter::drawPadPointer() {
	// A plain arrow, the shape every pointer has, with its tip where the
	// pointer is: the position SDL holds for the mouse, in script units, as
	// the buttons are hovered from it. copyGPUImage adds the letterbox.
	if (!pad_pointer_gpu) {
		static constexpr const char *Shape[] = {
		    "B           ", "BB          ", "BWB         ", "BWWB        ", "BWWWB       ",
		    "BWWWWB      ", "BWWWWWB     ", "BWWWWWWB    ", "BWWWWWWWB   ", "BWWWWWWWWB  ",
		    "BWWWWWWWWWB ", "BWWWWWWBBBBB", "BWWWBWWB    ", "BWWBBWWB    ", "BWB  BWWB   ",
		    "BB   BWWB   ", "B     BWWB  ", "      BWWB  ", "       BB   "};
		constexpr int Width = 12, Height = 19;
		SDL_Surface *surface = onsCreateRGBSurface(0, Width, Height, 32, 0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000);
		if (!surface)
			return;
		auto *pixels = static_cast<uint32_t *>(surface->pixels);
		for (int row = 0; row < Height; row++) {
			for (int column = 0; column < Width; column++) {
				char c   = Shape[row][column];
				auto &px = pixels[row * (surface->pitch / 4) + column];
				px       = c == 'B' ? 0xFF000000 : c == 'W' ? 0xFFFFFFFF : 0x00000000;
			}
		}
		pad_pointer_gpu = gpu.copyImageFromSurface(surface);
		SDL_FreeSurface(surface);
		if (!pad_pointer_gpu)
			return;
	}
	int x, y;
	onsGetMouseState(&x, &y);
	window.translateWindowToScriptCoords(x, y);
	// Sized to the picture, as a mouse pointer is to the screen. The image
	// is scaled about its middle, so shift it to keep the tip on the point.
	const float scale = std::max(1.0f, window.script_height / 540.0f);
	const float grow  = (scale - 1) / 2;
	gpu.copyGPUImage(pad_pointer_gpu, nullptr, nullptr, screen_target, x + pad_pointer_gpu->w * grow,
	                 y + pad_pointer_gpu->h * grow, scale, scale);
}

void ONScripter::drawFocusFrame() {
	// Rectangles are drawn as given, so the letterbox is added here.
	RenderRect *clip = nullptr;
	float x = focusFrameRect.x, y = focusFrameRect.y;
	window.translateRendering(x, y, clip);
	constexpr float Thickness = 4, Outset = 4;
	const float left = x - Outset, top = y - Outset;
	const float width = focusFrameRect.w + 2 * Outset, height = focusFrameRect.h + 2 * Outset;
	auto frame = [&](float grow, float thickness, SDL_Color colour) {
		float l = left - grow, t = top - grow, w = width + 2 * grow, h = height + 2 * grow;
		GPU_RectangleFilled2(screen_target, GPU_Rect{l, t, w, thickness}, colour);
		GPU_RectangleFilled2(screen_target, GPU_Rect{l, t + h - thickness, w, thickness}, colour);
		GPU_RectangleFilled2(screen_target, GPU_Rect{l, t, thickness, h}, colour);
		GPU_RectangleFilled2(screen_target, GPU_Rect{l + w - thickness, t, thickness, h}, colour);
	};
	// A dark edge outside a light one, to stand out on any background.
	frame(Thickness, Thickness, SDL_Color{0, 0, 0, 160});
	frame(0, Thickness, SDL_Color{255, 236, 170, 235});
}

int ONScripter::buttonNumberToLinkIndex(int buttonNo) {
	int totalButtons = getTotalButtonCount();
	ButtonLink *button{root_button_link.next};
	for (int i = 0; i < totalButtons; i++) {
		if (!button) {
			return -1;
		}
		if (button->no == buttonNo) {
			return i;
		}
		button = button->next;
	}
	return -1;
}

int ONScripter::getTotalButtonCount() const {
	int totalButtonCount = 0;
	ButtonLink *button   = root_button_link.next;
	while (button) {
		button = button->next;
		++totalButtonCount;
	}
	return totalButtonCount;
}

namespace {

/**
 * The keyboard keys that ask for an engine action rather than send the script
 * a key. Everything else the keyboard does stays a key, read where it always
 * was, because the script asks for many of them by name.
 *
 * The modifiers are the ones held when the key is handled, as before: Alt+S is
 * skip, a bare S is not (it only clears skip, which keyPressEvent still reads
 * off the key itself).
 */
InputAction keyboardAction(SDL_Scancode key, const KeyState &keys) {
	switch (key) {
		case SDL_SCANCODE_S:
			return keys.opt ? InputAction::Skip : InputAction::None;
		case SDL_SCANCODE_A:
			return InputAction::Auto;
		case SDL_SCANCODE_M:
			return keys.opt ? InputAction::Mute : InputAction::None;
		case SDL_SCANCODE_E:
			return keys.opt ? InputAction::Screenshot : InputAction::None;
		case SDL_SCANCODE_F:
			return keys.opt ? InputAction::FpsOverlay : InputAction::Fullscreen;
		default:
			return InputAction::None;
	}
}

/**
 * The key an action carries into the key handler, for the actions that are a
 * script key underneath. The script reads these keys, so the action must
 * arrive as the key for the script to see the same thing it always has.
 */
SDL_Scancode actionKey(InputAction action) {
	switch (action) {
		case InputAction::Advance:
			return SDL_SCANCODE_RETURN;
		case InputAction::Backlog:
			return SDL_SCANCODE_H;
		case InputAction::Up:
			return SDL_SCANCODE_UP;
		case InputAction::Down:
			return SDL_SCANCODE_DOWN;
		case InputAction::Left:
			return SDL_SCANCODE_LEFT;
		case InputAction::Right:
			return SDL_SCANCODE_RIGHT;
		case InputAction::PageUp:
			return SDL_SCANCODE_PAGEUP;
		case InputAction::PageDown:
			return SDL_SCANCODE_PAGEDOWN;
		case InputAction::Auto:
			// The key auto mode has always been on. getkey-style script reads
			// of the last key keep seeing it.
			return SDL_SCANCODE_A;
		default:
			return SDL_SCANCODE_UNKNOWN;
	}
}

} // namespace

// returns true if should break out of the event loop
bool ONScripter::keyDownEvent(SDL_KeyboardEvent &event, EventProcessingState &state) {
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = onsKeyboardScancode(event);

	int last_ctrl_status = state.keyState.ctrl;

	// keyState.ctrl assignment can't be completely deferred due to caller requiring it; must at least pass the updates to caller
	switch (onsKeyboardScancode(event)) {
#ifdef MACOSX
		case SDL_SCANCODE_LGUI:
		case SDL_SCANCODE_RGUI:
			if (!ons_cfg_options.contains("skip-on-cmd"))
				break;
			if (onsKeyboardScancode(event) == SDL_SCANCODE_LGUI || onsKeyboardScancode(event) == SDL_SCANCODE_RGUI) {
				state.keyState.apple |= 1;
				onsKeyboardScancode(event) = SDL_SCANCODE_LCTRL;
			}
#endif
		case SDL_SCANCODE_RCTRL:
		case SDL_SCANCODE_LCTRL:
			if (onsKeyboardScancode(event) == SDL_SCANCODE_LCTRL || onsKeyboardScancode(event) == SDL_SCANCODE_RCTRL)
				if (skipIsAllowed()) {
					state.keyState.ctrl |= (onsKeyboardScancode(event) == SDL_SCANCODE_LCTRL ? 0x02 : 0x01);
					internal_slowdown_counter = 0; //maybe a slightly wrong place to do it
				}
			if (!skipIsAllowed())
				break; //Skip not allowed, exit
			if (last_ctrl_status != state.keyState.ctrl) {
				skip_effect = true; // allow short-circuiting the current effect with ctrl
				if (video_skip_mode == VideoSkip::Normal) {
					request_video_shutdown = true;
				}
			}
			//Ctrl key: do skip in text
			if (event_mode & (WAIT_INPUT_MODE | WAIT_TEXTOUT_MODE | WAIT_TEXTBTN_MODE)) {
				state.buttonState.set(0);

				if (event_mode & WAIT_WAIT_MODE) {
					for (const auto &a : fetchConstantRefreshActions<WaitAction>()) a->terminate();
				}
				if (event_mode & WAIT_DELAY_MODE) {
					for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
				}

				addToPostponedEventChanges("play click voice", [this]() { playClickVoice(); });
				stopCursorAnimation(clickstr_state);
				return true;
			}
			if (event_mode & (WAIT_SLEEP_MODE)) {
				stopCursorAnimation(clickstr_state);
				return true;
			}
			break;
		case SDL_SCANCODE_RALT:
			state.keyState.opt |= 0x01;
			break;
		case SDL_SCANCODE_LALT:
			state.keyState.opt |= 0x02;
			break;
		case SDL_SCANCODE_RSHIFT:
			state.keyState.shift |= 0x01;
			break;
		case SDL_SCANCODE_LSHIFT:
			state.keyState.shift |= 0x02;
			break;
		default:
			break;
	}

	return false;
}

void ONScripter::keyUpEvent(SDL_KeyboardEvent &event, EventProcessingState &state) {
	if (event_mode & WAIT_BUTTON_MODE)
		last_keypress = onsKeyboardScancode(event);

	switch (onsKeyboardScancode(event)) {
#ifdef MACOSX
		case SDL_SCANCODE_LGUI:
		case SDL_SCANCODE_RGUI:
			if (!ons_cfg_options.contains("skip-on-cmd"))
				break;
			state.keyState.apple &= ~1;
#endif
		case SDL_SCANCODE_RCTRL:
			state.keyState.ctrl &= ~0x01;
			break;
		case SDL_SCANCODE_LCTRL:
			state.keyState.ctrl &= ~0x02;
			break;
		case SDL_SCANCODE_RALT:
			state.keyState.opt &= ~0x01;
			break;
		case SDL_SCANCODE_LALT:
			state.keyState.opt &= ~0x02;
			break;
		case SDL_SCANCODE_RSHIFT:
			state.keyState.shift &= ~0x01;
			break;
		case SDL_SCANCODE_LSHIFT:
			state.keyState.shift &= ~0x02;
			break;
		default:
			break;
	}
}

// returns true if should break out of the event loop
bool ONScripter::keyPressEvent(SDL_KeyboardEvent &event, EventProcessingState &state, InputAction action) {
	//reset the button state
	state.buttonState.reset();
	state.buttonState.down_flag = false;

	// A controller or a gesture names its action. A keyboard names a key, and
	// the keys that mean an engine action rather than a script key are read
	// as that action here, with the modifiers as they stand now.
	if (action == InputAction::None)
		action = keyboardAction(onsKeyboardScancode(event), state.keyState);

	if (automode_flag)
		return checkClearAutomode(state, event.type == SDL_KEYUP);

	if (event.type == SDL_KEYUP) {
		//'m' is for mute (toggle)
		if (action == InputAction::Mute && !state.keyState.ctrl) {
			addToPostponedEventChanges("setVolumeMute", [this]() {
				if (!script_mute) {
					volume_on_flag = !volume_on_flag;
					setVolumeMute(!volume_on_flag);
					sendToLog(LogLevel::Info, "turned %s volume mute\n", !volume_on_flag ? "on" : "off");
				} else {
					sendToLog(LogLevel::Info, "disallowed atm");
				}
			});
		}

		if (action == InputAction::Screenshot) {
			needs_screenshot = true;
		}

#if !defined(IOS) && !defined(DROID)
		if (action == InputAction::FpsOverlay && !state.keyState.ctrl) {
			addToPostponedEventChanges("toggle fps overlay", [this]() { toggleFpsOverlay(); });
			state.keyState.pressedFlag = true;
			return false;
		}
#endif
	}

	// 's', Return, Enter, or Space will clear (regular) skip mode
	// Yes, just 's' without the modifiers to make it easier.
	if ((event.type == SDL_KEYUP) &&
	    (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_SPACE ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_S ||
	     action == InputAction::Skip)) {
		if (checkClearSkip(state))
			return true;
	}

	// i to spew some debug information
	/*if (event.type == SDL_KEYUP && onsKeyboardScancode(event) == SDL_SCANCODE_i) {
		sendToLog(LogLevel::Error, "Last executed command lines:\n");
		for (auto &log : script_h.debugCommandLog)
			sendToLog(LogLevel::Error, "%s\n", log.c_str());
	}*/

	if (checkClearTrap((onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	                    onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	                    onsKeyboardScancode(event) == SDL_SCANCODE_SPACE),
	                   onsKeyboardScancode(event) == SDL_SCANCODE_ESCAPE))
		return true;

	//so many ways to 'left-click' a button
	if ((event_mode & WAIT_BUTTON_MODE) &&
	    (((event.type == SDL_KEYUP || btndown_flag) &&
	      ((!getenter_flag && onsKeyboardScancode(event) == SDL_SCANCODE_RETURN) ||
	       (!getenter_flag && onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER))) ||
	     ((spclclk_flag || !useescspc_flag) &&
	      onsKeyboardScancode(event) == SDL_SCANCODE_SPACE))) {
		if (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
		    onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
		    (spclclk_flag && onsKeyboardScancode(event) == SDL_SCANCODE_SPACE)) {
			state.buttonState.set(hoveringButton ? hoveredButtonNumber : 0);
			if (event.type == SDL_KEYDOWN)
				state.buttonState.down_flag = true;
		} else {
			state.buttonState.set(0);
		}
		skip_effect = true;
		if (video_skip_mode == VideoSkip::Normal) {
			request_video_shutdown = true;
		}

		if (event_mode & WAIT_DELAY_MODE) {
			for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
		}

		addToPostponedEventChanges("play click voice", [this]() { playClickVoice(); });
		stopCursorAnimation(clickstr_state);
		return true;
	}

	if (event.type == SDL_KEYDOWN)
		return false;

	if ((event_mode & (WAIT_INPUT_MODE | WAIT_BUTTON_MODE)) &&
	    (autoclick_time == 0 || (event_mode & WAIT_BUTTON_MODE))) {
		//Esc is for 'right-click' (sometimes)
		if (!useescspc_flag && onsKeyboardScancode(event) == SDL_SCANCODE_ESCAPE) {
			state.buttonState.set(-1);
		} else if (useescspc_flag && onsKeyboardScancode(event) == SDL_SCANCODE_ESCAPE) {
			state.buttonState.set(-10);
		} else if (!spclclk_flag && useescspc_flag && onsKeyboardScancode(event) == SDL_SCANCODE_SPACE) {
			state.buttonState.set(-11);
		}
		//'h' or left-arrow for page-up
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_LEFT) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_H) &&
		         ((event_mode & WAIT_TEXT_MODE) ||
		          (usewheel_flag && !getcursor_flag &&
		           (event_mode & WAIT_BUTTON_MODE)))) {
			state.buttonState.set(-2);
		}
		//'l' or right-arrow for page-down
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_RIGHT) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_L) &&
		         ((enable_wheeldown_advance_flag &&
		           (event_mode & WAIT_TEXT_MODE)) ||
		          (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
			if (event_mode & WAIT_TEXT_MODE) {
				state.buttonState.set(0);
			} else {
				state.buttonState.set(-3);
			}
		}
		//'k', 'p', or up-arrow for shift to mouseover next button
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_UP) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_K ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_P) &&
		         (event_mode & WAIT_BUTTON_MODE)) {
			addToPostponedEventChanges("shiftHoveredButtonInDirection", [this]() {
				shiftHoveredButtonInDirection(1);
			});
			return false;
		}
		//'j', 'n', or down-arrow for shift to mouseover previous button
		else if (((!getcursor_flag && onsKeyboardScancode(event) == SDL_SCANCODE_DOWN) ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_J ||
		          onsKeyboardScancode(event) == SDL_SCANCODE_N) &&
		         (event_mode & WAIT_BUTTON_MODE)) {
			addToPostponedEventChanges("shiftHoveredButtonInDirection", [this]() {
				shiftHoveredButtonInDirection(-1);
			});
			return false;
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_UP || onsKeyboardScancode(event) == SDL_SCANCODE_DOWN || onsKeyboardScancode(event) == SDL_SCANCODE_LEFT || onsKeyboardScancode(event) == SDL_SCANCODE_RIGHT) &&
		           ((enable_wheeldown_advance_flag && (event_mode & WAIT_TEXT_MODE)) ||
		            (usewheel_flag && (event_mode & WAIT_BUTTON_MODE)))) {
			addToPostponedEventChanges("change scrollable hovered element", [this, event]() {
				Direction d = getDirection(onsKeyboardScancode(event));
				auto shiftSprites = [&](AnimationInfo *sprites) {
					for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
						AnimationInfo *sptr = &sprites[i];
						if (sptr->visible && sptr->exists && sptr->scrollableInfo.isSpecialScrollable)
							changeScrollableHoveredElement(sptr, d);
					}
				};
				shiftSprites(sprite_info);
				shiftSprites(sprite2_info);
			});
		} else if (getpageup_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_PAGEUP)) {
			state.buttonState.set(-12);
		} else if (getpagedown_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_PAGEDOWN)) {
			state.buttonState.set(-13);
		} else if ((getenter_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN)) ||
		           (getenter_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER))) {
			state.buttonState.set(-19);
		} else if (gettab_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_TAB)) {
			state.buttonState.set(-20);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_UP)) {
			state.buttonState.set(-40);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_RIGHT)) {
			state.buttonState.set(-41);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_DOWN)) {
			state.buttonState.set(-42);
		} else if (getcursor_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_LEFT)) {
			state.buttonState.set(-43);
		} else if (getinsert_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_INSERT)) {
			state.buttonState.set(-50);
		} else if (getzxc_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_Z)) {
			state.buttonState.set(-51);
		} else if (getzxc_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_X)) {
			state.buttonState.set(-52);
		} else if (getzxc_flag && (onsKeyboardScancode(event) == SDL_SCANCODE_C)) {
			state.buttonState.set(-53);
		} else if (getfunction_flag) {
			if (onsKeyboardScancode(event) == SDL_SCANCODE_F1)
				state.buttonState.set(-21);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F2)
				state.buttonState.set(-22);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F3)
				state.buttonState.set(-23);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F4)
				state.buttonState.set(-24);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F5)
				state.buttonState.set(-25);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F6)
				state.buttonState.set(-26);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F7)
				state.buttonState.set(-27);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F8)
				state.buttonState.set(-28);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F9)
				state.buttonState.set(-29);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F10)
				state.buttonState.set(-30);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F11)
				state.buttonState.set(-31);
			else if (onsKeyboardScancode(event) == SDL_SCANCODE_F12)
				state.buttonState.set(-32);
		}
		if (state.buttonState.valid_flag) {
			stopCursorAnimation(clickstr_state);
			return true;
		}
	};

	//catch 'left-button click' that fell through?
	if ((event_mode & WAIT_INPUT_MODE) && !state.keyState.pressedFlag &&
	    (autoclick_time == 0 || (event_mode & WAIT_BUTTON_MODE))) {
		//check for "button click"
		if (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
		    onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
		    onsKeyboardScancode(event) == SDL_SCANCODE_SPACE) {
			state.keyState.pressedFlag = true;
			skip_effect                = true;
			if (video_skip_mode == VideoSkip::Normal) {
				request_video_shutdown = true;
			}
			state.buttonState.set(0);

			if (event_mode & WAIT_DELAY_MODE) {
				for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
			}

			addToPostponedEventChanges("play click voice", [this]() { playClickVoice(); });
			stopCursorAnimation(clickstr_state);

			return true;
		}
	}

	if ((event_mode & (WAIT_INPUT_MODE | WAIT_TEXTBTN_MODE | WAIT_TEXTOUT_MODE)) &&
	    !state.keyState.pressedFlag) {
		//'s' is for skip mode
		if (action == InputAction::Skip &&
		    !automode_flag && !state.keyState.ctrl && skipIsAllowed()) {
			if (!(state.skipMode & SKIP_NORMAL))
				skip_effect = true; // short-circuit a current effect
			state.skipMode |= SKIP_NORMAL;
			internal_slowdown_counter = 0; //maybe a slightly wrong place to do it
			                               //if (onsKeyboardScancode(event) == SDL_SCANCODE_D) state.skipMode |= SKIP_SUPERSKIP; // rocket engines engaged
			//sendToLog(LogLevel::Info, "toggle skip to true\n");
			state.keyState.pressedFlag = true;
			if (video_skip_mode == VideoSkip::Normal) {
				request_video_shutdown = true;
			}
			state.buttonState.set(0);

			if (event_mode & WAIT_WAIT_MODE) {
				for (const auto &a : fetchConstantRefreshActions<WaitAction>()) a->terminate();
			}
			if (event_mode & WAIT_DELAY_MODE) {
				for (const auto &a : fetchConstantRefreshActions<DelayAction>()) a->terminate();
			}

			stopCursorAnimation(clickstr_state);

			return true;
		}
		//'a' is for automode
		if (action == InputAction::Auto &&
		    !state.keyState.ctrl && mode_ext_flag && !automode_flag) {
			addToPostponedEventChanges("change to automode", [this]() { eventCallbackRequired = true; automode_flag = true; });
			state.skipMode &= ~SKIP_NORMAL;
			sendToLog(LogLevel::Info, "change to automode\n");
			state.keyState.pressedFlag = true;
			state.buttonState.set(0);
			stopCursorAnimation(clickstr_state);

			return true;
		}
	}

#if !defined(IOS) && !defined(DROID)
	//'f' is for fullscreen toggle
	if (action == InputAction::Fullscreen && !state.keyState.ctrl) {
		addToPostponedEventChanges("change window mode", []() {
			window.changeMode(true, false, !window.getFullscreen());
		});
	}
#endif

	//using insani's skippable wait
	if ((event_mode & WAIT_SLEEP_MODE) && (onsKeyboardScancode(event) == SDL_SCANCODE_S || action == InputAction::Skip) && skipIsAllowed()) {
		state.skipMode |= SKIP_TO_WAIT;
		state.skipMode &= ~SKIP_NORMAL;
		state.keyState.pressedFlag = true;
	}
	if ((state.skipMode & SKIP_TO_WAIT) &&
	    (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_SPACE)) {
		state.skipMode &= ~SKIP_TO_WAIT;
		state.keyState.pressedFlag = true;
	}
	if ((event_mode & WAIT_TEXTOUT_MODE) && skipIsAllowed() &&
	    (onsKeyboardScancode(event) == SDL_SCANCODE_RETURN ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_KP_ENTER ||
	     onsKeyboardScancode(event) == SDL_SCANCODE_SPACE)) {
		state.skipMode |= (SKIP_TO_WAIT | SKIP_TO_EOL);
		state.keyState.pressedFlag = true;
	}

	if ((onsKeyboardScancode(event) == SDL_SCANCODE_F1) && (version_str != nullptr)) {
		//F1 is for Help (on Windows), so show the About dialog box
		addToPostponedEventChanges("display message box", [this]() {
			window.showSimpleMessageBox(SDL_MESSAGEBOX_INFORMATION, "About", version_str);
		});

		state.keyState.pressedFlag = true;
	}

	return false;
}

void ONScripter::translateKeyDownEvent(SDL_Event &event, EventProcessingState &state, bool &ret, bool ctrl_toggle, InputAction action) {
	if (state.skipMode & SKIP_SUPERSKIP)
		return;
	// A real key, not an action standing in for one: the keyboard is in use.
	if (action == InputAction::None)
		padPointer = false;

	ret                  = keyDownEvent(event.key, state);
	bool new_ctrl_toggle = ctrl_toggle ^ (state.keyState.ctrl != 0);
	//allow skipping sleep waits with start of ctrl keydown
	ret |= (event_mode & WAIT_SLEEP_MODE) && new_ctrl_toggle;
	if (btndown_flag)
		ret |= keyPressEvent(event.key, state, action);
	addToPostponedEventChanges([this, state]() {
		keyState             = state.keyState;
		current_button_state = state.buttonState;
		skip_mode            = state.skipMode;
	});
	if (skip_mode != state.skipMode || keyState.ctrl != state.keyState.ctrl)
		eventCallbackRequired = true;
}

void ONScripter::translateKeyUpEvent(SDL_Event &event, EventProcessingState &state, bool &ret, InputAction action) {
	if (state.skipMode & SKIP_SUPERSKIP)
		return;

	keyUpEvent(event.key, state);
	ret = keyPressEvent(event.key, state, action);
	addToPostponedEventChanges([this, state]() {
		keyState             = state.keyState;
		current_button_state = state.buttonState;
		skip_mode            = state.skipMode;
	});
	if (skip_mode != state.skipMode || keyState.ctrl != state.keyState.ctrl)
		eventCallbackRequired = true;
}

/**
 * Does what an action asks, through the route the engine already had for it.
 *
 * Back, Menu and JumpToLine are clicks: they go through clickEvent like a mouse
 * button, at the last pointer position, and a press only counts while the
 * script wants presses (btndown), as for the mouse. Everything else arrives at
 * the key handler as the key it stands for -- or none, for the engine's own
 * toggles -- with the action attached, so the timing of each one (presses,
 * releases, the skip and auto toggles) is exactly what a key had.
 */
void ONScripter::performAction(InputAction action, bool down, EventProcessingState &state, bool &ret, bool ctrl_toggle,
                               ActionOrigin origin) {
	if (action == InputAction::None || action >= InputAction::Count)
		return;

	// Every handler sees the same event, so this must be idempotent.
	if (origin != ActionOrigin::Repeat && inputActionRepeats(action)) {
		constexpr uint64_t FirstRepeatNanos = 400'000'000;
		if (down && heldAction.action != action) {
			heldAction = {action, highResolutionTicksNanos() + FirstRepeatNanos, 0, origin == ActionOrigin::Stick};
		} else if (!down && heldAction.action == action) {
			heldAction = {};
		}
		// Moving happens on the press, as a whole key press, so it answers at
		// once and the repeats that follow keep the same rhythm. The release
		// only ends the hold.
		if (down) {
			performAction(action, true, state, ret, ctrl_toggle, ActionOrigin::Repeat);
			performAction(action, false, state, ret, ctrl_toggle, ActionOrigin::Repeat);
		}
		return;
	}
	if (state.skipMode & SKIP_SUPERSKIP)
		return;

	// With the controller driving the pointer on a screen of buttons, Advance
	// is a left click where the pointer is, as a mouse's would be: areas the
	// script reads by position answer to it as they do to the mouse.
	if (action == InputAction::Advance && padPointer && (event_mode & WAIT_BUTTON_MODE)) {
		if (down && !btndown_flag)
			return;
		int x, y;
		onsGetMouseState(&x, &y);
		window.translateWindowToScriptCoords(x, y);
		ret = clickEvent(state, true, false, false, !down, down, x, y, false);
		addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; skip_mode = state.skipMode; });
		return;
	}

	if (inputActionIsClick(action)) {
		if (down && !btndown_flag)
			return;
		bool middle = action == InputAction::JumpToLine;
		ret = clickEvent(state, false, !middle, middle, !down, down, state.buttonState.x, state.buttonState.y, false);
		addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; skip_mode = state.skipMode; });
		return;
	}

	// A controller has no mouse. On a screen waiting for a button its
	// directions move a focus -- the engine's highlighted button -- to the
	// nearest button that way, and Advance (Enter) clicks it, as Enter always
	// has. Nothing here reaches the script as a key it did not ask for.
	//
	// Two kinds of screen keep the arrows: where the script reads them itself
	// (getcursor) they go to it as the keys it reads, and where they drive a
	// scrollable list -- the backlog -- Up and Down move through the list.
	bool isHorizontal = action == InputAction::Left || action == InputAction::Right;
	bool isVertical   = action == InputAction::Up || action == InputAction::Down;
	if ((isHorizontal || isVertical) && (event_mode & WAIT_BUTTON_MODE)) {
		bool listOnScreen = false;
		for (auto *sprites : {sprite_info, sprite2_info}) {
			for (int i = 0; i < MAX_SPRITE_NUM && !listOnScreen; ++i)
				listOnScreen = sprites[i].visible && sprites[i].exists && sprites[i].scrollableInfo.isSpecialScrollable;
		}
		if (listOnScreen && isVertical) {
			if (down) {
				Direction direction = action == InputAction::Up ? Direction::UP : Direction::DOWN;
				addToPostponedEventChanges("move through list", [this, direction]() {
					padPointer = false;
					if (hoveringButton)
						doHoverButton(false, -1, -1, nullptr);
					for (auto *sprites : {sprite_info, sprite2_info}) {
						for (int i = 0; i < MAX_SPRITE_NUM; ++i) {
							AnimationInfo *sptr = &sprites[i];
							if (sptr->visible && sptr->exists && sptr->scrollableInfo.isSpecialScrollable)
								changeScrollableHoveredElement(sptr, direction);
						}
					}
				});
			}
			return;
		}
		if (!getcursor_flag || listOnScreen) {
			if (down)
				moveButtonFocus(isHorizontal, action == InputAction::Right || action == InputAction::Down);
			return;
		}
	}

	SDL_Event key{};
	key.type                     = down ? SDL_KEYDOWN : SDL_KEYUP;
	key.key.type                 = down ? SDL_KEYDOWN : SDL_KEYUP;
	onsKeyboardScancode(key.key) = actionKey(action);
	if (down)
		translateKeyDownEvent(key, state, ret, ctrl_toggle, action);
	else
		translateKeyUpEvent(key, state, ret, action);
}

bool ONScripter::mainThreadDowntimeProcessing(bool essentialProcessingOnly) {

	bool didSomething{false};
	if (essentialProcessingOnly && allow_rendering)
		serviceMemoryBudget();

	// Load chunk call
	// Check loadGPUImageByChunks if you want to use this.
	/*if (imageLoader.isActive && !imageLoader.isLoaded) {
		imageLoader.loadChunk();
		didSomething = true;
	}*/

	if (allow_rendering && !essentialProcessingOnly) {
		if (video_skip_mode == VideoSkip::NotPlaying)
			didSomething |= serviceImageAssets();
		didSomething |= gpu.handleScheduledJobs();
	}

	return didSomething;
}

void ONScripter::handleRegisteredActions(uint64_t ns) {
	Lock lock(&ons.registeredCRActions);
	auto action = registeredCRActions.begin();
	while (action != registeredCRActions.end()) {
		std::shared_ptr<ConstantRefreshAction> a = *action;
		a->advance(ns);
		if (a->terminated || a->expired()) {
			a->onExpired();
			action = registeredCRActions.erase(action);
			continue;
		} else {
			a->run();
		}
		++action;
	}
}

void ONScripter::advanceGameState(uint64_t ns) {
	current_game_state_advance_nanos = ns;

	serviceDiscordPresence();

	handleRegisteredActions(ns);
	camera.update(static_cast<unsigned int>(ns / 1000000));

	// update animation clocks
	advanceAIclocks(ns);

	// should we make this a function?
	for (auto &ss : spritesets) {
		if (ss.second.warpAmplitude != 0) {
			ss.second.warpClock.tickNanos(ns);
			fillCanvas(true, true);
			flush(refreshMode());
		}
	}

	if (warpAmplitude != 0) {
		warpClock.tickNanos(ns);
		fillCanvas(true, true);
		flush(refreshMode());
	}

	dlgCtrl.advanceDialogueRendering(ns);

	dynamicProperties.advanceNanos(ns);
	dynamicProperties.apply();
}

void ONScripter::constantRefresh() {

	if (proceedAnimation() >= 0) {
		if (!before_dirty_rect_scene.isEmpty() || !before_dirty_rect_hud.isEmpty() || camera.has_moved) {
			flush(refreshMode() |
			          (draw_cursor_flag ? REFRESH_CURSOR_MODE : 0) |
			          REFRESH_BEFORESCENE_MODE,
			      &before_dirty_rect_scene.bounding_box_script,
			      &before_dirty_rect_hud.bounding_box_script,
			      false, true);
		}
	}

	bool effectIsOver = false;
	if (effect_current) {
		if (!effect_set) {
			bool terminateEffect = setEffect();
			if (terminateEffect)
				effect_current = nullptr;
			else {
				effect_set = true;
				if (effectskip_flag) {
					if (!skip_enabled)
						event_mode |= WAIT_INPUT_MODE;
					skip_effect = false;
				}
			}
		}
	}
	if (effect_current) {
		if (effectskip_flag && skip_effect && skip_enabled) {
			effect_counter = effect_duration;
			fillCanvas();
		}
		effectIsOver = !doEffect();
		/*sendToLog(LogLevel::Info, "effect_current: %p, effect_set: %i, effectIsOver: %i, pre_screen_render %i, constant_refresh_mode %i\n", effect_current, effect_set, effectIsOver, pre_screen_render, constant_refresh_mode);*/
	}

	RenderRect *hud_rect, *scene_rect;

	if (effectIsOver) {
		hud_rect = scene_rect = nullptr;
	} else if (!effect_current) {
		hud_rect   = &before_dirty_rect_hud.bounding_box_script;
		scene_rect = &before_dirty_rect_scene.bounding_box_script;
	} else {
		// ... do we actually use these rects in the case of effect_current?
		hud_rect   = &dirty_rect_hud.bounding_box_script;
		scene_rect = &dirty_rect_scene.bounding_box_script;
	}

	if (effect_current) {
		if (!pre_screen_render && !effectIsOver)
			errorAndExit("Neither pre_screen_render nor effectIsOver are set during the effect");
		// It is OK to pass refresh modes in here while effect is ongoing, because pre_screen_render should be set here, therefore, nothing new will be created
		// In fact, even REFRESH_BEFORESCENE_MODE is not needed until last_call
		flush(CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE, scene_rect, hud_rect, effect_rect_cleanup, false);
	} else if (display_mode & DISPLAY_MODE_TEXT) {
		//When we are in DISPLAY_MODE_TEXT (and normal mode) we don't clear our rects.
		//This is incorrect (due to animations/quakes) for cr. Make sure we at least have this part in CR
		addTextWindowClip(before_dirty_rect_hud);
		//Our CR mode is always resetted due to specific style of CR.
		//alphaBlendText gives proper hud_gpu to us, but we (may) update it with our cursors
		if (constant_refresh_mode != REFRESH_NONE_MODE)
			constant_refresh_mode |= (REFRESH_TEXT_MODE | REFRESH_WINDOW_MODE);
		flush(constant_refresh_mode | CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE, scene_rect, hud_rect, true, false);
	} else {
		flush(constant_refresh_mode | CONSTANT_REFRESH_MODE | REFRESH_BEFORESCENE_MODE, scene_rect, hud_rect, true, false);
	}

	if (effectIsOver) {
		effect_current = nullptr;
		event_mode &= ~(WAIT_INPUT_MODE);
	}

	constant_refresh_mode     = REFRESH_NONE_MODE;
	constant_refresh_executed = true;
}

ONScripter::EventProcessingState::EventProcessingState(unsigned int _handler) {
	keyState    = ons.keyState;
	buttonState = ons.current_button_state;
	skipMode    = ons.skip_mode;
	eventMode   = ons.event_mode;
	handler     = _handler;
}

void ONScripter::runEventLoop() {
	Lock lock(&ons.registeredCRActions);

	SDL_Event eventStorage{};
	SDL_Event *event = &eventStorage;
	bool started_in_automode = automode_flag;

	while (true) {
		*event = localEventQueue.back();
		localEventQueue.pop_back();

		// A stick becomes a press or a release of an action here, once, before
		// any handler sees it. The translation remembers the stick's last
		// direction, so done per handler only the first handler saw the move,
		// and the one actually waiting for input could miss it.
		PadInput stick;
		bool isStick{false};
#if ONS_USE_SDL3
		if (event->type == SDL_EVENT_GAMEPAD_AXIS_MOTION) {
			// The SDL gamepad API normalises the axes, so this holds on
			// Android and iOS too.
			stick   = joyCtrl.transGamepadAxis(event->gaxis);
			isStick = true;
		}
#endif
#if !defined(IOS) && !defined(DROID)
		if (event->type == SDL_JOYAXISMOTION) {
			stick   = joyCtrl.transAxis(event->jaxis);
			isStick = true;
		}
#endif
		if (isStick) {
			SDL_Event actionEvent{};
			actionEvent.type       = ONS_ACTION_EVENT;
			actionEvent.user.code  = static_cast<int>(stick.action);
			actionEvent.user.data1 = stick.down ? reinterpret_cast<void *>(1) : nullptr;
			actionEvent.user.data2 = reinterpret_cast<void *>(static_cast<uintptr_t>(ActionOrigin::Stick));
			*event                 = actionEvent;
		}

		endOfEventBatch = false;

		if (exitCode.load(std::memory_order_relaxed) != ExitType::None) {
			ons.requestQuit(exitCode);
			return; //dummy
		}

		bool ret{false};
		bool ctrl_toggle{keyState.ctrl != 0};
		bool chunk_reported_return{false};

		bool mouseMotionHandlingDone{false};
		int defaultEventMode{event_mode};

		for (unsigned int handler = 0; handler <= registeredCRActions.size(); handler++) {
			ret = false;
			if (handler == registeredCRActions.size()) {
				event_mode = defaultEventMode;
				if (isWaitingForUserInput() || isWaitingForUserInterrupt()) {
					if (isInputEvent(event->type)) {
						// There should be more, I think
						assert(!((event_mode & WAIT_BUTTON_MODE) || ((event_mode & WAIT_INPUT_MODE) && !effect_current)));
						continue;
					}
				}
			} else {
				const auto &action = registeredCRActions[handler];
				event_mode         = action->eventMode();
				if (!action->handlesEvent(event->type)) {
					// this event type is not handled by this handler
					continue;
				}
			}

			// Handle event with this event_mode
			{
				EventProcessingState state(handler);

				switch (event->type) {
					case SDL_MOUSEMOTION:
						if (mouseMotionHandlingDone)
							break;
						mouseMotionHandlingDone = ret = mouseMoveEvent(event->motion, state);
						addToPostponedEventChanges([this, state]() {
							current_button_state = state.buttonState;
							if (cursorAutoHide) {
								lastCursorMove = ticksNow;
								cursorState(true);
							}
						});
						break;

#if defined(IOS) || defined(DROID)
					case ONS_MULTIGESTURE_EVENT:
#if !defined(ONS_USE_SDL3)
						// Such a thing called crapdroid sends erratic move events on move attempts
						// with a distance of less than 0.00X smth. Here we try to ignore them to some level,
						// since we use gesture events to protect us from accidental r-click (double-tap) during
						/// the scrolling.
						if (std::fabs(event->mgesture.dDist) < 0.01 && std::fabs(event->mgesture.dTheta) < 0.01)
							break;
#endif
					case SDL_FINGERDOWN:
						if (event->type == SDL_FINGERDOWN && !btndown_flag)
							break;
					case SDL_FINGERUP:
						if (state.skipMode & SKIP_SUPERSKIP)
							break;
						ret = touchEvent(*event, state);
						addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; skip_mode = state.skipMode; });
						break;
#else

					case SDL_MOUSEBUTTONDOWN:
						if (state.skipMode & SKIP_SUPERSKIP)
							break;
						if ((event_mode & WAIT_BUTTON_MODE) && event->button.button == SDL_BUTTON_LEFT) {
							int x = event->button.x;
							int y = event->button.y;
							window.translateWindowToScriptCoords(x, y);
							if (beginScrollableScrollbarDrag(x, y))
								break;
						}
						if (!btndown_flag)
							break;
						/* fall through */
					case SDL_MOUSEBUTTONUP:
						if (state.skipMode & SKIP_SUPERSKIP)
							break;
						ret = mousePressEvent(event->button, state);
						addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; skip_mode = state.skipMode; });
						break;

#endif

					case SDL_MOUSEWHEEL:
						ret = mouseScrollEvent(event->wheel, state);
						addToPostponedEventChanges([this, state]() { current_button_state = state.buttonState; });
						break;

					case SDL_JOYDEVICEADDED:
						joyCtrl.handleDeviceAdded(event->jdevice.which);
						ret = true;
						break;

					case SDL_JOYDEVICEREMOVED:
						joyCtrl.handleDeviceRemoved(event->jdevice.which);
						ret = true;
						break;

#if ONS_USE_SDL3
					case SDL_EVENT_GAMEPAD_ADDED:
						joyCtrl.handleDeviceAdded(event->gdevice.which);
						ret = true;
						break;

					case SDL_EVENT_GAMEPAD_REMOVED:
						joyCtrl.handleDeviceRemoved(event->gdevice.which);
						ret = true;
						break;

					// Controllers never pretend to be a keyboard: each input is
					// resolved to an action, and the action does the rest.
					case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
					case SDL_EVENT_GAMEPAD_BUTTON_UP:
						performAction(joyCtrl.transGamepadButton(event->gbutton.button, event->gbutton.which),
						              event->type == SDL_EVENT_GAMEPAD_BUTTON_DOWN, state, ret, ctrl_toggle);
						break;

#endif

					case SDL_JOYBUTTONDOWN:
					case SDL_JOYBUTTONUP:
						performAction(joyCtrl.transButton(event->jbutton.button, event->jbutton.which),
						              event->type == SDL_JOYBUTTONDOWN, state, ret, ctrl_toggle);
						break;

					case SDL_JOYHATMOTION: {
						// A hat reports only the release, so it cannot be held:
						// perform it as one whole press, outside the hold tracking.
						auto action = joyCtrl.transHat(event->jhat.value, event->jhat.which);
						performAction(action, true, state, ret, ctrl_toggle, ActionOrigin::Repeat);
						performAction(action, false, state, ret, ctrl_toggle, ActionOrigin::Repeat);
						break;
					}

					case SDL_KEYDOWN:
						translateKeyDownEvent(*event, state, ret, ctrl_toggle);
						break;

					case SDL_KEYUP:
						translateKeyUpEvent(*event, state, ret);
						break;

					case ONS_ACTION_EVENT:
						// An action asked for directly: by the platform layer (the
						// Android gestures and Back), by a stick, or by a held action
						// repeating. code is the action, data1 is non-null for a
						// press and null for a release, data2 the ActionOrigin.
						performAction(static_cast<InputAction>(event->user.code), event->user.data1 != nullptr,
						              state, ret, ctrl_toggle,
						              static_cast<ActionOrigin>(reinterpret_cast<uintptr_t>(event->user.data2)));
						break;


					case ONS_EVENT_BATCH_END:
						endOfEventBatch = true;
						ret             = true;
						break;

					case ONS_CHUNK_EVENT:
						flushEventSub(*event);
						//sendToLog(LogLevel::Info, "ONS_CHUNK_EVENT %d: %x %d %x\n", event.user.code, wave_sample[0], automode_flag, event_mode);
						if (event->user.code != 0 || !(event_mode & WAIT_VOICE_MODE))
							break;
						event_mode &= ~WAIT_VOICE_MODE;

						chunk_reported_return = true;
						// Falls through -- will return from waitEvent (prematurely) after doing a final UPKEEP

					case ONS_UPKEEP_EVENT:
						if ((event_mode & WAIT_VOICE_MODE) && wave_sample[0] && Mix_Playing(0) && !Mix_Paused(0)) {
							break;
						}

						if (!automode_flag && started_in_automode && clickstr_state != CLICK_NONE) {
							started_in_automode = false;
							break;
						}

						if ((event_mode & (WAIT_INPUT_MODE | WAIT_BUTTON_MODE)) &&
						    (clickstr_state == CLICK_WAIT || clickstr_state == CLICK_NEWPAGE)) {
							playClickVoice();
							stopCursorAnimation(clickstr_state);
						}
						ret = chunk_reported_return;
						break; //will return right after this event in ONS_EVENT_BATCH_END, possibly breaks a call from fade event

#if defined(IOS) || defined(DROID)
					case SDL_APP_WILLENTERBACKGROUND:
						// This gets called when the user hits the home button, or gets a call.
						window.setActiveState(false);
						allow_rendering = false;
						sendToLog(LogLevel::Info, "Entering background\n");
						break;
					case SDL_APP_DIDENTERBACKGROUND:
						sendToLog(LogLevel::Info, "Entered background\n");
						break;
					case SDL_APP_WILLENTERFOREGROUND:
						sendToLog(LogLevel::Info, "Leaving background\n");
						break;
					case SDL_APP_DIDENTERFOREGROUND:
						// Your app is interactive and getting CPU again.
						window.setActiveState(true);
						allow_rendering = true;
						markRetainedRainSceneStaticDirty();
						before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
						sendToLog(LogLevel::Info, "Left background\n");
						break;
					case SDL_APP_LOWMEMORY:
						sendToLog(LogLevel::Info, "Received low memory warning\n");
						break;
#endif

					case SDL_USEREVENT:
						if (event->user.code == ONS_MUSIC_EVENT ||
						    event->user.code == ONS_SEQMUSIC_EVENT)
							flushEventSub(*event);
						break;

#if defined(ONS_USE_SDL3)
					case SDL_WINDOWEVENT_RESTORED:
					case SDL_WINDOWEVENT_MAXIMIZED:
					case SDL_WINDOWEVENT_RESIZED:
					case SDL_WINDOWEVENT_EXPOSED:
					case SDL_WINDOWEVENT_MOVED:
#else
					case SDL_WINDOWEVENT:
#endif
#if defined(DROID)
						// Android changes the surface under a live activity, so
						// this is the only notice the engine gets that its
						// fullscreen geometry is now for the wrong orientation.
						if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_RESIZED) {
							window.applySurfaceGeometry();
							markRetainedRainSceneStaticDirty();
							before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
							// Nothing in the scene changed, so without asking
							// for one the engine would not flip and the stale
							// frame would stay on screen.
							droidResumeRedraw.store(true, std::memory_order_release);
						}
#endif
#ifdef MACOSX
						// OS X specific: We are done exiting fullscreen mode and the animation has finished
						if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_RESTORED && window.getFullscreenFix() && !window.getFullscreen()) {
							if (window.changeMode(false, true))
								fillCanvas(true, true);
						}
						// OS X specific: We are done entering fullscreen mode and the animation has finished
						// Note: this may fail to do its work, if the latter block is not present, but we are guranteed to get
						// SDL_WINDOWEVENT_MAXIMIZED as a last event in entering fullscreen, so we need it to disable getFullscreenFix()
						else if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_MAXIMIZED && window.getFullscreenFix() && window.getFullscreen()) {
							if (window.changeMode(false, true))
								fillCanvas(true, true);
							// OS X specific: We are entering/leaving fullscreen mode and window resizing is in progress
						} else if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_RESIZED) { // Fired by SDL when backing scale factor changes
							addToPostponedEventChanges("backing scale factor changed", []() {
								if (window.changeMode(false, true, window.getFullscreen()))
									ons.fillCanvas(true, true);
							});
						}
#else
						// At least Windows and Linux want us to act on SDL_WINDOWEVENT_EXPOSED
						if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_EXPOSED && window.getFullscreenFix()) {
							if (window.changeMode(false, true))
								fillCanvas(true, true);
						}
#endif
						// At least Linux specific: We are showing some window part that was hidden before
						else if (onsWindowEventType(event->window) == SDL_WINDOWEVENT_EXPOSED || onsWindowEventType(event->window) == SDL_WINDOWEVENT_MOVED) {
							// Now that we have commands like textoff2 we are not allowed to recklessly update hud
							markRetainedRainSceneStaticDirty();
							before_dirty_rect_scene.fill(window.canvas_width, window.canvas_height);
							//fillCanvas(false, true);
						}

						break;
					case SDL_QUIT:
						endCommand();
						break;
					default:
						break;
				}

				// WARNING: These may be in an improper place, particularly buttonWaitAction.
				// If you intend to respond to a click, put it in mousePressEvent, etc.
				if (handler < registeredCRActions.size()) {
					const auto &action = registeredCRActions[handler];
					auto *bma          = dynamic_cast<ButtonMonitorAction *>(action.get());
					if (bma) {
						if (state.buttonState.valid_flag)
							bma->buttonState = state.buttonState;
					}
					auto *bwa = dynamic_cast<ButtonWaitAction *>(action.get());
					if (bwa) {
						if (state.buttonState.valid_flag) {
							// Regardless of wait-for-voice or not, buttons should always terminate a ButtonWaitAction. (Unless it's async.)
							bwa->buttonState = state.buttonState;
							action->terminate();
						} else if (bwa->eventMode() & WAIT_VOICE_MODE && !(bwa->eventMode() & WAIT_TIMER_MODE) && !bwa->timer_set) {
							// This is a wait-for-voice.
							// When the voice ends, we are expected to expire the wait, or otherwise set up a timer that will expire it later.
							// (If we already went through this code once to set up a timer, then we don't need to do this, of course.)
							if (!(wave_sample[0] && Mix_Playing(0) && !Mix_Paused(0))) {
								// The voice has ended.
								// Is there an additional delay that we're supposed to wait for?
								int32_t additionalWaitTime{0};
								if (!ignore_voicedelay) {
									if (bwa->voiced_txtbtnwait && voicedelay_time)
										additionalWaitTime = voicedelay_time;
									if (bwa->final_voiced_txtbtnwait && final_voicedelay_time)
										additionalWaitTime = final_voicedelay_time;
								}
								// If there's no delay, this will expire immediately. (Same as terminate.)
								bwa->clock.setCountdown(additionalWaitTime);
								bwa->timer_set = true;
							}
						}
					}
				}
			}
		}

		// Execute all postponed changes
		for (auto &f : postponedEventChanges) f();
		postponedEventChanges.clear();
		postponedEventChangeLabels.clear();

		// Only return based on the final default handler
		if (ret)
			return;
	}
}
