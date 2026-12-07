#pragma once
// Исполнительные устройства (нагреватель, охладитель, увлажнитель, вентилятор)
// с сигналом обратной связи (датчик тока / реле потока) и наработкой.
#include <algorithm>
#include <string>

namespace bacs {

enum class ActuatorFault { None, Failed, StuckOn };

inline const char* toString(ActuatorFault f) {
    switch (f) {
        case ActuatorFault::None:    return "исправен";
        case ActuatorFault::Failed:  return "отказ";
        case ActuatorFault::StuckOn: return "залип во вкл.";
    }
    return "?";
}

class Actuator {
public:
    explicit Actuator(std::string name) : name_(std::move(name)) {}

    void command(double c) { cmd_ = std::clamp(c, 0.0, 1.0); }
    double commandValue() const { return cmd_; }

    // Фактическая мощность 0..1
    double output() const {
        switch (fault_) {
            case ActuatorFault::None:    return cmd_;
            case ActuatorFault::Failed:  return 0.0;
            case ActuatorFault::StuckOn: return 1.0;
        }
        return 0.0;
    }
    // Обратная связь (то, что видит контроллер)
    double feedback() const { return output(); }

    void tick(double dt) { if (output() > 0.01) runtime_ += dt; }
    double runtimeHours() const { return runtime_ / 3600.0; }

    void inject(ActuatorFault f) { fault_ = f; }
    void repair() { fault_ = ActuatorFault::None; }
    ActuatorFault fault() const { return fault_; }
    const std::string& name() const { return name_; }

private:
    std::string name_;
    double cmd_ = 0.0;
    double runtime_ = 0.0;
    ActuatorFault fault_ = ActuatorFault::None;
};

} // namespace bacs
