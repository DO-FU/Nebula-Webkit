#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>

namespace Nebula {
// WinRT exposes the playback clock at delivery, not a decoded sample PTS.
// Use recent clock intervals to bound the life of a pending image.
class FrameClock {
    double interval = 1.0 / 30;
    double previous = 0;
    uint64_t serial = 0;
public:
    void reset() { *this = {}; }
    double period() const { return interval; }
    bool observe(double now, uint64_t id) {
        bool continuous = serial && id > serial && std::isfinite(now) && now >= previous && now - previous < 0.25;
        if (continuous) {
            double sample = (now - previous) / (id - serial);
            if (sample >= 1.0/120 && sample <= 1.0/12)
                interval += (sample - interval) * 0.2;
        } else
            interval = 1.0 / 30;
        serial = id;
        previous = now;
        return continuous;
    }
    bool keepPending(double delivered, double playback, double wallAge, double rate) const {
        if (!std::isfinite(rate) || rate <= 0 || playback < delivered || wallAge < 0)
            return false;
        return playback - delivered < interval && wallAge < std::min(interval / rate, 0.05);
    }
};
}
