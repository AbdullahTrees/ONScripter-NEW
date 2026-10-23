/**
 *  DroidLifecycle.cpp
 *  ONScripter-NEW
 *
 *  Android start-up and lifecycle handling for ONScripter.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Support/Droid/DroidLifecycle.hpp"
#include "Engine/Core/ONScripter.hpp"
#include "Engine/Graphics/SDL3GPUCompat.hpp"
#include "Support/FileIO.hpp"
#include "Support/MemoryBudget.hpp"
#include "Support/WorkScheduler.hpp"

#include <sys/prctl.h>
#include <unistd.h>

#include <string>

// Called from initSDL before SDL_Init.
void ONScripter::droidConfigureSDL() {
	// For some less obvious reasons JNI setOrientation is called with 1x1 resolution on droid.
	// As a result it chooses portrait layout for us which is undesired.
	SDL_SetHint(SDL_HINT_ORIENTATIONS, "LandscapeRight,LandscapeLeft");

	// SDL's AAudio backend requests LOW_LATENCY by default. A visual novel does
	// not need real-time audio, and without AAudio's MMAP path the mode appears
	// to buy latency at the cost of a much higher AudioTrack wake-up rate. The
	// game config can turn it off with `audio-low-latency=0`; when the entry is
	// absent, keep SDL's enabled default. The Android launcher passes 0 unless
	// the game's ons.cfg overrides it.
	bool lowLatencyAudio         = true;
	std::string lowLatencyDetail = "default";
	if (auto lowLatency = ons_cfg_options.find("audio-low-latency"); lowLatency != ons_cfg_options.end()) {
		lowLatencyAudio  = lowLatency->second != "0" && lowLatency->second != "false";
		lowLatencyDetail = "audio-low-latency=" + lowLatency->second;
	}
	SDL_SetHint(SDL_HINT_ANDROID_LOW_LATENCY_AUDIO, lowLatencyAudio ? "1" : "0");
	sendToLog(LogLevel::Info, "Audio low-latency mode: %s (%s)\n",
	          lowLatencyAudio ? "on" : "off", lowLatencyDetail.c_str());
}

// Called from initSDL right after SDL_Init, on the engine thread.
void ONScripter::droidAttachSDL() {
	// Stop presenting the moment Android takes the surface away, and start
	// again once it is back.
	//
	// SDL queues the background event and then blocks the pumping thread, so an
	// app that waits to dequeue it never reacts in time -- SDL's own comment
	// says lifecycle handling belongs in an event filter. Rendering runs on a
	// different thread here, and would otherwise keep flipping into a window
	// whose ANativeWindow has already been released, faulting inside libvulkan.
	//
	// This has to be registered after SDL_Init: the event subsystem does not
	// exist before it, and a watch added earlier is dropped.
	bool watchAdded = SDL_AddEventWatch(
	    [](void *, SDL_Event *event) -> bool {
		    switch (event->type) {
			    case SDL_APP_WILLENTERBACKGROUND:
				    sendToLog(LogLevel::Info, "lifecycle watch: will enter background\n");
				    GPU_SetPresentationSuspended(true);
				    ons.droidInBackground.store(true, std::memory_order_release);
				    break;
			    case SDL_APP_DIDENTERBACKGROUND:
				    sendToLog(LogLevel::Info, "lifecycle watch: did enter background\n");
				    GPU_SetPresentationSuspended(true);
				    ons.droidInBackground.store(true, std::memory_order_release);
				    break;
			    case SDL_APP_WILLENTERFOREGROUND:
				    sendToLog(LogLevel::Info, "lifecycle watch: will enter foreground\n");
				    GPU_SetPresentationSuspended(false);
				    ons.droidInBackground.store(false, std::memory_order_release);
				    break;
			    case SDL_APP_DIDENTERFOREGROUND:
				    sendToLog(LogLevel::Info, "lifecycle watch: did enter foreground\n");
				    GPU_SetPresentationSuspended(false);
				    ons.droidInBackground.store(false, std::memory_order_release);
				    ons.droidResumeRedraw.store(true, std::memory_order_release);
				    break;
			    case SDL_APP_LOWMEMORY:
				    // Only a request here. Freeing GPU objects from this thread
				    // would race the renderer, so the work happens in the frame
				    // loop, which is also where it is cheap to do.
				    sendToLog(LogLevel::Info, "lifecycle watch: low memory\n");
				    ons.droidTrimRequested.store(true, std::memory_order_release);
				    break;
			    default:
				    break;
		    }
		    mainThreadWork.notify();
		    return true;
	    },
	    nullptr);
	sendToLog(LogLevel::Info, "lifecycle watch registered: %d\n", watchAdded ? 1 : 0);

	// The frame loop sleeps to an absolute deadline every frame, and Android's
	// default 50 us of timer slack lets every one of those wake-ups land late.
	// Lateness is paid back on the next deadline, but there is no reason to
	// incur it. This is the engine thread, which is the one that sleeps.
	if (prctl(PR_SET_TIMERSLACK, 1UL, 0UL, 0UL, 0UL) != 0)
		sendToLog(LogLevel::Warn, "could not reduce timer slack\n");
}

void ONScripter::droidTrimMemory() {
	memoryBudget().requestTrim(true);
	serviceMemoryBudget();
}

void droidExitIfRelaunched() {
	// Attempt to launch an already running ons (by tapping on the icon) right after the installation
	// will cause the library not to be loaded and reused without state initialisation.
	// We must prevent this somehow and at any cost.
	pid_t currentPid = getpid();
	static pid_t previousPid;
	FileIO::setLogMode(FileIO::LogMode::Unspecified);
	sendToLog(LogLevel::Info, "Launched with pid %d, previous pid %d\n", currentPid, previousPid);
	if (currentPid == previousPid) {
		sendToLog(LogLevel::Error, "Detected same pids, aborting!\n");
		// We cannot call the normal exit function here since we already have broken state for many reasons.
		// Additionally a new library instance is already being loaded and we are merely awaiting a kill.
		// For this reason we just quit silently and return a successful error code.
		// We should be calling standard std::quick_exit or _Exit functions but neither is exported :/.
		// Yet according to AOSP _exit appears to be _Exit alias and it actually works.
		_exit(0);
	}
	previousPid = currentPid;
}
