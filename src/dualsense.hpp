#pragma once
// A DualSense connected to the Ally. Over USB it is also a 4-channel sound card whose channels 3 and 4
// drive its two haptic actuators: the PS5's haptics (3 kHz stereo audio) go there at 48 kHz, as on
// the console. Over Bluetooth there is no such device, and main.cpp turns the haptics into rumble.
// Adaptive triggers and the light bar go through SDL's HID driver (main.cpp).
#include <SDL3/SDL.h>

#include <atomic>
#include <cstdint>
#include <mutex>

class DualSenseHaptics {
public:
	~DualSenseHaptics() { close(); }
	/// Main thread: finds the controller's 4-channel output. False when there is none (Bluetooth).
	bool open();
	void close();
	bool isOpen() const { return opened; }
	/// Any thread: interleaved stereo S16 at 3000 Hz (left, right actuator).
	void push(const int16_t *pcm, size_t frames);

private:
	std::mutex lock;
	SDL_AudioStream *stream = nullptr;
	std::atomic<bool> opened{false};
	int16_t lastLeft = 0, lastRight = 0;
};

/// SDL's DualSense effects packet (SDL_SendGamepadEffect), as in SDL's own test program.
struct DualSenseEffects {
	uint8_t enableBits1;            // 0x04 right trigger, 0x08 left trigger
	uint8_t enableBits2;
	uint8_t rumbleRight, rumbleLeft;
	uint8_t headphoneVolume, speakerVolume, microphoneVolume, audioEnableBits;
	uint8_t micLightMode, audioMuteBits;
	uint8_t rightTrigger[11];       // mode + 10 parameters, as the PS5 sends them
	uint8_t leftTrigger[11];
	uint8_t unknown1[6];
	uint8_t ledFlags;
	uint8_t unknown2[2];
	uint8_t ledAnim, ledBrightness, padLights;
	uint8_t ledRed, ledGreen, ledBlue;
};
static_assert(sizeof(DualSenseEffects) == 47, "SDL's DS5 effects layout");
