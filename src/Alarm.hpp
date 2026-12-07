#pragma once
// Менеджер тревог: активные тревоги без дублей, эскалация, квитирование,
// возврат в норму, журнал событий в файл.
#include <algorithm>
#include <cstdio>
#include <fstream>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace bacs {

enum class Severity { Info = 0, Warning = 1, Critical = 2 };

inline const char* toString(Severity s) {
    switch (s) {
        case Severity::Info:     return "ИНФО";
        case Severity::Warning:  return "ПРЕД";
        case Severity::Critical: return "АВАР";
    }
    return "?";
}

// Модельное время: старт в 08:00 первого дня.
inline std::string formatTime(double t) {
    long s = static_cast<long>(t) + 8L * 3600;
    long day = s / 86400 + 1;
    s %= 86400;
    char buf[40];
    std::snprintf(buf, sizeof buf, "Д%ld %02ld:%02ld:%02ld", day, s / 3600, (s / 60) % 60, s % 60);
    return buf;
}

struct Alarm {
    int id = 0;
    std::string source, code, message;
    Severity severity = Severity::Warning;
    double raisedAt = 0;
    std::optional<double> clearedAt;
    bool acked = false;
};

class AlarmManager {
public:
    using Listener = std::function<void(const Alarm&, const std::string& event)>;

    explicit AlarmManager(const std::string& logPath) : log_(logPath) {
        if (log_) log_ << "время;событие;id;класс;источник;код;сообщение\n";
    }

    void setListener(Listener l) { listener_ = std::move(l); }
    void setTime(double t) { now_ = t; }

    void raise(const std::string& source, const std::string& code, Severity sev, const std::string& msg) {
        const std::string key = source + "|" + code;
        auto it = active_.find(key);
        if (it != active_.end()) {
            Alarm& a = history_[it->second];
            if (sev != a.severity) {
                const bool up = sev > a.severity;
                a.severity = sev;
                a.message = msg;
                if (up) a.acked = false;
                emit(a, up ? "ЭСКАЛАЦИЯ" : "ПОНИЖЕНИЕ");
            }
            return;
        }
        Alarm a;
        a.id = nextId_++;
        a.source = source;
        a.code = code;
        a.message = msg;
        a.severity = sev;
        a.raisedAt = now_;
        history_.push_back(a);
        active_[key] = history_.size() - 1;
        emit(history_.back(), "ТРЕВОГА");
    }

    void clear(const std::string& source, const std::string& code) {
        auto it = active_.find(source + "|" + code);
        if (it == active_.end()) return;
        Alarm& a = history_[it->second];
        a.clearedAt = now_;
        active_.erase(it);
        emit(a, "НОРМА");
    }

    void set(bool condition, const std::string& source, const std::string& code, Severity sev,
             const std::string& msg) {
        if (condition) raise(source, code, sev, msg);
        else clear(source, code);
    }

    bool ack(int id) {
        for (auto& a : history_)
            if (a.id == id && !a.acked) {
                a.acked = true;
                emit(a, "КВИТИРОВАНО");
                return true;
            }
        return false;
    }

    int ackAll() {
        int n = 0;
        for (auto& [k, idx] : active_)
            if (!history_[idx].acked) { history_[idx].acked = true; emit(history_[idx], "КВИТИРОВАНО"); ++n; }
        return n;
    }

    std::vector<const Alarm*> active() const {
        std::vector<const Alarm*> v;
        for (const auto& [k, idx] : active_) v.push_back(&history_[idx]);
        std::sort(v.begin(), v.end(), [](const Alarm* a, const Alarm* b) {
            if (a->severity != b->severity) return a->severity > b->severity;
            return a->id < b->id;
        });
        return v;
    }

    int activeCount(Severity s) const {
        int n = 0;
        for (const auto& [k, idx] : active_) n += history_[idx].severity == s;
        return n;
    }
    int unackedCount() const {
        int n = 0;
        for (const auto& [k, idx] : active_) n += !history_[idx].acked;
        return n;
    }
    const std::vector<Alarm>& history() const { return history_; }

private:
    void emit(const Alarm& a, const std::string& event) {
        if (log_) {
            log_ << formatTime(now_) << ';' << event << ';' << a.id << ';' << toString(a.severity) << ';'
                 << a.source << ';' << a.code << ';' << a.message << '\n';
            log_.flush();
        }
        if (listener_) listener_(a, event);
    }

    std::ofstream log_;
    Listener listener_;
    std::vector<Alarm> history_;
    std::map<std::string, std::size_t> active_;
    int nextId_ = 1;
    double now_ = 0;
};

} // namespace bacs
