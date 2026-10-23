/**
 *  DroidLifecycle.hpp
 *  ONScripter-NEW
 *
 *  Android start-up and lifecycle handling for ONScripter.
 *
 *  The ONScripter members this file's .cpp defines are declared in
 *  ONScripter.hpp; this header carries the free functions.
 *
 *  Consult LICENSE file for licensing terms and copyright holders.
 */

#pragma once

// Called first thing in main. Exits at once if this library instance has
// already run in this process, which Android does when the launcher icon is
// tapped right after an install.
void droidExitIfRelaunched();
