#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlwapi.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Devices.Sensors.h>
#include <atomic>
#include <mutex>
#include <vector>
#include "AdaptiveTone.h"
#include "ToneCurve.h"
#include "Log.h"

namespace AdaptiveTone {
namespace {
using winrt::Windows::Devices::Sensors::LightSensor;
std::atomic<int>  strength{0};
std::atomic<bool> reconnect{false};
std::mutex        statusMutex;
std::wstring      status = L"Off";

// The sensor thread owns all state below, including the WinRT apartment.
LightSensor sensor{nullptr};
bool        initialized = false;
uint32_t    oldInterval = 0;
ULONGLONG   nextPoll = 0;
double      warmth = 0;
int         missed = 0;

void report(const wchar_t *reason, double k = 0, double lux = 0) {
	static std::wstring previous;
	if (previous != reason) {
		Log::Info(L"Adaptive Tone: %s", reason);
		previous = reason;
	}
	wchar_t text[96];
	if (k > 0)
		swprintf_s(text, L"Ambient ~%.0f K  /  %.1f lux  |  %s", k, lux, reason);
	std::lock_guard<std::mutex> lock(statusMutex);
	status = k > 0 ? text : reason;
}

void releaseSensor() {
	if (!sensor) return;
	try { sensor.ReportInterval(oldInterval); }
	catch (const winrt::hresult_error &) {} // device may already be disconnected
	sensor = nullptr;
}

const wchar_t *sample(double &k, double &lux) {
	try {
		if (!initialized) {
			winrt::init_apartment(winrt::apartment_type::multi_threaded);
			initialized = true;
		}
		if (!sensor) {
			auto candidate = LightSensor::GetDefault();
			if (!candidate) return L"No Windows light sensor";
			auto id = candidate.DeviceId();
			// Windows may expose an opaque sensor ID. Reject known built-in and unrelated USB sensors.
			if (StrStrIW(id.c_str(), L"ACPI") ||
			    (StrStrIW(id.c_str(), L"VID_") && !StrStrIW(id.c_str(), L"VID_05AC&PID_1118")))
				return L"Default sensor is not Studio Display";
			if (!candidate.IsChromaticitySupported()) return L"Sensor has no color data";
			oldInterval = candidate.ReportInterval();
			candidate.ReportInterval(std::max(500u, candidate.MinimumReportInterval()));
			sensor = candidate;
		}
		auto reading = sensor.GetCurrentReading();
		if (!reading) {
			if (missed >= 3) releaseSensor();
			return L"Waiting for sensor data";
		}
		lux = reading.IlluminanceInLux();
		if (lux < 3) return L"Too dark for color sensing (< 3 lux)";
		auto xy = reading.Chromaticity();
		k = ToneCurve::Kelvin(lux, xy.X, xy.Y);
		return k > 0 ? nullptr : L"Waiting for valid color data";
	} catch (const winrt::hresult_error &e) {
		releaseSensor();
		Log::Warn(L"Adaptive Tone: sensor error 0x%08X", (unsigned)e.code().value);
		return L"Sensor error - see Logs";
	}
}

struct Output {
	std::wstring path;
	std::wstring gdi;
};

// One external Apple path with its own desktop source. Never fall back to the primary.
Output findOutput() {
	UINT32 count = 0, modeCount = 0;
	if (GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &count, &modeCount) != ERROR_SUCCESS || !count || !modeCount)
		return {};
	std::vector<DISPLAYCONFIG_PATH_INFO> paths(count);
	std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
	if (QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &count, paths.data(), &modeCount, modes.data(), nullptr) != ERROR_SUCCESS)
		return {};
	Output output;
	UINT32 appleMode = modeCount;
	for (UINT32 i = 0; i < count; ++i) {
		auto &p = paths[i];
		DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
		target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof(target), p.targetInfo.adapterId, p.targetInfo.id};
		if (DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS) return {};
		if (!StrStrIW(target.monitorDevicePath, L"DISPLAY#APP")) continue;
		if (!output.path.empty() || target.outputTechnology == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL) return {};
		DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
		source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof(source), p.sourceInfo.adapterId, p.sourceInfo.id};
		if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS || !source.viewGdiDeviceName[0]) return {};
		output = {target.monitorDevicePath, source.viewGdiDeviceName};
		appleMode = p.sourceInfo.modeInfoIdx;
	}
	if (appleMode >= modeCount || modes[appleMode].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) return {};
	// Clones can have distinct IDs on different GPUs but share the desktop origin.
	auto pos = modes[appleMode].sourceMode.position;
	int matches = 0;
	for (UINT32 i = 0; i < count; ++i) {
		UINT32 idx = paths[i].sourceInfo.modeInfoIdx;
		if (idx >= modeCount || modes[idx].infoType != DISPLAYCONFIG_MODE_INFO_TYPE_SOURCE) return {};
		auto other = modes[idx].sourceMode.position;
		if (pos.x == other.x && pos.y == other.y) ++matches;
	}
	return matches == 1 ? output : Output{};
}

struct Calibration {
	std::wstring path;
	ToneCurve::Ramp base{}, last{};
	double applied = 0;
};
Calibration saved;
bool externalChange = false;

// Re-resolve even for restoration. A previous DISPLAY number may now be the ASUS.
const wchar_t *apply(bool restore) {
	if (restore && saved.path.empty()) return nullptr;
	Output output = findOutput();
	if (output.path.empty()) return L"Use Studio Display alone or extended";
	if (!saved.path.empty() && output.path != saved.path) return L"Display changed - waiting for original";
	const wchar_t *name = output.gdi.c_str();
	HDC dc = CreateDCW(name, name, nullptr, nullptr);
	if (!dc) return L"Display unavailable";
	struct CloseDC {
		HDC handle;
		~CloseDC() { DeleteDC(handle); }
	} guard{dc};

	ToneCurve::Ramp current;
	if (!GetDeviceGammaRamp(dc, current.data())) return L"Cannot read gamma";
	if (!saved.path.empty() && current != saved.last) {
		// Windows commonly resets to the baseline on wake. Yield to any other writer.
		externalChange = current != saved.base && !restore;
		saved = {};
		if (externalChange) return L"Gamma changed - turn off and on";
	}
	if (restore) {
		if (!saved.path.empty() && current != saved.base &&
		    (!SetDeviceGammaRamp(dc, saved.base.data()) || !GetDeviceGammaRamp(dc, current.data()) || current != saved.base))
			return L"Could not confirm gamma restore";
		saved = {};
		return nullptr;
	}
	if (saved.path.empty()) saved = {output.path, current, current, 0};
	if (std::abs(warmth - saved.applied) < 0.005 && (warmth != 0 || saved.applied == 0))
		return nullptr;
	auto next = ToneCurve::Tint(saved.base, warmth);
	if (!SetDeviceGammaRamp(dc, next.data())) return L"Gamma write failed";
	// Drivers can quantize the LUT or silently ignore a successful write.
	if (!GetDeviceGammaRamp(dc, current.data())) {
		saved.last = next;
		return L"Cannot verify gamma";
	}
	// Allow LUT rounding, but do not take ownership of another app's calibration.
	bool matches = std::equal(current.begin(), current.end(), next.begin(),
	                          [](int a, int b) { return std::abs(a - b) <= 257; });
	if (!matches) {
		if (current != saved.last && current != saved.base) {
			externalChange = true;
			saved = {};
			return L"Gamma changed - turn off and on";
		}
		return L"Gamma not confirmed";
	}
	saved.last = current;
	saved.applied = warmth;
	return nullptr;
}
} // namespace

void Configure(bool enabled, int percent) {
	strength.store(enabled ? std::clamp(percent, 0, 100) : 0);
}

void Reconnect() {
	reconnect.store(true);
}

std::wstring Status() {
	std::lock_guard<std::mutex> lock(statusMutex);
	return status;
}

void Poll(bool studioReady, bool hdr) {
	static ULONGLONG retryRestore = 0;
	auto now = GetTickCount64();
	int level = strength.load();
	if (reconnect.exchange(false)) {
		retryRestore = 0;
		releaseSensor();
		nextPoll = 0;
	}
	if (!level || hdr || !studioReady || externalChange) {
		releaseSensor();
		warmth = 0;
		missed = 0;
		if (!level) externalChange = false;
		nextPoll = 0;
		if (hdr) {
			report(level ? L"Paused in HDR" : L"Off");
			return;
		}
		if (now < retryRestore) return;
		if (auto error = apply(true)) {
			report(error);
			retryRestore = now + 2000;
		} else if (!level) report(L"Off");
		else if (externalChange) report(L"Gamma changed - turn off and on");
		else report(L"Waiting for Studio Display in SDR");
		return;
	}

	retryRestore = 0;
	if (now < nextPoll) return;
	nextPoll = now + 1000;
	double k = 0, lux = 0;
	if (auto issue = sample(k, lux)) {
		if (++missed >= 4) {
			warmth = 0;
			if (auto error = apply(true)) issue = error;
			if (!sensor) nextPoll = now + 5000;
		}
		report(issue);
		return;
	}
	missed = 0;
	warmth = ToneCurve::Step(warmth, k, level);
	if (warmth < 0.005 && k >= 6500) warmth = 0;
	if (auto error = apply(false)) {
		report(error);
		nextPoll = now + 5000;
	} else {
		report(warmth > 0 ? L"Active" : L"Neutral", k, lux);
	}
}

void Shutdown(bool hdr) {
	releaseSensor();
	if (!hdr) {
		if (auto error = apply(true)) Log::Warn(L"Adaptive Tone: %s", error);
	}
	if (initialized) winrt::uninit_apartment();
}
}
