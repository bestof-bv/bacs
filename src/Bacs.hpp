#pragma once
// Диспетчерская система: опрос зон, цикл регулирования, FDD, тренды, отображение.
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

#include "Alarm.hpp"
#include "FaultDetector.hpp"
#include "Zone.hpp"

namespace bacs {

// Выравнивание с учётом UTF-8 (кириллица занимает 2 байта, но 1 знакоместо).
inline std::string pad(const std::string& s, std::size_t width) {
    std::size_t cps = 0;
    for (unsigned char c : s) cps += (c & 0xC0) != 0x80;
    return cps >= width ? s : s + std::string(width - cps, ' ');
}

struct Colors {
    bool on = true;
    const char* red() const { return on ? "\033[31;1m" : ""; }
    const char* yellow() const { return on ? "\033[33m" : ""; }
    const char* green() const { return on ? "\033[32m" : ""; }
    const char* cyan() const { return on ? "\033[36m" : ""; }
    const char* reset() const { return on ? "\033[0m" : ""; }
};

class BacsSystem {
public:
    static constexpr double kDt = 10.0;  // шаг цикла контроллера, с

    explicit BacsSystem(bool color, const std::string& alarmLog = "bacs_alarms.log",
                        const std::string& trendCsv = "bacs_trend.csv")
        : alarms(alarmLog), trend_(trendCsv), rng_(42) {
        col.on = color;
        //                       C     UA    Нагр Охл  Вент  V    Расх  Внутр Увл    АвН  АвО  Люди
        zones.emplace_back("Офис 101",     ZoneParams{4000, 0.15, 10.0, 5.0, 0.30, 150, 0.5, 0.3, 0.03, 0.6, 0.0, 10}, 22.0, 40.0);
        zones.emplace_back("Переговорная", ZoneParams{2500, 0.08, 6.0, 4.0, 0.20,  80, 0.3, 0.1, 0.03, 0.5, 0.0, 12}, 21.5, 40.0);
        zones.emplace_back("Серверная",    ZoneParams{3000, 0.05, 1.0, 15.0, 0.05, 60, 0.1, 8.0, 0.02, 0.0, 0.7, 0}, 22.0, 45.0);
        zones[2].co2Low = 800; zones[2].co2High = 1200;

        if (trend_) trend_ << "время;зона;T;уставка;RH;CO2;dP;нагрев;охлаждение;увлажнение;вентилятор\n";

        alarms.setListener([this](const Alarm& a, const std::string& ev) {
            if (quietEvents) return;
            const char* c = ev == "НОРМА" || ev == "КВИТИРОВАНО" ? col.green()
                          : a.severity == Severity::Critical ? col.red() : col.yellow();
            std::cout << c << "[" << formatTime(t_) << "] " << pad(ev, 11) << " #" << a.id << " "
                      << toString(a.severity) << "  " << a.source << ": " << a.message << col.reset() << "\n";
        });
    }

    double time() const { return t_; }
    double hourOfDay() const { return std::fmod(t_ / 3600.0 + 8.0, 24.0); }

    double outdoorTemp() const {
        const double h = hourOfDay();
        return outdoorBase + 3.0 * std::sin((h - 9.0) / 24.0 * 2.0 * M_PI) + outdoorOffset;
    }

    void step() {
        const double tOut = outdoorTemp();
        alarms.setTime(t_);
        updateOccupancy();
        for (auto& z : zones) {
            z.measure(rng_);                          // 1. опрос датчиков
            detector_.evaluate(z, alarms, t_, kDt);   // 2. диагностика (FDD)
            z.control(kDt, tOut);                     // 3. регулирование
            z.simulate(kDt, tOut);                    // 4. реакция объекта
        }
        if (trend_ && std::fmod(t_, 60.0) < 1e-6) writeTrend();
        t_ += kDt;
    }

    void run(double seconds) {
        const double end = t_ + seconds;
        while (t_ < end - 1e-9) step();
    }

    void printStatus() const {
        const int crit = alarms.activeCount(Severity::Critical), warn = alarms.activeCount(Severity::Warning);
        std::cout << col.cyan() << "\n══ BACS │ " << formatTime(t_) << " │ Наружный воздух: "
                  << fmt1(outdoorTemp()) << " °C │ Тревоги: " << col.reset()
                  << (crit ? col.red() : "") << "авар " << crit << col.reset() << ", "
                  << (warn ? col.yellow() : "") << "пред " << warn << col.reset()
                  << col.cyan() << " ══" << col.reset() << "\n";
        std::cout << " # " << pad("Зона", 14) << pad("Режим", 7) << pad("T,°C", 8) << pad("Уст.", 6)
                  << pad("RH,%", 6) << pad("CO2", 6) << pad("ΔPф,Па", 8) << pad("Люди", 5)
                  << pad("Нагр", 6) << pad("Охл", 6) << pad("Увл", 6) << pad("Вент", 6) << "\n";
        for (std::size_t i = 0; i < zones.size(); ++i) {
            const Zone& z = zones[i];
            std::string mode = z.mode == ZoneMode::Off ? "ВЫКЛ" : z.fallback ? "АВАР" : "АВТО";
            std::cout << " " << i + 1 << " " << pad(z.name, 14) << pad(mode, 7)
                      << pad(val(z.tempS, z.tempOk, 1), 8) << pad(fmt1(z.spTemp), 6)
                      << pad(val(z.rhS, z.rhOk, 0), 6) << pad(val(z.co2S, z.co2Ok, 0), 6)
                      << pad(val(z.dpS, z.dpOk, 0), 8) << pad(std::to_string((int)z.occupants), 5)
                      << pad(pct(z.heater), 6) << pad(pct(z.cooler), 6) << pad(pct(z.humidifier), 6)
                      << pad(pct(z.fan), 6) << "\n";
        }
    }

    void printActiveAlarms() const {
        const auto act = alarms.active();
        if (act.empty()) { std::cout << col.green() << "Активных тревог нет.\n" << col.reset(); return; }
        std::cout << "Активные тревоги (* — не квитирована):\n";
        for (const Alarm* a : act) {
            std::cout << (a->severity == Severity::Critical ? col.red() : col.yellow())
                      << (a->acked ? "  " : " *") << "#" << a->id << " " << toString(a->severity) << " "
                      << formatTime(a->raisedAt) << "  " << a->source << " [" << a->code << "]: "
                      << a->message << col.reset() << "\n";
        }
    }

    void printHistory() const {
        std::cout << "Журнал тревог:\n";
        for (const auto& a : alarms.history()) {
            std::cout << "  #" << a.id << " " << toString(a.severity) << "  " << formatTime(a.raisedAt) << " → "
                      << (a.clearedAt ? formatTime(*a.clearedAt) : std::string("активна     ")) << "  "
                      << a.source << " [" << a.code << "]\n";
        }
    }

    void printEquipment() const {
        std::cout << "Наработка и состояние оборудования:\n";
        for (const auto& z : zones) {
            std::cout << "  " << z.name << ": ";
            for (const Actuator* a : {&z.heater, &z.cooler, &z.humidifier, &z.fan})
                std::cout << a->name() << " " << fmt1(a->runtimeHours()) << " ч (" << toString(a->fault()) << ");  ";
            std::cout << "фильтр загрязнён на " << (int)std::round(z.filterClog * 100) << "%\n";
        }
    }

    std::vector<Zone> zones;
    AlarmManager alarms;
    Colors col;
    double outdoorBase = -6.0;
    double outdoorOffset = 0.0;
    bool quietEvents = false;

private:
    static std::string fmt1(double v) { char b[32]; std::snprintf(b, sizeof b, "%.1f", v); return b; }
    static std::string pct(const Actuator& a) {
        std::string s = std::to_string((int)std::round(a.output() * 100)) + "%";
        return a.fault() == ActuatorFault::None ? s : s + "!";
    }
    static std::string val(const Sensor& s, bool ok, int prec) {
        const auto r = s.reading();
        if (!r) return "---";
        char b[32];
        std::snprintf(b, sizeof b, "%.*f%s", prec, *r, ok ? "" : "?");
        return b;
    }

    void updateOccupancy() {
        const double h = hourOfDay();
        const bool work = h >= 9.0 && h < 18.0;
        const bool lunch = h >= 13.0 && h < 14.0;
        zones[0].occupants = work ? (lunch ? 4 : zones[0].p.maxOccupants) : 0;
        const bool meeting = (h >= 10.0 && h < 11.5) || (h >= 14.0 && h < 15.5) || (h >= 16.5 && h < 17.5);
        zones[1].occupants = meeting ? zones[1].p.maxOccupants : 0;
        zones[2].occupants = 0;
    }

    void writeTrend() {
        for (const auto& z : zones) {
            char line[256];
            std::snprintf(line, sizeof line, "%s;%s;%.2f;%.1f;%.1f;%.0f;%.0f;%.2f;%.2f;%.2f;%.2f\n",
                          formatTime(t_).c_str(), z.name.c_str(), z.T, z.spTemp, z.RH, z.CO2, z.filterDp(),
                          z.heater.output(), z.cooler.output(), z.humidifier.output(), z.fan.output());
            trend_ << line;
        }
    }

    std::ofstream trend_;
    std::mt19937 rng_;
    FaultDetector detector_;
    double t_ = 0.0;
};

} // namespace bacs
