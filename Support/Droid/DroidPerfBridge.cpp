/**
 *  DroidPerfBridge.cpp
 *  ONScripter-NEW
 *
 *  The engine's side of the Java performance panel and touch layer, and
 *  its frame-work reports to Android's performance-hint API.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Support/Droid/DroidPerfBridge.hpp"
#include "Engine/Core/ONScripter.hpp"
#include "Support/FileIO.hpp"

#include <dlfcn.h>
#include <jni.h>
#include <unistd.h>

#include <algorithm>
#include <cstddef>
#include <mutex>
#include <utility>

namespace {

/**
 * What the Java panel draws, copied out under a lock.
 *
 * The panel is a view on the UI thread, so its contents cross a thread boundary.
 * They are rebuilt four times a second and read at about the same rate, so a
 * plain mutex around a copy costs nothing measurable and beats reasoning about a
 * torn std::string.
 *
 * Only finished output is published. The classification and the formatting stay
 * in the engine; Java does not reimplement either.
 */
struct PerfPublished {
	std::mutex lock;
	// Cleared when the panel is toggled off, which is how the view knows to hide.
	bool visible{false};
	// The headline, then one line per body row, then the section label.
	std::vector<std::string> lines;
	uint32_t sectionColor{0xffffff};
	float targetMs{0.0f};
	std::vector<float> frameMs;
};

PerfPublished perfPublished;

} // namespace

void droidPerfPublish(std::vector<std::string> lines, uint32_t sectionColor, float targetMs,
                      std::vector<float> frameMs) {
	std::lock_guard<std::mutex> guard(perfPublished.lock);
	perfPublished.visible      = true;
	perfPublished.lines        = std::move(lines);
	perfPublished.sectionColor = sectionColor;
	perfPublished.targetMs     = targetMs;
	perfPublished.frameMs      = std::move(frameMs);
}

void droidPerfHide() {
	std::lock_guard<std::mutex> guard(perfPublished.lock);
	perfPublished.visible = false;
}

/**
 * The engine's input context, read from Java. Package
 * org.umineko_project.onscripter_ru, class TouchInput -- the underscores in the
 * package become _1 under JNI mangling.
 */
extern "C" JNIEXPORT jint JNICALL
Java_org_umineko_1project_onscripter_1ru_TouchInput_nativeInputContext(JNIEnv *, jclass) {
	return static_cast<jint>(ons.publishedInputContext());
}

/**
 * An InputAction from the touch layer: skip, auto, Back, paging. Pushed as an
 * SDL event so it reaches the engine on its own thread, in order with the
 * touches and motion around it.
 *
 * SDL_PushEvent is safe from any thread. A value outside the enum is dropped
 * here rather than trusted across the boundary.
 */
extern "C" JNIEXPORT void JNICALL
Java_org_umineko_1project_onscripter_1ru_TouchInput_nativeAction(JNIEnv *, jclass, jint action, jboolean down) {
	if (action <= static_cast<jint>(InputAction::None) || action >= static_cast<jint>(InputAction::Count))
		return;
	SDL_Event event{};
	event.type       = ONS_ACTION_EVENT;
	event.user.code  = action;
	event.user.data1 = down ? reinterpret_cast<void *>(1) : nullptr;
	SDL_PushEvent(&event);
}

/**
 * The performance panel's text, newline separated: the headline, the body rows
 * and the section label. Read by PerfOverlayView on the UI thread.
 *
 * Null while the counter is off, which is how the view decides whether to show
 * itself at all -- there is no second switch to keep in step.
 */
extern "C" JNIEXPORT jstring JNICALL
Java_org_umineko_1project_onscripter_1ru_PerfOverlayView_nativePerfText(JNIEnv *env, jclass) {
	std::string text;
	{
		std::lock_guard<std::mutex> guard(perfPublished.lock);
		if (!perfPublished.visible)
			return nullptr;
		for (const auto &line : perfPublished.lines) {
			if (!text.empty())
				text += '\n';
			text += line;
		}
	}
	return env->NewStringUTF(text.c_str());
}

extern "C" JNIEXPORT jint JNICALL
Java_org_umineko_1project_onscripter_1ru_PerfOverlayView_nativePerfSectionColor(JNIEnv *, jclass) {
	std::lock_guard<std::mutex> guard(perfPublished.lock);
	return static_cast<jint>(perfPublished.sectionColor);
}

/**
 * Copies the frame history into the caller's array, oldest first, and the frame
 * budget into target[0]. Returns how many history entries are real. Both arrays
 * are allocated once on the Java side.
 */
extern "C" JNIEXPORT jint JNICALL
Java_org_umineko_1project_onscripter_1ru_PerfOverlayView_nativePerfFrames(JNIEnv *env, jclass,
                                                                          jfloatArray frames,
                                                                          jfloatArray target) {
	std::lock_guard<std::mutex> guard(perfPublished.lock);
	const jsize count = std::min(static_cast<jsize>(perfPublished.frameMs.size()), env->GetArrayLength(frames));
	if (count > 0)
		env->SetFloatArrayRegion(frames, 0, count, perfPublished.frameMs.data());
	if (env->GetArrayLength(target) > 0)
		env->SetFloatArrayRegion(target, 0, 1, &perfPublished.targetMs);
	return count;
}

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
