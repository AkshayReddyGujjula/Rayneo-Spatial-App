#pragma once

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace gt {

// For the two threads with a deadline (the IMU worker and the render loop).
// Both sleep almost all the time, but a late wake-up is head-pose latency or a
// dropped frame. Windows may also run the threads of a window that is not in
// focus at a lower power level, and the glasses window never has the focus.
// Best effort: both calls only affect scheduling, never the numbers.
inline void set_deadline_thread(bool on) {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), on ? THREAD_PRIORITY_HIGHEST : THREAD_PRIORITY_NORMAL);
#ifdef THREAD_POWER_THROTTLING_CURRENT_VERSION  // missing from the MinGW headers
    THREAD_POWER_THROTTLING_STATE qos{};
    qos.Version = THREAD_POWER_THROTTLING_CURRENT_VERSION;
    // Control without state = never throttle; no control = let Windows decide.
    qos.ControlMask = on ? THREAD_POWER_THROTTLING_EXECUTION_SPEED : 0;
    qos.StateMask = 0;
    SetThreadInformation(GetCurrentThread(), ThreadPowerThrottling, &qos, sizeof(qos));
#endif
#else
    (void)on;
#endif
}

}  // namespace gt
