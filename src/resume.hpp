#pragma once
// Noticing that Windows slept (the Ally's power button, the screen timing out in a game paused for
// long). A Remote Play session does not survive it, so main.cpp reconnects to the game on wake.
// Two signals, because Modern Standby does not always send the classic one: the suspend/resume
// notification, and the "sleep clock" (tick count minus unbiased interrupt time) jumping forward.
namespace Resume {
void start();
void stop();
/// True (once) after Windows came back from sleep since the previous call.
bool takeResumed();
}
