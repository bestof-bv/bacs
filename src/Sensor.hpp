#pragma once
// Датчики: измерение с шумом, имитация неисправностей, история показаний.
#include <algorithm>
#include <cmath>
#include <deque>
#include <optional>
#include <random>
#include <string>

namespace bacs {

enum class SensorFault { None, Offline, Stuck, Spikes, Short };

inline const char* toString(SensorFault f) {
    switch (f) {
        case SensorFault::None:    return "исправен";
        case SensorFault::Offline: return "обрыв связи";
        case SensorFault::Stuck:   return "залипание";
        case SensorFault::Spikes:  return "выбросы";
        case SensorFault::Short:   return "КЗ цепи";
    }
    return "?";
}

class Sensor {
public:
    Sensor(std::string name, std::string unit, double minValid, double maxValid,
           double noise, double maxStep, std::size_t historySize = 60)
        : name_(std::move(name)), unit_(std::move(unit)), minValid_(minValid),
          maxValid_(maxValid), noise_(noise), maxStep_(maxStep), historySize_(historySize) {}

    // Снять показание с физической величины (с учётом внедрённой неисправности).
    void sample(double trueValue, std::mt19937& rng) {
        std::normal_distribution<double> noise(0.0, noise_);
        std::uniform_real_distribution<double> u(0.0, 1.0);
        std::optional<double> r;
        switch (fault_) {
            case SensorFault::None:    r = trueValue + noise(rng); break;
            case SensorFault::Offline: r.reset(); break;
            case SensorFault::Stuck:   r = stuckValue_; break;
            case SensorFault::Spikes: {
                double v = trueValue + noise(rng);
                if (u(rng) < 0.25) v += (u(rng) < 0.5 ? -1.0 : 1.0) * maxStep_ * (3.0 + 5.0 * u(rng));
                r = v;
                break;
            }
            case SensorFault::Short: r = maxValid_ + (maxValid_ - minValid_) * 0.5; break;
        }
        reading_ = r;
        history_.push_back(r);
        if (history_.size() > historySize_) history_.pop_front();
    }

    void inject(SensorFault f) {
        if (f == SensorFault::Stuck) stuckValue_ = reading_.value_or((minValid_ + maxValid_) / 2);
        fault_ = f;
    }
    void repair() { fault_ = SensorFault::None; }

    std::optional<double> reading() const { return reading_; }
    bool inRange(double v) const { return v >= minValid_ && v <= maxValid_; }

    // Залипание: вся история заполнена и показания не меняются вообще (у живого датчика всегда есть шум).
    bool isStuck() const {
        if (history_.size() < historySize_) return false;
        double lo = 1e300, hi = -1e300;
        for (const auto& h : history_) {
            if (!h) return false;
            lo = std::min(lo, *h);
            hi = std::max(hi, *h);
        }
        return (hi - lo) < 1e-9;
    }

    // Количество физически невозможных скачков между соседними отсчётами в окне истории.
    int jumpCount() const {
        int n = 0;
        for (std::size_t i = 1; i < history_.size(); ++i)
            if (history_[i] && history_[i - 1] && std::fabs(*history_[i] - *history_[i - 1]) > maxStep_) ++n;
        return n;
    }

    const std::string& name() const { return name_; }
    const std::string& unit() const { return unit_; }
    SensorFault fault() const { return fault_; }

private:
    std::string name_, unit_;
    double minValid_, maxValid_, noise_, maxStep_;
    std::size_t historySize_;
    SensorFault fault_ = SensorFault::None;
    double stuckValue_ = 0;
    std::optional<double> reading_;
    std::deque<std::optional<double>> history_;
};

} // namespace bacs
