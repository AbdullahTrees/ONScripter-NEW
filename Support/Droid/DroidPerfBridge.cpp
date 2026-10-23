/**
 *  DroidPerfBridge.cpp
 *  ONScripter-NEW
 *
 *  The engine's side of the Java performance panel and touch layer.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Support/Droid/DroidPerfBridge.hpp"
#include "Engine/Core/ONScripter.hpp"

#include <jni.h>

#include <algorithm>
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
