#pragma once
// The ROG Ally's operating mode (Silent / Performance / Turbo, as in Armoury Crate) through ASUS's
// ATKACPI driver, the way Handheld Companion and G-Helper do it. Streaming only decodes video, so
// Silent saves a lot of battery; the mode the Ally had is put back when the game ends.
#include <string>

namespace AllyPower {
enum Mode { Performance = 0, Turbo = 1, Silent = 2 };
/// The current mode, or -1 when this is not an ASUS device with ATKACPI.
int get();
bool set(int mode);
const char *name(int mode);
}
