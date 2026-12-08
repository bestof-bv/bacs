#pragma once
// HTTP-сервер веб-интерфейса оператора + JSON API + главный цикл сервера.
#ifndef _WIN32
#include <poll.h>
#include <signal.h>

#include <array>
#include <chrono>
#include <deque>
#include <fstream>
#include <functional>
#include <sstream>
#include <thread>

#include "BacnetIp.hpp"
#include "OpcUa.hpp"
#include "Protocols.hpp"

namespace bacs {

inline std::string jesc(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        if (c == '"' || c == '\\') { o += '\\'; o += char(c); }
        else if (c == '\n') o += "\\n";
        else if (c < 0x20) o += ' ';
        else o += char(c);
    }
    return o;
}
inline std::string num(std::optional<double> v, int prec = 1) {
    if (!v) return "null";
    char b[32];
    std::snprintf(b, sizeof b, "%.*f", prec, *v);
    return b;
}

class WebServer {
public:
    using CmdFn = std::function<std::string(const std::string&)>;

    WebServer(BacsSystem& sys, ModbusTcpServer& mb, MqttPublisher& mq, BacnetIpServer& bn, OpcUaServer& ua, CmdFn cmd)
        : sys_(sys), mb_(mb), mq_(mq), bn_(bn), ua_(ua), cmd_(std::move(cmd)) {}
    ~WebServer() { if (fd_ >= 0) ::close(fd_); }

    bool start(int port, const std::string& bindAddr, const std::string& webDir) {
        webDir_ = webDir;
        port_ = port;
        bind_ = bindAddr;
        fd_ = openSocket(SOCK_STREAM, port, bindAddr);
        return fd_ >= 0;
    }

    double speed = 60.0;   // секунд модельного времени за секунду реального; 0 — пауза

    void run() {
        ::signal(SIGPIPE, SIG_IGN);
        using clk = std::chrono::steady_clock;
        auto last = clk::now();
        const auto t0 = last;
        double acc = 0;
        for (;;) {
            const auto now = clk::now();
            const double dtReal = std::chrono::duration<double>(now - last).count();
            last = now;
            acc += dtReal * speed;
            int guard = 0;
            while (acc >= BacsSystem::kDt && guard++ < 400) {
                sys_.step();
                acc -= BacsSystem::kDt;
                recordTrend();
            }
            if (acc > 10 * BacsSystem::kDt) acc = 0;   // не накапливаем отставание
            const double real = std::chrono::duration<double>(now - t0).count();
            mb_.service(sys_);
            bn_.service(sys_);
            ua_.service(sys_);
            mq_.service(sys_, real);
            serviceHttp();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
    }

    // Выполнить команду с перехватом stdout; команды скорости обрабатываются здесь.
    std::string command(const std::string& line) {
        std::istringstream in(line);
        std::string c;
        in >> c;
        if (c == "speed") {
            double v;
            if (in >> v && v >= 0 && v <= 3600) { speed = v; return "Скорость модели: x" + std::to_string((int)v) + "\n"; }
            return "speed <0..3600>\n";
        }
        return cmd_(line);
    }

private:
    // Значение заголовка без учёта регистра имени; пусто, если его нет.
    static std::string header(const std::string& data, const std::string& name) {
        std::string head = data.substr(0, data.find("\r\n\r\n"));
        for (char& ch : head) ch = (char)std::tolower((unsigned char)ch);
        const auto at = head.find("\r\n" + name + ":");
        if (at == std::string::npos) return {};
        auto b = at + 3 + name.size();
        const auto e = data.find("\r\n", b);
        while (b < e && data[b] == ' ') ++b;
        return data.substr(b, e - b);
    }

    void recordTrend() {
        if (sys_.time() - lastTrend_ < 60.0 - 1e-9) return;
        lastTrend_ = sys_.time();
        trendT_.push_back(sys_.time());
        if (trendT_.size() > 360) trendT_.pop_front();
        if (trend_.size() != sys_.zones.size()) trend_.resize(sys_.zones.size());
        for (std::size_t i = 0; i < sys_.zones.size(); ++i) {
            const Zone& z = sys_.zones[i];
            trend_[i].push_back({z.T, z.spTemp, z.RH, z.CO2});
            if (trend_[i].size() > 360) trend_[i].pop_front();
        }
    }

    std::string trendJson() const {
        std::ostringstream o;
        o << "{\"t\":[";
        for (std::size_t i = 0; i < trendT_.size(); ++i) o << (i ? "," : "") << (long)trendT_[i];
        o << "],\"zones\":[";
        for (std::size_t zi = 0; zi < trend_.size(); ++zi) {
            o << (zi ? "," : "") << "{\"name\":\"" << jesc(sys_.zones[zi].name) << "\"";
            const char* keys[] = {"T", "sp", "rh", "co2"};
            for (int k = 0; k < 4; ++k) {
                o << ",\"" << keys[k] << "\":[";
                for (std::size_t i = 0; i < trend_[zi].size(); ++i)
                    o << (i ? "," : "") << num(trend_[zi][i][k], k == 3 ? 0 : 2);
                o << "]";
            }
            o << "}";
        }
        o << "]}";
        return o.str();
    }

    std::string stateJson() const {
        std::ostringstream o;
        o << "{\"time\":\"" << formatTime(sys_.time()) << "\",\"tsec\":" << (long)sys_.time()
          << ",\"outdoor\":" << num(sys_.outdoorTemp()) << ",\"speed\":" << speed
          << ",\"crit\":" << sys_.alarms.activeCount(Severity::Critical)
          << ",\"warn\":" << sys_.alarms.activeCount(Severity::Warning)
          << ",\"unacked\":" << sys_.alarms.unackedCount() << ",\"zones\":[";
        for (std::size_t i = 0; i < sys_.zones.size(); ++i) {
            const Zone& z = sys_.zones[i];
            auto sf = [](const Sensor& s) { return std::string("\"") + toString(s.fault()) + "\""; };
            auto af = [](const Actuator& a) { return std::string("\"") + toString(a.fault()) + "\""; };
            o << (i ? "," : "") << "{\"id\":" << i + 1 << ",\"name\":\"" << jesc(z.name) << "\""
              << ",\"mode\":\"" << (z.mode == ZoneMode::Off ? "off" : z.fallback ? "fallback" : "auto") << "\""
              << ",\"T\":" << num(z.tempS.reading()) << ",\"sp\":" << num(z.spTemp)
              << ",\"rh\":" << num(z.rhS.reading(), 0) << ",\"spRh\":" << num(z.spRh, 0)
              << ",\"co2\":" << num(z.co2S.reading(), 0) << ",\"dp\":" << num(z.dpS.reading(), 0)
              << ",\"co2Low\":" << num(z.co2Low, 0) << ",\"co2High\":" << num(z.co2High, 0)
              << ",\"occ\":" << (int)z.occupants
              << ",\"heat\":" << num(z.heater.output() * 100, 0) << ",\"cool\":" << num(z.cooler.output() * 100, 0)
              << ",\"humid\":" << num(z.humidifier.output() * 100, 0) << ",\"fan\":" << num(z.fan.output() * 100, 0)
              << ",\"filter\":" << num(z.filterClog * 100, 0)
              << ",\"ok\":{\"temp\":" << (z.tempOk ? "true" : "false") << ",\"rh\":" << (z.rhOk ? "true" : "false")
              << ",\"co2\":" << (z.co2Ok ? "true" : "false") << ",\"dp\":" << (z.dpOk ? "true" : "false") << "}"
              << ",\"inject\":{\"temp\":" << sf(z.tempS) << ",\"rh\":" << sf(z.rhS) << ",\"co2\":" << sf(z.co2S)
              << ",\"dp\":" << sf(z.dpS) << ",\"heater\":" << af(z.heater) << ",\"cooler\":" << af(z.cooler)
              << ",\"humid\":" << af(z.humidifier) << ",\"fan\":" << af(z.fan) << "}"
              << ",\"hours\":{\"heater\":" << num(z.heater.runtimeHours()) << ",\"cooler\":" << num(z.cooler.runtimeHours())
              << ",\"humid\":" << num(z.humidifier.runtimeHours()) << ",\"fan\":" << num(z.fan.runtimeHours()) << "}}";
        }
        o << "],\"alarms\":[";
        // Активные тревоги отдаются всегда, завершённые — сколько влезет до 120 строк.
        const auto& h = sys_.alarms.history();
        std::vector<const Alarm*> rows;
        for (auto it = h.rbegin(); it != h.rend(); ++it) if (!it->clearedAt) rows.push_back(&*it);
        for (auto it = h.rbegin(); it != h.rend() && rows.size() < 120; ++it) if (it->clearedAt) rows.push_back(&*it);
        int n = 0;
        for (const Alarm* it : rows) {
            o << (n++ ? "," : "") << "{\"id\":" << it->id << ",\"sev\":" << (int)it->severity << ",\"raised\":\""
              << formatTime(it->raisedAt) << "\",\"cleared\":"
              << (it->clearedAt ? "\"" + formatTime(*it->clearedAt) + "\"" : std::string("null"))
              << ",\"acked\":" << (it->acked ? "true" : "false") << ",\"source\":\"" << jesc(it->source)
              << "\",\"code\":\"" << it->code << "\",\"msg\":\"" << jesc(it->message) << "\"}";
        }
        o << "],\"protocols\":[";
        o << "{\"name\":\"Modbus TCP\",\"role\":\"slave (сервер)\",\"state\":\"" << (mb_.running() ? "up" : "down")
          << "\",\"endpoint\":\"" << (mb_.running() ? mb_.bindAddr() + ":" + std::to_string(mb_.port()) : "—")
          << "\",\"detail\":\"клиентов: " << mb_.clientCount() << ", запросов: " << mb_.requests
          << ", ошибок: " << mb_.errors << "\"},";
        o << "{\"name\":\"MQTT\",\"role\":\"publisher (QoS 0, retain)\",\"state\":\""
          << (!mq_.enabled() ? "off" : mq_.connected() ? "up" : "down") << "\",\"endpoint\":\""
          << (mq_.enabled() ? mq_.endpoint() + ":" + std::to_string(mq_.port()) : "не настроен (--mqtt host:port)")
          << "\",\"detail\":\"опубликовано: " << mq_.published << "\"},";
        o << "{\"name\":\"BACnet/IP\",\"role\":\"устройство (Who-Is, ReadProperty, WriteProperty)\",\"state\":\""
          << (bn_.running() ? "up" : "down") << "\",\"endpoint\":\""
          << (bn_.running() ? "udp://" + bn_.bindAddr() + ":" + std::to_string(bn_.port()) + ", device " + std::to_string(bn_.deviceInstance) : "—")
          << "\",\"detail\":\"запросов: " << bn_.requests << ", ошибок: " << bn_.errors << "\"},";
        o << "{\"name\":\"OPC UA\",\"role\":\"сервер (None, anonymous: Browse/Read/Write)\",\"state\":\""
          << (ua_.running() ? "up" : "down") << "\",\"endpoint\":\""
          << (ua_.running() ? "opc.tcp://" + ua_.bindAddr() + ":" + std::to_string(ua_.port()) : "—")
          << "\",\"detail\":\"клиентов: " << ua_.clientCount() << ", запросов: " << ua_.requests
          << ", ошибок: " << ua_.errors << "\"}]}";
        return o.str();
    }

    std::string pointsJson() const {
        std::ostringstream o;
        o << "[";
        bool first = true;
        for (std::size_t zi = 0; zi < sys_.zones.size(); ++zi)
            for (const auto& pd : kPoints) {
                const int addr = int(zi) * kRegsPerZone + pd.idx;
                o << (first ? "" : ",") << "{\"zone\":\"" << jesc(sys_.zones[zi].name) << "\",\"name\":\"" << pd.name
                  << "\",\"unit\":\"" << pd.unit << "\",\"rw\":" << (pd.writable ? "true" : "false")
                  << ",\"modbus\":" << addr << ",\"scale\":" << pd.scale
                  << ",\"mqtt\":\"bacs/z" << zi + 1 << "/" << pd.key << "\",\"bacnet\":\""
                  << (pd.writable ? "AV" : "AI") << addr << "\",\"opcua\":\"ns=2;s=BACS.Z" << zi + 1 << "." << pd.key
                  << "\"}";
                first = false;
            }
        o << "]";
        return o.str();
    }

    std::string readFile(const std::string& name) const {
        std::ifstream f(webDir_ + "/" + name, std::ios::binary);
        std::stringstream ss;
        ss << f.rdbuf();
        return ss.str();
    }

    static void send(int fd, int code, const std::string& type, const std::string& body) {
        const char* st = code == 200 ? "OK" : code == 404 ? "Not Found" : code == 403 ? "Forbidden" : "Bad Request";
        std::string h = "HTTP/1.1 " + std::to_string(code) + " " + st + "\r\nContent-Type: " + type +
                        "\r\nContent-Length: " + std::to_string(body.size()) +
                        "\r\nCache-Control: no-store\r\nConnection: close\r\n\r\n";
        h += body;
        std::size_t off = 0;
        while (off < h.size()) {
            const ssize_t n = ::send(fd, h.data() + off, h.size() - off, MSG_NOSIGNAL);
            if (n <= 0) break;
            off += n;
        }
    }

    void serviceHttp() {
        for (int c; (c = ::accept(fd_, nullptr, nullptr)) >= 0;) {
            // shortcut: HTTP в главном потоке, один клиент держит цикл не дольше 0,5 с; при доступе из сети — отдельный поток
            using clk = std::chrono::steady_clock;
            const auto deadline = clk::now() + std::chrono::milliseconds(500);
            timeval tv{0, 500000};
            ::setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
            std::string data;
            char buf[4096];
            std::size_t need = std::string::npos;
            for (;;) {
                const auto left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - clk::now()).count();
                pollfd p{c, POLLIN, 0};
                if (left <= 0 || ::poll(&p, 1, (int)left) <= 0) break;
                const ssize_t n = ::recv(c, buf, sizeof buf, 0);
                if (n <= 0) break;
                data.append(buf, n);
                const auto he = data.find("\r\n\r\n");
                if (he != std::string::npos) {
                    if (need == std::string::npos) {
                        need = he + 4;
                        need += std::min<std::size_t>(std::atoi(header(data, "content-length").c_str()), 4096);
                    }
                    if (data.size() >= need) break;
                }
                if (data.size() > 16384) break;
            }
            handle(c, data);
            ::close(c);
        }
    }

    void handle(int c, const std::string& data) {
        std::istringstream in(data);
        std::string method, path, ver;
        in >> method >> path >> ver;
        const auto he = data.find("\r\n\r\n");
        const std::string body = he == std::string::npos ? "" : data.substr(he + 4);
        // Защита от DNS rebinding (чужой Host) и CSRF (команда со страницы другого сайта).
        const std::string host = header(data, "host"), origin = header(data, "origin");
        const std::string p = ":" + std::to_string(port_);
        const bool hostOk = bind_ == "0.0.0.0" ? !host.empty()
                          : host == bind_ + p || host == "127.0.0.1" + p || host == "localhost" + p;
        if (!hostOk || (method == "POST" && !origin.empty() && origin != "http://" + host)) {
            send(c, 403, "text/plain; charset=utf-8", "запрос с чужого сайта отклонён");
            return;
        }
        if (method == "GET" && (path == "/" || path == "/index.html")) {
            const std::string html = readFile("index.html");
            if (html.empty()) send(c, 404, "text/plain; charset=utf-8", "web/index.html не найден (--web <каталог>)");
            else send(c, 200, "text/html; charset=utf-8", html);
        } else if (method == "GET" && path == "/sim.js") {
            const std::string js = readFile("sim.js");
            if (js.empty()) send(c, 404, "text/plain; charset=utf-8", "sim.js не найден");
            else send(c, 200, "application/javascript; charset=utf-8", js);
        } else if (method == "GET" && path == "/api/state") send(c, 200, "application/json; charset=utf-8", stateJson());
        else if (method == "GET" && path == "/api/trend") send(c, 200, "application/json; charset=utf-8", trendJson());
        else if (method == "GET" && path == "/api/points") send(c, 200, "application/json; charset=utf-8", pointsJson());
        else if (method == "POST" && path == "/api/cmd") {
            std::string line = body.substr(0, body.find_first_of("\r\n"));
            std::istringstream l(line);
            std::string first;
            l >> first;
            if (first == "quit" || first == "exit" || first == "q") send(c, 400, "text/plain; charset=utf-8", "недоступно");
            else send(c, 200, "text/plain; charset=utf-8", command(line));
        } else send(c, 404, "text/plain; charset=utf-8", "not found");
    }

    BacsSystem& sys_;
    ModbusTcpServer& mb_;
    MqttPublisher& mq_;
    BacnetIpServer& bn_;
    OpcUaServer& ua_;
    CmdFn cmd_;
    int fd_ = -1, port_ = 0;
    std::string webDir_, bind_;
    double lastTrend_ = -1e9;
    std::deque<double> trendT_;
    std::vector<std::deque<std::array<double, 4>>> trend_;
};

} // namespace bacs
#endif
