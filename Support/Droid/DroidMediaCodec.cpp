/**
 *  DroidMediaCodec.cpp
 *  ONScripter-NEW
 *
 *  Hardware video decoding through Android's MediaCodec.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#include "Support/Droid/DroidMediaCodec.hpp"
#include "Support/SDLCompat.hpp"

#include <jni.h>

extern "C" {
#include <libavcodec/mediacodec.h>
#include <libavcodec/jni.h>
}

namespace HardwareDecoderMC {

static JavaVM *getJavaVM() {
	static JavaVM *vm{nullptr};

	if (vm)
		return vm;

	auto env = static_cast<JNIEnv *>(SDL_AndroidGetJNIEnv());
	if (env)
		env->GetJavaVM(&vm);
	else
		sendToLog(LogLevel::Error, "Failed to get JNIEnv\n");

	return vm;
}

void reg() {
	auto vm = getJavaVM();

	if (vm) {
		int err = av_jni_set_java_vm(vm, nullptr);
		if (err)
			sendToLog(LogLevel::Error, "Failed to set java vm for hw accelerated decoding\n");
	} else {
		sendToLog(LogLevel::Error, "No java vm available for hw accelerated decoding\n");
	}
}

AVPixelFormat init(AVCodecContext *context, const AVPixelFormat *format) {
	if (MediaProcController::HardwareDecoderIFace::hasFormat(format, AV_PIX_FMT_MEDIACODEC)) {
		auto hwctx = context->hwaccel_context ? context->hwaccel_context : av_mediacodec_alloc_context();
		if (hwctx) {
			context->hwaccel_context = hwctx;
			sendToLog(LogLevel::Info, "Successfully initialised MC decoder\n");
			return AV_PIX_FMT_MEDIACODEC;
		} else {
			sendToLog(LogLevel::Error, "Failed to allocate MC decoder context\n");
		}
	}

	return MediaProcController::HardwareDecoderIFace::defaultFormat(format);
}

const AVCodec *findDecoder(AVCodecContext *context) {
	switch (context->codec_id) {
		case AV_CODEC_ID_H264:
			return avcodec_find_decoder_by_name("h264_mediacodec");
		case AV_CODEC_ID_HEVC:
			return avcodec_find_decoder_by_name("hevc_mediacodec");
		case AV_CODEC_ID_MPEG4:
			return avcodec_find_decoder_by_name("mpeg4_mediacodec");
		case AV_CODEC_ID_VP8:
			return avcodec_find_decoder_by_name("vp8_mediacodec");
		case AV_CODEC_ID_VP9:
			return avcodec_find_decoder_by_name("vp9_mediacodec");
		default:
			return nullptr;
	}
}

void deinit(AVCodecContext *context) {
	if (context->hwaccel_context)
		av_mediacodec_default_free(context);
}

AVFrame *process(AVFrame *dFrame, AVFrame *&tempFrame) {
	(void)tempFrame;
	return dFrame;
}

} // namespace HardwareDecoderMC
