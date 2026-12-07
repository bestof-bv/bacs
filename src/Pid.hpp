#pragma once
// ПИД-регулятор с ограничением выхода, защитой от интегрального насыщения
// и дифференцированием по измерению (без "удара" при смене уставки).

namespace bacs {

class Pid {
public:
    Pid(double kp, double ki, double kd, double outMin, double outMax)
        : kp_(kp), ki_(ki), kd_(kd), outMin_(outMin), outMax_(outMax) {}

    double update(double setpoint, double pv, double dt) {
        const double e = setpoint - pv;
        const double d = hasPrev_ ? -(pv - prevPv_) / dt : 0.0;
        prevPv_ = pv;
        hasPrev_ = true;

        const double iCandidate = integ_ + ki_ * e * dt;
        double u = kp_ * e + iCandidate + kd_ * d;
        if (u > outMax_) {
            u = outMax_;
            if (e < 0) integ_ = iCandidate;   // интегрируем только в сторону выхода из насыщения
        } else if (u < outMin_) {
            u = outMin_;
            if (e > 0) integ_ = iCandidate;
        } else {
            integ_ = iCandidate;
        }
        return u;
    }

    void reset() { integ_ = 0; hasPrev_ = false; }

private:
    double kp_, ki_, kd_, outMin_, outMax_;
    double integ_ = 0.0, prevPv_ = 0.0;
    bool hasPrev_ = false;
};

} // namespace bacs
