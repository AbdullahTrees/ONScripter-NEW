/**
 *  DroidPerformanceHint.hpp
 *  ONScripter-NEW
 *
 *  Reports the engine thread's frame work to Android's performance-hint API.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include <cstdint>

// Called once per frame from the engine thread with the frame's period and the
// part of it spent working. The first call creates the session.
void droidReportFrameWork(uint64_t frameNanos, uint64_t workNanos);
