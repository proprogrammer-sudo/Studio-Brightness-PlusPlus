#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace ToneCurve {
using Ramp = std::array<std::uint16_t, 3 * 256>;

// McCamy estimate for near-white ambient light. Zero means no usable sample.
inline double Kelvin(double lux, double x, double y) {
	if (!std::isfinite(lux) || !(lux >= 3 && x > 0 && y > 0 && x + y < 1) || std::abs(y - 0.1858) <= 0.01)
		return 0;
	double n = (x - 0.3320) / (0.1858 - y);
	double k = ((449 * n + 3525) * n + 6823.3) * n + 5520.33;
	return k >= 1000 && k <= 25000 ? k : 0;
}

inline double Step(double warmth, double kelvin, int strength) {
	double target = std::clamp((6500 - kelvin) / 3700, 0.0, 1.0) * strength / 100.0;
	return warmth + 0.35 * (target - warmth);
}

// Scale the saved calibration, never the result of the previous step.
inline Ramp Tint(const Ramp &base, double warmth) {
	Ramp next = base;
	for (int i = 0; i < 256; ++i) {
		next[256 + i] = (std::uint16_t)std::lround(base[256 + i] * (1 - 0.03 * warmth));
		next[512 + i] = (std::uint16_t)std::lround(base[512 + i] * (1 - 0.15 * warmth));
	}
	return next;
}
}
