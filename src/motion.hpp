// The handheld's own gyroscope. Windows does not give it to the gamepad (XInput has none), but it is
// there as a sensor: its readings arrive on Windows' threads and are kept in the PS controller's axes.
#pragma once
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

class BuiltInMotion {
public:
	struct Data; // shared with the callbacks, which may still be running when the reading stops

	BuiltInMotion();
	~BuiltInMotion();
	/// Turns the sensors on and off; returns at once (a thread of its own talks to Windows).
	void want(bool on);
	/// Gyroscope in rad/s and acceleration in g (+1 on the axis pointing up); false without a gyroscope.
	bool read(float gyro[3], float accel[3]);
	/// For the log: what was found, and how many readings came since `want(true)`.
	std::string status();
	int readings();

private:
	void run();
	std::shared_ptr<Data> data;
	std::thread worker;
	std::mutex lock;
	std::condition_variable changed;
	bool wanted = false, quitting = false;
};
