#include "motion.hpp"

#include <windows.h>
#include <initguid.h>
#include <sensorsapi.h>
#include <sensors.h>

#include <cmath>

static double clockNow() {
	LARGE_INTEGER f, c;
	QueryPerformanceFrequency(&f);
	QueryPerformanceCounter(&c);
	return double(c.QuadPart) / double(f.QuadPart);
}

static const PROPERTYKEY kTurn[3] = {SENSOR_DATA_TYPE_ANGULAR_VELOCITY_X_DEGREES_PER_SECOND, SENSOR_DATA_TYPE_ANGULAR_VELOCITY_Y_DEGREES_PER_SECOND,
                                     SENSOR_DATA_TYPE_ANGULAR_VELOCITY_Z_DEGREES_PER_SECOND};
static const PROPERTYKEY kPull[3] = {SENSOR_DATA_TYPE_ACCELERATION_X_G, SENSOR_DATA_TYPE_ACCELERATION_Y_G, SENSOR_DATA_TYPE_ACCELERATION_Z_G};

static ISensor *firstOf(ISensorManager *manager, REFSENSOR_TYPE_ID type) {
	ISensorCollection *all = nullptr;
	if (FAILED(manager->GetSensorsByType(type, &all)) || !all) return nullptr;
	ISensor *out = nullptr;
	ULONG n = 0;
	all->GetCount(&n);
	if (n) all->GetAt(0, &out);
	all->Release();
	if (!out) return nullptr;
	SensorState state = SENSOR_STATE_NOT_AVAILABLE;
	if (FAILED(out->GetState(&state)) || (state != SENSOR_STATE_READY && state != SENSOR_STATE_INITIALIZING)) {
		out->Release();
		return nullptr;
	}
	return out;
}

/// As often as the sensor allows (10 ms on the Ally X).
static ULONG setInterval(ISensor *s, const PROPERTYKEY keys[3], double smallest) {
	ULONG ms = 10;
	PROPVARIANT v;
	PropVariantInit(&v);
	if (SUCCEEDED(s->GetProperty(SENSOR_PROPERTY_MIN_REPORT_INTERVAL, &v)) && v.vt == VT_UI4 && v.ulVal > 0) ms = v.ulVal;
	PropVariantClear(&v);
	IPortableDeviceValues *in = nullptr, *out = nullptr;
	if (SUCCEEDED(CoCreateInstance(CLSID_PortableDeviceValues, nullptr, CLSCTX_INPROC_SERVER, IID_IPortableDeviceValues, (void **)&in)) && in) {
		in->SetUnsignedIntegerValue(SENSOR_PROPERTY_CURRENT_REPORT_INTERVAL, ms);
		// By default Windows skips readings that barely changed; slow, careful aiming is made of those.
		IPortableDeviceValues *change = nullptr;
		if (SUCCEEDED(CoCreateInstance(CLSID_PortableDeviceValues, nullptr, CLSCTX_INPROC_SERVER, IID_IPortableDeviceValues, (void **)&change)) && change) {
			PROPVARIANT v;
			PropVariantInit(&v);
			v.vt = VT_R8;
			v.dblVal = smallest;
			for (int i = 0; i < 3; i++) change->SetValue(keys[i], &v);
			in->SetIPortableDeviceValuesValue(SENSOR_PROPERTY_CHANGE_SENSITIVITY, change);
			change->Release();
		}
		HRESULT hr = s->SetProperties(in, &out);
		if (FAILED(hr)) { // without the sensitivity, then
			in->Clear();
			in->SetUnsignedIntegerValue(SENSOR_PROPERTY_CURRENT_REPORT_INTERVAL, ms);
			if (out) { out->Release(); out = nullptr; }
			s->SetProperties(in, &out);
		}
		if (out) out->Release();
		in->Release();
	}
	return ms;
}

struct BuiltInMotion::Data {
	std::mutex lock;
	float gyro[3] = {}, accel[3] = {0, 1, 0};
	double at = -1; // the last turn reported
	bool present = false;
	int count = 0;
	std::string text = "ainda não procurado";
};

static bool values(ISensorDataReport *r, const PROPERTYKEY keys[3], float out[3]) {
	bool ok = true;
	for (int i = 0; i < 3; i++) {
		PROPVARIANT v;
		PropVariantInit(&v);
		if (FAILED(r->GetSensorValue(keys[i], &v))) ok = false;
		else if (v.vt == VT_R8) out[i] = float(v.dblVal);
		else if (v.vt == VT_R4) out[i] = v.fltVal;
		else ok = false;
		PropVariantClear(&v);
	}
	return ok && std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]);
}

/// Windows calls this on its own threads with each reading. Reference counted: it outlives the reader.
class Sink : public ISensorEvents {
public:
	Sink(std::shared_ptr<BuiltInMotion::Data> d, bool turns) : data(std::move(d)), turns(turns) {}
	STDMETHODIMP QueryInterface(REFIID id, void **out) override {
		if (!out) return E_POINTER;
		if (id != IID_IUnknown && id != IID_ISensorEvents) { *out = nullptr; return E_NOINTERFACE; }
		*out = static_cast<ISensorEvents *>(this);
		AddRef();
		return S_OK;
	}
	STDMETHODIMP_(ULONG) AddRef() override { return ULONG(InterlockedIncrement(&refs)); }
	STDMETHODIMP_(ULONG) Release() override {
		LONG left = InterlockedDecrement(&refs);
		if (left == 0) delete this;
		return ULONG(left);
	}
	STDMETHODIMP OnStateChanged(ISensor *, SensorState) override { return S_OK; }
	STDMETHODIMP OnEvent(ISensor *, REFGUID, IPortableDeviceValues *) override { return S_OK; }
	STDMETHODIMP OnLeave(REFSENSOR_ID) override { return S_OK; }
	STDMETHODIMP OnDataUpdated(ISensor *, ISensorDataReport *report) override {
		float v[3];
		if (!report || !values(report, turns ? kTurn : kPull, v)) return S_OK;
		// Windows: x to the right of the screen, y to its top, z out of it, and gravity as the pull
		// (flat on a table: z = -1). A PS controller: x to the right, y out of its face, z to the player.
		std::lock_guard<std::mutex> g(data->lock);
		if (turns) {
			const float rad = 3.14159265f / 180;
			data->gyro[0] = v[0] * rad;
			data->gyro[1] = v[2] * rad;
			data->gyro[2] = -v[1] * rad;
			data->at = clockNow();
			data->count++;
		} else {
			data->accel[0] = -v[0];
			data->accel[1] = -v[2];
			data->accel[2] = v[1];
		}
		return S_OK;
	}

private:
	virtual ~Sink() = default;
	std::shared_ptr<BuiltInMotion::Data> data;
	bool turns;
	LONG refs = 1;
};

BuiltInMotion::BuiltInMotion() : data(std::make_shared<Data>()) {}

BuiltInMotion::~BuiltInMotion() {
	{ std::lock_guard<std::mutex> g(lock); quitting = true; }
	changed.notify_all();
	if (worker.joinable()) worker.join();
}

void BuiltInMotion::want(bool on) {
	{
		std::lock_guard<std::mutex> g(lock);
		if (wanted == on) return;
		wanted = on;
	}
	if (on) { std::lock_guard<std::mutex> g(data->lock); data->count = 0; }
	if (on && !worker.joinable()) worker = std::thread([this] { run(); });
	changed.notify_all();
}

bool BuiltInMotion::read(float g[3], float a[3]) {
	std::lock_guard<std::mutex> l(data->lock);
	if (!data->present || data->at < 0) return false;
	// No news for a moment means it is not turning: never a turn that goes on by itself.
	bool still = clockNow() - data->at > 0.1;
	for (int i = 0; i < 3; i++) { g[i] = still ? 0 : data->gyro[i]; a[i] = data->accel[i]; }
	return true;
}

std::string BuiltInMotion::status() {
	std::lock_guard<std::mutex> l(data->lock);
	return data->text;
}

int BuiltInMotion::readings() {
	std::lock_guard<std::mutex> l(data->lock);
	return data->count;
}

void BuiltInMotion::run() {
	HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	ISensorManager *manager = nullptr;
	if (FAILED(CoCreateInstance(CLSID_SensorManager, nullptr, CLSCTX_INPROC_SERVER, IID_ISensorManager, (void **)&manager))) manager = nullptr;
	std::unique_lock<std::mutex> l(lock);
	while (!quitting) {
		changed.wait(l, [this] { return wanted || quitting; });
		if (quitting) break;
		l.unlock();
		ISensor *sensors[2] = {manager ? firstOf(manager, SENSOR_TYPE_GYROMETER_3D) : nullptr, nullptr};
		if (sensors[0]) sensors[1] = firstOf(manager, SENSOR_TYPE_ACCELEROMETER_3D);
		ULONG ms = 0;
		for (int i = 0; i < 2; i++) {
			if (!sensors[i]) continue;
			Sink *sink = new Sink(data, i == 0);
			sensors[i]->SetEventSink(sink); // keeps its own reference
			sink->Release();
			ULONG each = setInterval(sensors[i], i == 0 ? kTurn : kPull, i == 0 ? 0.02 : 0.002);
			if (i == 0) ms = each;
		}
		{
			std::lock_guard<std::mutex> g(data->lock);
			data->present = sensors[0] != nullptr;
			data->text = !sensors[0] ? "nenhum neste aparelho" : "do aparelho, a cada " + std::to_string(ms) + " ms" + (sensors[1] ? "" : ", sem acelerômetro");
		}
		l.lock();
		changed.wait(l, [this] { return !wanted || quitting; });
		l.unlock();
		for (ISensor *s : sensors) if (s) { s->SetEventSink(nullptr); s->Release(); }
		{ std::lock_guard<std::mutex> g(data->lock); data->at = -1; }
		l.lock();
	}
	l.unlock();
	if (manager) manager->Release();
	if (SUCCEEDED(com)) CoUninitialize();
}
