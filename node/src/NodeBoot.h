// ============================================================================
// node/src/NodeBoot.h — restarts: on purpose, by crash, and in a loop
//
// The counting rules are NodeSync::CrashGuard, where a host test reaches them;
// this is the RTC memory around it. Every deliberate restart goes through
// nodeRestart(), or the next boot would count it as a crash.
// ============================================================================
#pragma once

#include <Arduino.h>

/// First thing in setup(). True = safe mode: the last three starts crashed.
bool nodeBootBegin();

/// Call from loop(): after ten minutes this run no longer counts as a crash
/// at startup.
void nodeBootTick();

/// Restart on purpose.
void nodeRestart();

/// Leave safe mode and try the sensors again; one more crash returns to it.
void nodeRestartWithSensors();
