#pragma once
// What the handheld itself is doing, for the status bar: battery (percent, watts, time left,
// temperature), the hottest thermal zone, CPU and GPU use, SoC power (when Windows exposes an
// energy meter), and memory. Sampled once a second on its own thread; every value is "unknown"
// (< 0) when this PC does not report it.
#include <atomic>
#include <mutex>
#include <thread>

struct SystemStats {
	int batteryPercent = -1;
	bool charging = false, onBattery = false;
	double batteryWatts = -1;     // positive: discharging (what the Ally uses); charging shows what goes in
	int minutesLeft = -1;
	double batteryTempC = -1;
	double thermalC = -1;         // hottest ACPI thermal zone
	double socWatts = -1;         // processor package power (Energy Meter), when present
	double cpuPercent = -1, gpuPercent = -1;
	double memUsedGB = -1, memTotalGB = -1, appMemMB = -1;
};

class SystemMonitor {
public:
	~SystemMonitor() { shutdown(); }
	void start();
	void shutdown();
	SystemStats read();

private:
	void run();
	std::thread worker;
	std::atomic<bool> stop{false};
	std::mutex lock;
	SystemStats latest;
};
