/**
 *  DroidPerformanceHint.cpp
 *  ONScripter-NEW
 *
 *  Reports the engine thread's frame work to Android's performance-hint API.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Support/Droid/DroidPerformanceHint.hpp"
#include "Support/FileIO.hpp"

#include <dlfcn.h>
#include <unistd.h>

#include <cstddef>

namespace {

const uint64_t NANOS_PER_MILLISECOND{1000000ULL};

/**
 * Tells Android how long each frame's work takes against a target, so the CPU
 * governor can run the engine thread's core only as fast as the frame needs.
 *
 * Without it the governor sees a thread that wakes 60 times a second and
 * works in short bursts, and tends to boost it as if it were busy. The
 * performance-hint API (ADPF) arrived in Android 13 and minSdk is 30, so it is
 * looked up at runtime and simply absent on older systems.
 *
 * The target is half a frame, not a whole one: the governor slows the core
 * until the reported work approaches the target, and the frame still needs
 * room for the wait, the flip and the odd slow frame.
 */
struct PerformanceHint {
	using GetManager    = void *(*)();
	using CreateSession = void *(*)(void *, const int32_t *, size_t, int64_t);
	using UpdateTarget  = int (*)(void *, int64_t);
	using ReportActual  = int (*)(void *, int64_t);

	void *session{nullptr};
	UpdateTarget updateTarget{nullptr};
	ReportActual reportActual{nullptr};
	int64_t targetNanos{0};
	bool attempted{false};

	void report(uint64_t frameNanos, uint64_t workNanos) {
		if (!attempted) {
			attempted = true;
			void *android = dlopen("libandroid.so", RTLD_NOW);
			auto getManager    = android ? reinterpret_cast<GetManager>(dlsym(android, "APerformanceHint_getManager")) : nullptr;
			auto createSession = android ? reinterpret_cast<CreateSession>(dlsym(android, "APerformanceHint_createSession")) : nullptr;
			updateTarget       = android ? reinterpret_cast<UpdateTarget>(dlsym(android, "APerformanceHint_updateTargetWorkDuration")) : nullptr;
			reportActual       = android ? reinterpret_cast<ReportActual>(dlsym(android, "APerformanceHint_reportActualWorkDuration")) : nullptr;
			void *manager      = getManager ? getManager() : nullptr;
			const int32_t tid  = gettid();
			targetNanos        = static_cast<int64_t>(frameNanos / 2);
			if (manager && createSession && updateTarget && reportActual)
				session = createSession(manager, &tid, 1, targetNanos);
			sendToLog(LogLevel::Info, "performance hint session: %s (target %.2f ms)\n",
			          session ? "on" : "unavailable", static_cast<double>(targetNanos) / NANOS_PER_MILLISECOND);
		}
		if (!session || workNanos == 0)
			return;
		const auto target = static_cast<int64_t>(frameNanos / 2);
		if (target != targetNanos && updateTarget(session, target) == 0)
			targetNanos = target;
		reportActual(session, static_cast<int64_t>(workNanos));
	}
};

PerformanceHint performanceHint;

} // namespace

void droidReportFrameWork(uint64_t frameNanos, uint64_t workNanos) {
	performanceHint.report(frameNanos, workNanos);
}
