#pragma once
// Климатическая зона: физическая модель помещения + локальный контроллер.
#include <algorithm>
#include <cmath>
#include <random>
#include <string>

#include "Actuator.hpp"
#include "Pid.hpp"
#include "Sensor.hpp"

namespace bacs {

struct ZoneParams {
    double capacitance;   // теплоёмкость помещения, кДж/К
    double ua;            // теплопотери через ограждения, кВт/К
    double heaterKw;      // мощность нагрева, кВт
    double coolerKw;      // мощность охлаждения, кВт
    double ventKwPerK;    // теплопотери с вентиляцией при 100% расхода, кВт/К
    double volume;        // объём, м³
    double maxAirflow;    // расход приточного воздуха, м³/с
    double internalKw;    // внутренние теплопритоки (оборудование), кВт
    double humidRate;     // скорость увлажнения при 100%, %RH/с
    double fallbackHeat;  // аварийная мощность нагрева при отказе датчика T
    double fallbackCool;  // аварийная мощность охлаждения при отказе датчика T
    int maxOccupants;
};

enum class ZoneMode { Auto, Off };

class Zone {
public:
    Zone(std::string n, ZoneParams params, double spT, double spH)
        : name(std::move(n)), p(params), spTemp(spT), spRh(spH),
          tempS("Датчик температуры", "°C", -40, 80, 0.05, 0.5),
          rhS("Датчик влажности", "%", 0, 100, 0.4, 3.0),
          co2S("Датчик CO2", "ppm", 300, 5000, 8.0, 80.0),
          dpS("Датчик перепада на фильтре", "Па", -50, 1000, 2.0, 120.0),
          heater("Нагреватель"), cooler("Охладитель"), humidifier("Увлажнитель"), fan("Вентилятор"),
          tempPid(0.4, 0.4 / 900.0, 0.0, -1.0, 1.0),
          rhPid(0.08, 0.08 / 600.0, 0.0, 0.0, 1.0) {
        T = spTemp - 2.0;
        RH = 35;
        CO2 = 450;
    }

    // ---------- физика ----------
    double airflowFrac() const { return fan.output() * (1.0 - 0.6 * filterClog); }
    double filterDp() const {
        const double f = fan.output();
        return f * f * (80.0 + 420.0 * filterClog);
    }

    void simulate(double dt, double tOut) {
        const double af = airflowFrac();
        const double q = p.ua * (tOut - T) + af * p.ventKwPerK * (tOut - T) +
                         heater.output() * p.heaterKw - cooler.output() * p.coolerKw +
                         p.internalKw + occupants * 0.1;
        T += q / p.capacitance * dt;

        const double ach = af * p.maxAirflow / p.volume;  // 1/с
        CO2 += (occupants * 5.2e-6 * 1e6 / p.volume - ach * (CO2 - 420.0)) * dt;

        // Влажность (упрощённо): зимний приточный воздух сухой (~20%).
        RH += (ach * 0.5 * (20.0 - RH) + humidifier.output() * p.humidRate +
               occupants * 0.0004 - cooler.output() * 0.003 + 0.0001 * (30.0 - RH)) * dt;
        RH = std::clamp(RH, 5.0, 95.0);

        filterClog = std::min(1.0, filterClog + filterClogRate * fan.output() * dt);
        heater.tick(dt); cooler.tick(dt); humidifier.tick(dt); fan.tick(dt);
    }

    void measure(std::mt19937& rng) {
        tempS.sample(T, rng);
        rhS.sample(RH, rng);
        co2S.sample(CO2, rng);
        dpS.sample(filterDp(), rng);
    }

    // ---------- управление ----------
    void control(double dt, double tOut) {
        if (mode == ZoneMode::Off) {
            heater.command(0); cooler.command(0); humidifier.command(0); fan.command(0);
            tempPid.reset(); rhPid.reset();
            fallback = false;
            return;
        }

        // Температура: один ПИД, split-range (u>0 — нагрев, u<0 — охлаждение)
        const auto tr = tempS.reading();
        if (tempOk && tr) {
            if (fallback) tempPid.reset();
            fallback = false;
            const double u = tempPid.update(spTemp, *tr, dt);
            heater.command(u > 0 ? u : 0);
            cooler.command(u < 0 ? -u : 0);
        } else {
            // Датчик недостоверен — безопасный фиксированный режим
            fallback = true;
            heater.command(tOut < 12.0 ? p.fallbackHeat : 0.0);
            cooler.command(p.fallbackCool);
        }

        // Влажность: ПИ-регулятор увлажнителя
        const auto hr = rhS.reading();
        if (rhOk && hr) humidifier.command(rhPid.update(spRh, *hr, dt));
        else { humidifier.command(0); rhPid.reset(); }

        // Вентиляция по CO2 (DCV): 20% минимум, 100% при co2High
        const auto cr = co2S.reading();
        if (co2Ok && cr) fan.command(std::clamp(0.2 + 0.8 * (*cr - co2Low) / (co2High - co2Low), 0.2, 1.0));
        else fan.command(0.7);
    }

    void setTempSetpoint(double sp, double now) {
        spTemp = sp;
        settleUntil = now + 3600;  // время на выход на новую уставку без тревог отклонения
    }

    std::string name;
    ZoneParams p;
    ZoneMode mode = ZoneMode::Auto;
    double spTemp, spRh;
    double co2Low = 600, co2High = 1000;

    // физическое состояние
    double T, RH, CO2;
    double filterClog = 0.1;        // 0 — чистый, 1 — забит
    double filterClogRate = 2e-7;   // естественное засорение, 1/с при 100% расхода
    double occupants = 0;

    Sensor tempS, rhS, co2S, dpS;
    Actuator heater, cooler, humidifier, fan;
    Pid tempPid, rhPid;

    // достоверность датчиков (выставляет детектор неисправностей)
    bool tempOk = true, rhOk = true, co2Ok = true, dpOk = true;
    bool fallback = false;
    double settleUntil = 5400;
};

} // namespace bacs
