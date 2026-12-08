#pragma once
// Обнаружение неисправностей (FDD): датчики, исполнительные устройства,
// отклонения параметров климата, засорение фильтра, конфликты регулирования.
// Копия этих правил есть в web/sim.js (демо на GitHub Pages) — менять вместе.
#include <cmath>
#include <cstdio>
#include <map>
#include <string>

#include "Alarm.hpp"
#include "Zone.hpp"

namespace bacs {

class FaultDetector {
public:
    void evaluate(Zone& z, AlarmManager& am, double t, double dt) {
        const std::string& zn = z.name;

        // --- 1. Датчики ---
        z.tempOk = checkSensor(z.tempS, zn, am, dt);
        z.rhOk   = checkSensor(z.rhS, zn, am, dt);
        z.co2Ok  = checkSensor(z.co2S, zn, am, dt);
        z.dpOk   = checkSensor(z.dpS, zn, am, dt);

        // --- 2. Исполнительные устройства ---
        checkActuator(z.heater, zn, am, dt);
        checkActuator(z.cooler, zn, am, dt);
        checkActuator(z.humidifier, zn, am, dt);
        checkActuator(z.fan, zn, am, dt);

        am.set(held(zn + "heatcool", z.heater.feedback() > 0.05 && z.cooler.feedback() > 0.05 && !z.fallback,
                    dt, 120),
               zn + " / Регулирование", "HEAT_COOL_CONFLICT", Severity::Warning,
               "Одновременная работа нагрева и охлаждения (перерасход энергии)");

        am.set(z.fallback && z.mode == ZoneMode::Auto, zn + " / Регулирование", "FALLBACK_MODE",
               Severity::Warning, "Аварийный режим: регулирование T по фиксированной мощности");

        if (z.mode == ZoneMode::Off) {
            clearProcess(z, am);
            return;
        }

        // --- 3. Параметры климата ---
        const bool settled = t >= z.settleUntil;
        const auto tr = z.tempS.reading();
        if (z.tempOk && tr) {
            const double dev = *tr - z.spTemp;
            const bool crit = held(zn + "tdev4", std::fabs(dev) > 4.0, dt, 600) && settled;
            const bool warn = held(zn + "tdev2", std::fabs(dev) > 2.0, dt, 1200) && settled;
            const std::string msg = fmt("Температура %.1f °C, уставка %.1f °C (откл. %+.1f)", *tr, z.spTemp, dev);
            if (crit) am.raise(zn + " / Температура", "TEMP_DEVIATION", Severity::Critical, msg);
            else am.set(warn, zn + " / Температура", "TEMP_DEVIATION", Severity::Warning, msg);

            // Нехватка мощности: устройство на 100% давно, а температура не дотягивает
            am.set(held(zn + "hcap", z.heater.commandValue() > 0.98 && dev < -1.0, dt, 1800),
                   zn + " / Нагреватель", "LOW_CAPACITY", Severity::Warning,
                   "Нагрев 100% более 30 мин, температура ниже уставки");
            am.set(held(zn + "ccap", z.cooler.commandValue() > 0.98 && dev > 1.0, dt, 1800),
                   zn + " / Охладитель", "LOW_CAPACITY", Severity::Warning,
                   "Охлаждение 100% более 30 мин, температура выше уставки");
        } else {
            am.clear(zn + " / Температура", "TEMP_DEVIATION");
        }

        const auto hr = z.rhS.reading();
        if (z.rhOk && hr) {
            am.set(held(zn + "rh", *hr < 25 || *hr > 65, dt, 900), zn + " / Влажность", "HUMIDITY_RANGE",
                   Severity::Warning, fmt("Влажность %.0f%% вне диапазона 25..65%%", *hr));
        } else {
            am.clear(zn + " / Влажность", "HUMIDITY_RANGE");
        }

        const auto cr = z.co2S.reading();
        if (z.co2Ok && cr) {
            const bool crit = held(zn + "co2c", *cr > 2000, dt, 300);
            const bool warn = held(zn + "co2w", *cr > 1200, dt, 600);
            const std::string msg = fmt("CO2 %.0f ppm — недостаточная вентиляция", *cr);
            if (crit) am.raise(zn + " / Качество воздуха", "CO2_HIGH", Severity::Critical, msg);
            else am.set(warn, zn + " / Качество воздуха", "CO2_HIGH", Severity::Warning, msg);
        } else {
            am.clear(zn + " / Качество воздуха", "CO2_HIGH");
        }

        // --- 4. Фильтр: перепад, приведённый к 100% скорости вентилятора ---
        const auto dp = z.dpS.reading();
        const double f = z.fan.feedback();
        if (z.dpOk && dp && f > 0.15) {   // 0.15: в серверной вентилятор всегда на 20%
            const double norm = *dp / (f * f);
            const std::string msg = fmt("Перепад на фильтре %.0f Па (приведённый) — требуется замена", norm);
            const bool crit = held(zn + "fltc", norm > 420, dt, 300);
            const bool warn = held(zn + "fltw", norm > 300, dt, 300);
            if (crit) am.raise(zn + " / Фильтр", "FILTER_CLOGGED", Severity::Critical, msg);
            else am.set(warn, zn + " / Фильтр", "FILTER_CLOGGED", Severity::Warning, msg);
        }
    }

private:
    static std::string fmt(const char* f, double a, double b = 0, double c = 0) {
        char buf[256];
        std::snprintf(buf, sizeof buf, f, a, b, c);
        return buf;
    }

    // Условие выдержано непрерывно не менее delay секунд (фильтр дребезга).
    bool held(const std::string& key, bool cond, double dt, double delay) {
        double& e = timers_[key];
        e = cond ? e + dt : 0.0;
        return cond && e >= delay;
    }

    bool checkSensor(const Sensor& s, const std::string& zone, AlarmManager& am, double dt) {
        const std::string src = zone + " / " + s.name();
        const auto r = s.reading();
        const bool offline = !r;
        const bool range = r && !s.inRange(*r);
        const bool stuck = s.isStuck();
        const bool noisy = s.jumpCount() >= 4;

        am.set(held(src + "off", offline, dt, 30), src, "SENSOR_OFFLINE", Severity::Critical,
               "Нет данных (обрыв связи)");
        am.set(held(src + "rng", range, dt, 20), src, "SENSOR_RANGE", Severity::Critical,
               "Показание вне физического диапазона (КЗ/обрыв цепи)");
        am.set(stuck, src, "SENSOR_STUCK", Severity::Warning, "Показание не меняется 10 мин (залипание)");
        am.set(noisy, src, "SENSOR_NOISY", Severity::Warning, "Недостоверные скачки показаний");
        return !(offline || range || stuck || noisy);
    }

    void checkActuator(const Actuator& a, const std::string& zone, AlarmManager& am, double dt) {
        const std::string src = zone + " / " + a.name();
        am.set(held(src + "nofb", a.commandValue() > 0.1 && a.feedback() < 0.01, dt, 60), src, "NO_FEEDBACK",
               Severity::Critical, "Есть команда, нет обратной связи — отказ устройства");
        am.set(held(src + "unc", a.commandValue() < 0.01 && a.feedback() > 0.1, dt, 60), src, "UNCOMMANDED_RUN",
               Severity::Critical, "Работает без команды — залипание пускателя/клапана");
    }

    void clearProcess(Zone& z, AlarmManager& am) {
        am.clear(z.name + " / Температура", "TEMP_DEVIATION");
        am.clear(z.name + " / Влажность", "HUMIDITY_RANGE");
        am.clear(z.name + " / Качество воздуха", "CO2_HIGH");
        am.clear(z.name + " / Нагреватель", "LOW_CAPACITY");
        am.clear(z.name + " / Охладитель", "LOW_CAPACITY");
    }

    std::map<std::string, double> timers_;
};

} // namespace bacs
