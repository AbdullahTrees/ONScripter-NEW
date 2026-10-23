/**
 *  DroidPerfBridge.hpp
 *  ONScripter-NEW
 *
 *  The engine's side of the Java performance panel and touch layer.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

#include <cstdint>
#include <string>
#include <vector>

// Publishes everything the Java panel draws: the headline, one line per body
// row and the section label, the label's colour as 0xRRGGBB, the frame budget,
// and the frame history oldest first. Called from the engine thread.
void droidPerfPublish(std::vector<std::string> lines, uint32_t sectionColor, float targetMs,
                      std::vector<float> frameMs);

// Tells the panel to hide; publishing again shows it.
void droidPerfHide();
