// BACS — система автоматизации и диспетчеризации климата здания.
// Режимы:  bacs              — интерактивная консоль оператора
//          bacs --demo       — демонстрационный сценарий с внедрением неисправностей
//          --no-color        — без ANSI-цветов
#include <fstream>
#include <functional>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "Bacs.hpp"
#ifndef _WIN32
#include "WebServer.hpp"
#include <unistd.h>
#include <limits.h>
#endif

using namespace bacs;

namespace {

void printHelp() {
    std::cout <<
        "Команды:\n"
        "  status | s                 — мнемосхема (состояние зон)\n"
        "  run <мин>                  — моделировать N минут (по умолчанию 10)\n"
        "  alarms | a                 — активные тревоги\n"
        "  history                    — журнал тревог\n"
        "  equip                      — наработка и неисправности оборудования\n"
        "  ack <id> | ack all         — квитировать тревогу\n"
        "  sp <зона> <°C>             — уставка температуры\n"
        "  rh <зона> <%>              — уставка влажности\n"
        "  co2 <зона> <мин> <макс>    — пороги вентиляции по CO2, ppm\n"
        "  mode <зона> auto|off       — режим зоны\n"
        "  outdoor <°C>               — задать наружную температуру (базовую)\n"
        "  fault <зона> <устр> <тип>  — внедрить неисправность (для проверки FDD)\n"
        "      датчики: temp rh co2 dp       типы: offline stuck spikes short\n"
        "      устройства: heater cooler humid fan    типы: fail stuckon\n"
        "      фильтр: filter <0..100>  — степень загрязнения, %\n"
        "  repair <зона> <устр> | repair all — устранить неисправность\n"
        "  help | quit\n"
        "Зона задаётся номером (1..N).\n";
}

Sensor* sensorByName(Zone& z, const std::string& n) {
    if (n == "temp") return &z.tempS;
    if (n == "rh") return &z.rhS;
    if (n == "co2") return &z.co2S;
    if (n == "dp") return &z.dpS;
    return nullptr;
}
Actuator* actuatorByName(Zone& z, const std::string& n) {
    if (n == "heater") return &z.heater;
    if (n == "cooler") return &z.cooler;
    if (n == "humid") return &z.humidifier;
    if (n == "fan") return &z.fan;
    return nullptr;
}

void repairAll(BacsSystem& sys) {
    for (auto& z : sys.zones) {
        for (Sensor* s : {&z.tempS, &z.rhS, &z.co2S, &z.dpS}) s->repair();
        for (Actuator* a : {&z.heater, &z.cooler, &z.humidifier, &z.fan}) a->repair();
    }
}

// Возвращает false для выхода.
bool execute(BacsSystem& sys, const std::string& line) {
    std::istringstream in(line);
    std::string cmd;
    if (!(in >> cmd)) return true;

    auto zoneArg = [&](Zone*& z) -> bool {
        int idx = 0;
        if (!(in >> idx) || idx < 1 || idx > (int)sys.zones.size()) {
            std::cout << "Неверный номер зоны (1.." << sys.zones.size() << ")\n";
            return false;
        }
        z = &sys.zones[idx - 1];
        return true;
    };

    Zone* z = nullptr;
    if (cmd == "quit" || cmd == "exit" || cmd == "q") return false;
    else if (cmd == "help" || cmd == "h" || cmd == "?") printHelp();
    else if (cmd == "status" || cmd == "s") sys.printStatus();
    else if (cmd == "alarms" || cmd == "a") sys.printActiveAlarms();
    else if (cmd == "history") sys.printHistory();
    else if (cmd == "equip") sys.printEquipment();
    else if (cmd == "run" || cmd == "r") {
        double m = 10;
        in >> m;
        if (!(m >= 1 && m <= 1440)) { std::cout << "run <1..1440> — не больше суток за раз\n"; return true; }
        sys.run(m * 60);
        sys.printStatus();
    } else if (cmd == "ack") {
        std::string a;
        in >> a;
        if (a == "all") std::cout << "Квитировано: " << sys.alarms.ackAll() << "\n";
        else {
            try { if (!sys.alarms.ack(std::stoi(a))) std::cout << "Нет такой неквитированной тревоги\n"; }
            catch (...) { std::cout << "Использование: ack <id> | ack all\n"; }
        }
    } else if (cmd == "sp" || cmd == "rh") {
        double v;
        if (!zoneArg(z)) return true;
        if (!(in >> v)) { std::cout << "Укажите значение\n"; return true; }
        if (cmd == "sp") {
            if (v < 15 || v > 28) { std::cout << "Допустимый диапазон уставки 15..28 °C\n"; return true; }
            z->setTempSetpoint(v, sys.time());
        } else {
            if (v < 20 || v > 60) { std::cout << "Допустимый диапазон 20..60 %\n"; return true; }
            z->spRh = v;
        }
        std::cout << "Уставка принята: " << z->name << "\n";
    } else if (cmd == "co2") {
        double lo, hi;
        if (!zoneArg(z)) return true;
        if (!(in >> lo >> hi) || lo < 400 || hi <= lo) { std::cout << "Пример: co2 1 600 1000\n"; return true; }
        z->co2Low = lo; z->co2High = hi;
    } else if (cmd == "mode") {
        std::string m;
        if (!zoneArg(z)) return true;
        in >> m;
        if (m == "auto") { z->mode = ZoneMode::Auto; z->settleUntil = sys.time() + 3600; }
        else if (m == "off") z->mode = ZoneMode::Off;
        else { std::cout << "Режим: auto | off\n"; return true; }
        std::cout << z->name << ": режим " << m << "\n";
    } else if (cmd == "outdoor") {
        double v;
        if (in >> v) sys.outdoorBase = v;
    } else if (cmd == "fault") {
        std::string dev, type;
        if (!zoneArg(z)) return true;
        in >> dev >> type;
        if (dev == "filter") {
            try { z->filterClog = std::clamp(std::stod(type) / 100.0, 0.0, 1.0); }
            catch (...) { std::cout << "Пример: fault 2 filter 80\n"; return true; }
        } else if (Sensor* s = sensorByName(*z, dev)) {
            if (type == "offline") s->inject(SensorFault::Offline);
            else if (type == "stuck") s->inject(SensorFault::Stuck);
            else if (type == "spikes") s->inject(SensorFault::Spikes);
            else if (type == "short") s->inject(SensorFault::Short);
            else { std::cout << "Тип: offline | stuck | spikes | short\n"; return true; }
        } else if (Actuator* a = actuatorByName(*z, dev)) {
            if (type == "fail") a->inject(ActuatorFault::Failed);
            else if (type == "stuckon") a->inject(ActuatorFault::StuckOn);
            else { std::cout << "Тип: fail | stuckon\n"; return true; }
        } else { std::cout << "Неизвестное устройство\n"; return true; }
        std::cout << "Неисправность внедрена: " << z->name << " / " << dev << " / " << type << "\n";
    } else if (cmd == "repair") {
        std::string dev;
        in >> dev;
        if (dev == "all") { repairAll(sys); std::cout << "Все неисправности устранены\n"; return true; }
        std::istringstream again(dev);
        int idx = 0;
        if (!(again >> idx) || idx < 1 || idx > (int)sys.zones.size()) { std::cout << "repair <зона> <устр> | repair all\n"; return true; }
        z = &sys.zones[idx - 1];
        in >> dev;
        if (dev == "filter") z->filterClog = 0.05;
        else if (Sensor* s = sensorByName(*z, dev)) s->repair();
        else if (Actuator* a = actuatorByName(*z, dev)) a->repair();
        else { std::cout << "Неизвестное устройство\n"; return true; }
        std::cout << "Отремонтировано: " << z->name << " / " << dev << "\n";
    } else {
        std::cout << "Неизвестная команда. help — список команд.\n";
    }
    return true;
}

void interactive(BacsSystem& sys) {
    std::cout << "BACS — консоль оператора. Модельное время стартует в 08:00, шаг 10 с.\n";
    printHelp();
    sys.printStatus();
    std::string line;
    while (std::cout << "\nbacs> " && std::getline(std::cin, line))
        if (!execute(sys, line)) break;
}

// Демонстрационный сценарий: рабочий день 08:00–18:00 с отказами оборудования.
void demo(BacsSystem& sys) {
    struct Event { double hour; std::string desc; std::function<void()> action; };
    Zone& office = sys.zones[0];
    Zone& meet = sys.zones[1];
    Zone& server = sys.zones[2];
    meet.filterClogRate = 6e-5;   // ускоренное засорение фильтра переговорной

    std::vector<Event> events = {
        {9.5,  "Отказ нагревателя в «Офис 101»",            [&] { office.heater.inject(ActuatorFault::Failed); }},
        {10.25,"Залипание датчика CO2 в «Переговорной»",    [&] { meet.co2S.inject(SensorFault::Stuck); }},
        {11.0, "Ремонт нагревателя «Офис 101»",             [&] { office.heater.repair(); }},
        {11.5, "Обрыв связи с датчиком T в «Серверной»",    [&] { server.tempS.inject(SensorFault::Offline); }},
        {12.0, "Ремонт датчиков (Серверная T, Переговорная CO2)", [&] { server.tempS.repair(); meet.co2S.repair(); }},
        {13.0, "Отказ охладителя в «Серверной»",            [&] { server.cooler.inject(ActuatorFault::Failed); }},
        {13.75,"Ремонт охладителя «Серверной»",             [&] { server.cooler.repair(); }},
        {14.0, "Выбросы показаний датчика T в «Офис 101»",  [&] { office.tempS.inject(SensorFault::Spikes); }},
        {14.5, "Ремонт датчика T «Офис 101»",               [&] { office.tempS.repair(); }},
        {15.0, "Залипание охладителя во включённом состоянии («Офис 101»)", [&] { office.cooler.inject(ActuatorFault::StuckOn); }},
        {15.5, "Ремонт охладителя «Офис 101»",              [&] { office.cooler.repair(); }},
        {16.0, "Оператор: уставка «Офис 101» → 23.5 °C; квитирование всех тревог",
               [&] { office.setTempSetpoint(23.5, sys.time()); sys.alarms.ackAll(); }},
        {16.5, "Замена фильтра в «Переговорной»",           [&] { meet.filterClog = 0.05; meet.filterClogRate = 2e-7; }},
    };

    std::cout << "=== BACS: демонстрационный сценарий (рабочий день, наружная T ≈ "
              << sys.outdoorBase << " °C) ===\n";
    sys.step();
    sys.printStatus();
    std::size_t next = 0;
    const double endHour = 18.0;
    while (sys.hourOfDay() < endHour) {
        const double h = sys.hourOfDay();
        while (next < events.size() && h >= events[next].hour) {
            std::cout << sys.col.cyan() << "\n>>> [" << formatTime(sys.time()) << "] СОБЫТИЕ: "
                      << events[next].desc << sys.col.reset() << "\n";
            events[next].action();
            ++next;
        }
        sys.step();
        if (std::fmod(sys.time(), 3600.0) < 1e-6) sys.printStatus();
    }

    std::cout << "\n=== ИТОГ СМЕНЫ ===\n";
    sys.printActiveAlarms();
    sys.printHistory();
    sys.printEquipment();
    std::cout << "\nЖурнал тревог: bacs_alarms.log, тренды (1 мин): bacs_trend.csv\n";
}

#ifndef _WIN32
// Серверный режим: веб-интерфейс + Modbus TCP + MQTT.
int serve(bool color, int httpPort, int mbPort, int bacnetPort, int opcPort, const std::string& mqtt, const std::string& bind, std::string web) {
    BacsSystem sys(color, "bacs_alarms.log", "");   // тренды сервер держит в памяти; CSV рос бы без конца
    sys.quietEvents = true;
    if (web.empty()) {
        char exe[PATH_MAX] = {};
        const ssize_t n = ::readlink("/proc/self/exe", exe, sizeof exe - 1);
        const std::string dir = n > 0 ? std::string(exe, n).substr(0, std::string(exe, n).rfind('/')) : ".";
        for (const std::string& c : {std::string("web"), dir + "/web", dir + "/../web"})
            if (std::ifstream(c + "/index.html")) { web = c; break; }
        if (web.empty()) web = "web";
    }
    ModbusTcpServer mb;
    MqttPublisher mq;
    BacnetIpServer bn;
    OpcUaServer ua;
    if (!mqtt.empty() && !mq.configure(mqtt)) std::cerr << "MQTT: не удалось найти адрес " << mqtt << ", MQTT выключен\n";
    std::function<std::string(const std::string&)> cmd = [&](const std::string& line) {
        std::ostringstream cap;
        auto* old = std::cout.rdbuf(cap.rdbuf());
        execute(sys, line);
        std::cout.rdbuf(old);
        return cap.str();
    };
    WebServer web_(sys, mb, mq, bn, ua, cmd);
    if (!web_.start(httpPort, bind, web)) { std::cerr << "Не удалось открыть HTTP порт " << httpPort << "\n"; return 1; }
    if (mbPort > 0 && !mb.start(mbPort, bind)) std::cerr << "Modbus TCP: порт " << mbPort << " недоступен\n";
    if (bacnetPort > 0 && !bn.start(bacnetPort, bind)) std::cerr << "BACnet/IP: порт UDP " << bacnetPort << " недоступен\n";
    if (opcPort > 0 && !ua.start(opcPort, bind)) std::cerr << "OPC UA: порт " << opcPort << " недоступен\n";
    std::cout << "BACS сервер: http://" << bind << ":" << httpPort << "/  Modbus TCP: "
              << (mb.running() ? std::to_string(mbPort) : "выкл") << "  BACnet/IP: "
              << (bn.running() ? std::to_string(bacnetPort) : "выкл") << "  OPC UA: " << (ua.running() ? std::to_string(opcPort) : "выкл") << "  MQTT: " << (mqtt.empty() ? "выкл" : mqtt)
              << "\nКаталог UI: " << web << "\n" << std::flush;
    web_.run();
    return 0;
}
#endif

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif
    bool color = true, demoMode = false, serveMode = false;
    int httpPort = 8080, mbPort = 1502, bacnetPort = 47808, opcPort = 4840;
    std::string mqtt, bind = "127.0.0.1", webDir;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&]() { return i + 1 < argc ? std::string(argv[++i]) : std::string(); };
        if (a == "--no-color") color = false;
        else if (a == "--demo") demoMode = true;
        else if (a == "--serve") serveMode = true;
        else if (a == "--port") httpPort = std::atoi(next().c_str());
        else if (a == "--modbus") mbPort = std::atoi(next().c_str());
        else if (a == "--bacnet") bacnetPort = std::atoi(next().c_str());
        else if (a == "--opcua") opcPort = std::atoi(next().c_str());
        else if (a == "--mqtt") mqtt = next();
        else if (a == "--bind") bind = next();
        else if (a == "--web") webDir = next();
        else if (a == "--help" || a == "-h") {
            std::cout << "Использование: bacs [--demo] [--no-color]\n"
                         "               bacs --serve [--port 8080] [--modbus 1502] [--bacnet 47808] [--opcua 4840] [--mqtt host:1883] [--bind 127.0.0.1] [--web dir]\n";
            printHelp();
            return 0;
        }
    }
#ifndef _WIN32
    if (serveMode) return serve(color, httpPort, mbPort, bacnetPort, opcPort, mqtt, bind, webDir);
#else
    (void)serveMode; (void)httpPort; (void)mbPort; (void)bacnetPort; (void)opcPort; (void)mqtt; (void)bind; (void)webDir;
#endif
    BacsSystem sys(color);
    if (demoMode) demo(sys);
    else interactive(sys);
    return 0;
}
