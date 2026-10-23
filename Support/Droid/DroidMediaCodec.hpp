/**
 *  DroidMediaCodec.hpp
 *  ONScripter-NEW
 *
 *  Hardware video decoding through Android's MediaCodec.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include "Engine/Media/Controller.hpp"

// The Android backend behind MediaProcController::HardwareDecoderIFace,
// which dispatches to it on DROID builds.
namespace HardwareDecoderMC {
void reg();
AVPixelFormat init(AVCodecContext *context, const AVPixelFormat *format);
const AVCodec *findDecoder(AVCodecContext *context);
void deinit(AVCodecContext *context);
AVFrame *process(AVFrame *dFrame, AVFrame *&tempFrame);
} // namespace HardwareDecoderMC
