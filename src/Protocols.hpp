#pragma once
// Мультипротокольный слой: единая таблица точек + драйверы Modbus TCP (slave), MQTT (publisher).
// BACnet/IP и OPC UA — в BacnetIp.hpp и OpcUa.hpp.
#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <ctime>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "Bacs.hpp"

namespace bacs {

// Неблокирующий сокет на bindAddr:port (TCP — сразу listen). -1 при ошибке.
inline int openSocket(int type, int port, const std::string& bindAddr) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_port = htons(port);
    if (inet_pton(AF_INET, bindAddr.c_str(), &a.sin_addr) != 1) return -1;
    const int fd = ::socket(AF_INET, type, 0);
    if (fd < 0) return -1;
    int one = 1;
    ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (::bind(fd, (sockaddr*)&a, sizeof a) < 0 || (type == SOCK_STREAM && ::listen(fd, 16) < 0)) { ::close(fd); return -1; }
    ::fcntl(fd, F_SETFL, O_NONBLOCK);
    return fd;
}

constexpr time_t kIdleTimeoutSec = 60;   // молчащий TCP-клиент закрывается, чтобы не держать место

// ---------- единая таблица точек ----------
struct PointDef {
    int idx;
    const char* key;
    const char* name;
    const char* unit;
    double scale;     // raw = round(value * scale)
    bool writable;
};

inline const PointDef kPoints[] = {
    {0, "temp", "Температура", "°C", 10, false},
    {1, "rh", "Влажность", "%", 10, false},
    {2, "co2", "CO2", "ppm", 1, false},
    {3, "dp", "Перепад на фильтре", "Па", 1, false},
    {4, "sp_temp", "Уставка температуры", "°C", 10, true},
    {5, "sp_rh", "Уставка влажности", "%", 10, true},
    {6, "heat", "Нагреватель", "%", 1, false},
    {7, "cool", "Охладитель", "%", 1, false},
    {8, "humid", "Увлажнитель", "%", 1, false},
    {9, "fan", "Вентилятор", "%", 1, false},
    {10, "mode", "Режим (1=авто, 0=выкл)", "", 1, true},
    {11, "fallback", "Аварийный режим", "", 1, false},
    {12, "faults", "Маска неисправных датчиков (T,RH,CO2,dP)", "", 1, false},
};
constexpr int kPointCount = 13;
constexpr int kRegsPerZone = 16;
constexpr int kRegCrit = 200, kRegWarn = 201, kRegUnacked = 202;
constexpr int16_t kNoData = -32768;

inline std::optional<double> readPoint(const BacsSystem& s, int zi, int idx) {
    const Zone& z = s.zones[zi];
    switch (idx) {
        case 0: return z.tempS.reading();
        case 1: return z.rhS.reading();
        case 2: return z.co2S.reading();
        case 3: return z.dpS.reading();
        case 4: return z.spTemp;
        case 5: return z.spRh;
        case 6: return z.heater.output() * 100;
        case 7: return z.cooler.output() * 100;
        case 8: return z.humidifier.output() * 100;
        case 9: return z.fan.output() * 100;
        case 10: return z.mode == ZoneMode::Auto ? 1.0 : 0.0;
        case 11: return z.fallback ? 1.0 : 0.0;
        case 12: return (!z.tempOk ? 1 : 0) | (!z.rhOk ? 2 : 0) | (!z.co2Ok ? 4 : 0) | (!z.dpOk ? 8 : 0);
    }
    return std::nullopt;
}

inline int16_t toRaw(std::optional<double> v, double scale) {
    if (!v) return kNoData;
    double r = std::round(*v * scale);
    if (r > 32767) r = 32767;
    if (r < -32767) r = -32767;
    return static_cast<int16_t>(r);
}

inline bool writePoint(BacsSystem& s, int zi, int idx, int16_t raw) {
    Zone& z = s.zones[zi];
    if (idx == 4) {
        const double v = raw / 10.0;
        if (v < 15 || v > 28) return false;
        z.setTempSetpoint(v, s.time());
        return true;
    }
    if (idx == 5) {
        const double v = raw / 10.0;
        if (v < 20 || v > 60) return false;
        z.spRh = v;
        return true;
    }
    if (idx == 10) {
        if (raw != 0 && raw != 1) return false;
        z.mode = raw ? ZoneMode::Auto : ZoneMode::Off;
        if (raw) z.settleUntil = s.time() + 3600;
        return true;
    }
    return false;
}

// Регистр → (зона, точка). Глобальные регистры отдельно.
inline bool mapRegister(const BacsSystem& s, int addr, int& zi, int& idx) {
    zi = addr / kRegsPerZone;
    idx = addr % kRegsPerZone;
    return zi < (int)s.zones.size() && idx < kPointCount;
}

inline bool readRegister(const BacsSystem& s, int addr, int16_t& out) {
    if (addr == kRegCrit) { out = s.alarms.activeCount(Severity::Critical); return true; }
    if (addr == kRegWarn) { out = s.alarms.activeCount(Severity::Warning); return true; }
    if (addr == kRegUnacked) { out = s.alarms.unackedCount(); return true; }
    int zi, idx;
    if (!mapRegister(s, addr, zi, idx)) return false;
    out = toRaw(readPoint(s, zi, idx), kPoints[idx].scale);
    return true;
}

// ---------- Modbus TCP slave ----------
class ModbusTcpServer {
public:
    ~ModbusTcpServer() {
        for (auto& c : clients_) ::close(c.fd);
        if (fd_ >= 0) ::close(fd_);
    }

    bool start(int port, const std::string& bindAddr) {
        fd_ = openSocket(SOCK_STREAM, port, bindAddr);
        if (fd_ < 0) return false;
        port_ = port;
        bind_ = bindAddr;
        return true;
    }

    void service(BacsSystem& sys) {
        if (fd_ < 0) return;
        for (int c; (c = ::accept(fd_, nullptr, nullptr)) >= 0;) {
            ::fcntl(c, F_SETFL, O_NONBLOCK);
            if (clients_.size() >= 16) { ::close(c); continue; }
            clients_.push_back({c, {}, ::time(nullptr)});
        }
        for (std::size_t i = 0; i < clients_.size();) {
            Client& c = clients_[i];
            uint8_t tmp[512];
            bool dead = false;
            for (;;) {
                const ssize_t n = ::recv(c.fd, tmp, sizeof tmp, 0);
                if (n > 0) { c.buf.insert(c.buf.end(), tmp, tmp + n); c.lastSeen = ::time(nullptr); }
                else { dead = (n == 0); break; }
            }
            if (::time(nullptr) - c.lastSeen > kIdleTimeoutSec) dead = true;
            while (c.buf.size() >= 7) {
                const std::size_t len = (c.buf[4] << 8) | c.buf[5];
                if (len < 2 || len > 254) { dead = true; break; }
                if (c.buf.size() < 6 + len) break;
                std::vector<uint8_t> req(c.buf.begin(), c.buf.begin() + 6 + len);
                c.buf.erase(c.buf.begin(), c.buf.begin() + 6 + len);
                const auto resp = handle(sys, req);
                ::send(c.fd, resp.data(), resp.size(), MSG_NOSIGNAL);
            }
            if (dead) { ::close(c.fd); clients_.erase(clients_.begin() + i); }
            else ++i;
        }
    }

    bool running() const { return fd_ >= 0; }
    int port() const { return port_; }
    const std::string& bindAddr() const { return bind_; }
    std::size_t clientCount() const { return clients_.size(); }
    unsigned long requests = 0, errors = 0;

private:
    struct Client { int fd; std::vector<uint8_t> buf; time_t lastSeen; };

    std::vector<uint8_t> handle(BacsSystem& sys, const std::vector<uint8_t>& q) {
        ++requests;
        const uint8_t fc = q[7];
        auto reply = [&](std::vector<uint8_t> pdu) {
            std::vector<uint8_t> r(q.begin(), q.begin() + 4);
            const std::size_t l = pdu.size() + 1;
            r.push_back(l >> 8); r.push_back(l & 0xFF);
            r.push_back(q[6]);
            r.insert(r.end(), pdu.begin(), pdu.end());
            return r;
        };
        auto err = [&](uint8_t code) { ++errors; return reply({uint8_t(fc | 0x80), code}); };
        auto u16 = [&](std::size_t o) { return (q.size() > o + 1) ? (q[o] << 8) | q[o + 1] : -1; };

        if (fc == 3 || fc == 4) {
            const int addr = u16(8), qty = u16(10);
            if (addr < 0 || qty < 1 || qty > 125) return err(3);
            std::vector<uint8_t> pdu{fc, uint8_t(qty * 2)};
            for (int i = 0; i < qty; ++i) {
                int16_t v;
                if (!readRegister(sys, addr + i, v)) return err(2);
                pdu.push_back(uint16_t(v) >> 8); pdu.push_back(uint16_t(v) & 0xFF);
            }
            return reply(pdu);
        }
        if (fc == 6) {
            const int addr = u16(8), raw = u16(10);
            if (addr < 0 || raw < 0) return err(3);
            int zi, idx;
            if (!mapRegister(sys, addr, zi, idx) || !kPoints[idx].writable) return err(2);
            if (!writePoint(sys, zi, idx, int16_t(raw))) return err(3);
            return reply({fc, uint8_t(addr >> 8), uint8_t(addr), uint8_t(raw >> 8), uint8_t(raw)});
        }
        if (fc == 16) {
            const int addr = u16(8), qty = u16(10);
            if (addr < 0 || qty < 1 || qty > 100 || q.size() < 13 + std::size_t(qty) * 2) return err(3);
            for (int i = 0; i < qty; ++i) {   // сначала проверка всех, затем запись
                int zi, idx;
                if (!mapRegister(sys, addr + i, zi, idx) || !kPoints[idx].writable) return err(2);
            }
            for (int i = 0; i < qty; ++i) {
                int zi, idx;
                mapRegister(sys, addr + i, zi, idx);
                if (!writePoint(sys, zi, idx, int16_t(u16(13 + i * 2)))) return err(3);
            }
            return reply({fc, uint8_t(addr >> 8), uint8_t(addr), uint8_t(qty >> 8), uint8_t(qty)});
        }
        return err(1);
    }

    int fd_ = -1, port_ = 0;
    std::string bind_;
    std::vector<Client> clients_;
};

// ---------- MQTT 3.1.1 publisher (QoS 0) ----------
class MqttPublisher {
public:
    ~MqttPublisher() { closeSock(); }

    // Имя хоста разрешается один раз при запуске: DNS-запрос блокирующий. false — адрес не найден.
    bool configure(const std::string& hostPort) {
        const auto p = hostPort.rfind(':');
        host_ = p == std::string::npos ? hostPort : hostPort.substr(0, p);
        port_ = p == std::string::npos ? 1883 : std::atoi(hostPort.c_str() + p + 1);
        addrinfo hints{}, *res = nullptr;
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        if (host_.empty() || port_ <= 0 || ::getaddrinfo(host_.c_str(), nullptr, &hints, &res) != 0 || !res) return false;
        addr_ = *(sockaddr_in*)res->ai_addr;
        addr_.sin_port = htons(port_);
        ::freeaddrinfo(res);
        enabled_ = true;
        return true;
    }
    bool enabled() const { return enabled_; }
    bool connected() const { return state_ == Up; }
    const std::string& endpoint() const { return host_; }
    int port() const { return port_; }
    unsigned long published = 0;

    // Публикация всех точек раз в periodReal секунд реального времени.
    void service(const BacsSystem& sys, double nowReal, double periodReal = 5.0) {
        if (!enabled_) return;
        if (state_ != Up) { advanceConnect(nowReal); return; }
        if (nowReal - lastPub_ < periodReal) return;
        lastPub_ = nowReal;
        for (std::size_t zi = 0; zi < sys.zones.size(); ++zi)
            for (const auto& pd : kPoints) {
                const auto v = readPoint(sys, (int)zi, pd.idx);
                if (!v) continue;
                char val[32];
                std::snprintf(val, sizeof val, "%.2f", *v);
                if (!publish("bacs/z" + std::to_string(zi + 1) + "/" + pd.key, val)) return;
            }
        char v[16];
        std::snprintf(v, sizeof v, "%d", sys.alarms.activeCount(Severity::Critical));
        publish("bacs/alarms/critical", v);
        std::snprintf(v, sizeof v, "%d", sys.alarms.activeCount(Severity::Warning));
        publish("bacs/alarms/warning", v);
    }

private:
    static void putLen(std::vector<uint8_t>& o, std::size_t n) {
        do { uint8_t b = n % 128; n /= 128; if (n) b |= 0x80; o.push_back(b); } while (n);
    }
    static void putStr(std::vector<uint8_t>& o, const std::string& s) {
        o.push_back(s.size() >> 8); o.push_back(s.size() & 0xFF);
        o.insert(o.end(), s.begin(), s.end());
    }
    void closeSock() { if (fd_ >= 0) { ::close(fd_); fd_ = -1; } state_ = Down; }

    // Неблокирующее подключение, по шагу за вызов: главный цикл никогда не ждёт брокера.
    void advanceConnect(double now) {
        if (state_ == Down) {
            if (now - lastTry_ < 10.0) return;
            lastTry_ = now;
            fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
            if (fd_ < 0) return;
            ::fcntl(fd_, F_SETFL, O_NONBLOCK);
            if (::connect(fd_, (sockaddr*)&addr_, sizeof addr_) < 0 && errno != EINPROGRESS) { closeSock(); return; }
            state_ = Connecting;
            return;
        }
        if (now - lastTry_ > 5.0) { closeSock(); return; }   // брокер не ответил за 5 с — новая попытка позже
        if (state_ == Connecting) {
            pollfd p{fd_, POLLOUT, 0};
            if (::poll(&p, 1, 0) <= 0) return;
            int err = 0;
            socklen_t l = sizeof err;
            ::getsockopt(fd_, SOL_SOCKET, SO_ERROR, &err, &l);
            if (err || !sendConnect()) { closeSock(); return; }
            state_ = WaitAck;
            return;
        }
        uint8_t ack[4];
        const ssize_t n = ::recv(fd_, ack, 4, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        if (n == 4 && ack[0] == 0x20 && ack[3] == 0) state_ = Up;
        else closeSock();
    }

    bool sendConnect() {
        std::vector<uint8_t> body;
        putStr(body, "MQTT");
        body.push_back(4); body.push_back(0x02);   // v3.1.1, clean session
        body.push_back(0); body.push_back(60);     // keepalive 60 c
        putStr(body, "bacs-sim");
        std::vector<uint8_t> pkt{0x10};
        putLen(pkt, body.size());
        pkt.insert(pkt.end(), body.begin(), body.end());
        return ::send(fd_, pkt.data(), pkt.size(), MSG_NOSIGNAL) == (ssize_t)pkt.size();
    }

    bool publish(const std::string& topic, const std::string& payload) {
        std::vector<uint8_t> body;
        putStr(body, topic);
        body.insert(body.end(), payload.begin(), payload.end());
        std::vector<uint8_t> pkt{0x31};   // PUBLISH, retain
        putLen(pkt, body.size());
        pkt.insert(pkt.end(), body.begin(), body.end());
        // shortcut: неполная отправка (переполнен буфер сокета) = обрыв и переподключение; хватает при публикации раз в 5 с
        if (::send(fd_, pkt.data(), pkt.size(), MSG_NOSIGNAL) != (ssize_t)pkt.size()) { closeSock(); return false; }
        ++published;
        return true;
    }

    enum State { Down, Connecting, WaitAck, Up };
    std::string host_;
    sockaddr_in addr_{};
    int port_ = 1883, fd_ = -1;
    State state_ = Down;
    bool enabled_ = false;
    double lastTry_ = -100, lastPub_ = -100;
};

} // namespace bacs
#endif
