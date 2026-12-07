#pragma once
// BACnet/IP (Annex J, UDP): Who-Is/I-Am, ReadProperty, WriteProperty.
// Объекты: Device (экземпляр deviceInstance), Analog-Input (точки только для чтения),
// Analog-Value (записываемые точки). Instance = адрес точки в общей таблице (зона*16+индекс).
#ifndef _WIN32
#include <cstring>
#include "Protocols.hpp"

namespace bacs {

class BacnetIpServer {
public:
    ~BacnetIpServer() { if (fd_ >= 0) ::close(fd_); }

    bool start(int port, const std::string& bindAddr) {
        fd_ = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (fd_ < 0) return false;
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        inet_pton(AF_INET, bindAddr.c_str(), &a.sin_addr);
        if (::bind(fd_, (sockaddr*)&a, sizeof a) < 0) { ::close(fd_); fd_ = -1; return false; }
        ::fcntl(fd_, F_SETFL, O_NONBLOCK);
        port_ = port;
        bind_ = bindAddr;
        return true;
    }
    bool running() const { return fd_ >= 0; }
    int port() const { return port_; }
    const std::string& bindAddr() const { return bind_; }
    int deviceInstance = 1001;
    unsigned long requests = 0, errors = 0;

    void service(BacsSystem& sys) {
        if (fd_ < 0) return;
        for (;;) {
            uint8_t buf[1500];
            sockaddr_in from{};
            socklen_t fl = sizeof from;
            const ssize_t n = ::recvfrom(fd_, buf, sizeof buf, 0, (sockaddr*)&from, &fl);
            if (n < 0) break;
            std::vector<uint8_t> out;
            if (process(sys, buf, (std::size_t)n, out) && !out.empty())
                ::sendto(fd_, out.data(), out.size(), 0, (sockaddr*)&from, fl);
        }
    }

private:
    enum { AI = 0, AV = 2, DEVICE = 8 };
    struct Tag { bool ctx = false, open = false, close = false; int num = 0; std::size_t len = 0, data = 0; bool ok = false; };

    static Tag tagAt(const uint8_t* p, std::size_t n, std::size_t pos) {
        Tag t;
        if (pos >= n) return t;
        const uint8_t b = p[pos++];
        t.num = b >> 4;
        t.ctx = b & 0x08;
        std::size_t l = b & 0x07;
        if (t.ctx && l == 6) { t.open = true; t.data = pos; t.ok = true; return t; }
        if (t.ctx && l == 7) { t.close = true; t.data = pos; t.ok = true; return t; }
        if (l == 5) { if (pos >= n) return t; l = p[pos++]; }
        t.len = l;
        t.data = pos;
        t.ok = pos + l <= n;
        return t;
    }
    static uint32_t be(const uint8_t* p, std::size_t len) { uint32_t v = 0; for (std::size_t i = 0; i < len; ++i) v = (v << 8) | p[i]; return v; }

    static void appUnsigned(std::vector<uint8_t>& o, uint32_t v) {
        if (v < 256) { o.push_back(0x21); o.push_back(v); }
        else { o.push_back(0x22); o.push_back(v >> 8); o.push_back(v); }
    }
    static void appEnum(std::vector<uint8_t>& o, uint32_t v) { o.push_back(0x91); o.push_back(v); }
    static void appReal(std::vector<uint8_t>& o, float f) {
        uint32_t u; std::memcpy(&u, &f, 4);
        o.push_back(0x44);
        for (int i = 3; i >= 0; --i) o.push_back(u >> (8 * i));
    }
    static void appString(std::vector<uint8_t>& o, const std::string& s) {
        const std::size_t l = s.size() + 1;
        if (l < 5) o.push_back(0x70 | l); else { o.push_back(0x75); o.push_back(l); }
        o.push_back(0);
        o.insert(o.end(), s.begin(), s.end());
    }
    static void appOid(std::vector<uint8_t>& o, int type, uint32_t inst) {
        const uint32_t v = (uint32_t(type) << 22) | inst;
        o.push_back(0xC4);
        for (int i = 3; i >= 0; --i) o.push_back(v >> (8 * i));
    }
    static int unitsOf(const std::string& u) {
        if (u == "°C") return 62;
        if (u == "%") return 98;
        if (u == "ppm") return 96;
        if (u == "Па") return 53;
        return 95;
    }

    std::vector<uint8_t> wrap(const std::vector<uint8_t>& apdu, bool broadcast = false) {
        std::vector<uint8_t> o{0x81, uint8_t(broadcast ? 0x0B : 0x0A), 0, 0, 0x01, 0x00};
        o.insert(o.end(), apdu.begin(), apdu.end());
        o[2] = o.size() >> 8; o[3] = o.size() & 0xFF;
        return o;
    }
    std::vector<uint8_t> errorPdu(uint8_t invoke, uint8_t service, int cls, int code) {
        ++errors;
        std::vector<uint8_t> a{0x50, invoke, service};
        appEnum(a, cls); a.push_back(0x91); a.push_back(code);
        return wrap(a);
    }

    bool process(BacsSystem& sys, const uint8_t* p, std::size_t n, std::vector<uint8_t>& out) {
        if (n < 8 || p[0] != 0x81 || (p[1] != 0x0A && p[1] != 0x0B)) return false;
        std::size_t pos = 4;
        if (p[pos] != 0x01) return false;
        const uint8_t ctl = p[pos + 1];
        pos += 2;
        if (ctl & 0x80) return false;   // сетевые сообщения не поддерживаем
        if (ctl & 0x20) { if (pos + 3 > n) return false; pos += 3 + p[pos + 2]; }
        if (ctl & 0x08) { if (pos + 3 > n) return false; pos += 3 + p[pos + 2]; }
        if (ctl & 0x20) ++pos;           // hop count
        if (pos >= n) return false;
        ++requests;
        const uint8_t type = p[pos] >> 4;

        if (type == 1 && pos + 1 < n && p[pos + 1] == 0x08) {   // Who-Is
            long lo = 0, hi = 4194303;
            std::size_t q = pos + 2;
            Tag t = tagAt(p, n, q);
            if (t.ok && t.ctx && t.num == 0) { lo = be(p + t.data, t.len); q = t.data + t.len; t = tagAt(p, n, q);
                if (t.ok && t.ctx && t.num == 1) hi = be(p + t.data, t.len); }
            if (deviceInstance < lo || deviceInstance > hi) return false;
            std::vector<uint8_t> a{0x10, 0x00};
            appOid(a, DEVICE, deviceInstance);
            a.push_back(0x22); a.push_back(0x05); a.push_back(0xC4);
            a.push_back(0x91); a.push_back(0x03);
            a.push_back(0x22); a.push_back(0x03); a.push_back(0xE7);
            out = wrap(a);
            return true;
        }
        if (type != 0) return false;
        if (pos + 3 >= n) return false;
        if (p[pos] & 0x08) { ++errors; return false; }   // сегментация не поддерживается
        const uint8_t invoke = p[pos + 2], service = p[pos + 3];
        const std::size_t body = pos + 4;
        if (service != 12 && service != 15) {
            ++errors;
            out = wrap({0x60, invoke, 0x09});   // Reject: unrecognized-service
            return true;
        }
        // object id, property id, [array index]
        Tag t = tagAt(p, n, body);
        if (!t.ok || !t.ctx || t.num != 0 || t.len != 4) { out = wrap({0x60, invoke, 0x05}); return true; }
        const uint32_t oid = be(p + t.data, 4);
        const int otype = oid >> 22;
        const uint32_t inst = oid & 0x3FFFFF;
        std::size_t q = t.data + t.len;
        t = tagAt(p, n, q);
        if (!t.ok || !t.ctx || t.num != 1) { out = wrap({0x60, invoke, 0x05}); return true; }
        const int prop = be(p + t.data, t.len);
        q = t.data + t.len;

        int zi = 0, idx = 0;
        bool isDev = false;
        if (otype == DEVICE && (int)inst == deviceInstance) isDev = true;
        else if ((otype == AI || otype == AV) && mapRegister(sys, (int)inst, zi, idx) &&
                 (kPoints[idx].writable == (otype == AV))) {}
        else { out = errorPdu(invoke, service, 1, 31); return true; }   // object / unknown-object

        if (service == 12) {   // ReadProperty
            std::vector<uint8_t> v;
            if (!propertyValue(sys, isDev, otype, inst, zi, idx, prop, v)) { out = errorPdu(invoke, service, 2, 32); return true; }
            std::vector<uint8_t> a{0x30, invoke, 12, 0x0C};
            for (int i = 3; i >= 0; --i) a.push_back(oid >> (8 * i));
            a.push_back(0x19); a.push_back(prop);
            a.push_back(0x3E);
            a.insert(a.end(), v.begin(), v.end());
            a.push_back(0x3F);
            out = wrap(a);
            return true;
        }
        // WriteProperty
        t = tagAt(p, n, q);
        if (t.ok && t.ctx && t.num == 2) { q = t.data + t.len; t = tagAt(p, n, q); }   // array index
        if (!t.ok || !t.open || t.num != 3) { out = wrap({0x60, invoke, 0x05}); return true; }
        const Tag v = tagAt(p, n, t.data);
        if (!v.ok || v.ctx) { out = wrap({0x60, invoke, 0x05}); return true; }
        if (isDev || prop != 85 || !kPoints[idx].writable) { out = errorPdu(invoke, service, 2, 40); return true; }  // write-access-denied
        double val;
        if (v.num == 4 && v.len == 4) { uint32_t u = be(p + v.data, 4); float f; std::memcpy(&f, &u, 4); val = f; }
        else if (v.num == 5 && v.len == 8) { uint64_t u = 0; for (int i = 0; i < 8; ++i) u = (u << 8) | p[v.data + i]; std::memcpy(&val, &u, 8); }
        else if (v.num == 2) val = be(p + v.data, v.len);
        else { out = errorPdu(invoke, service, 2, 9); return true; }    // invalid-data-type
        if (!std::isfinite(val) || !writePoint(sys, zi, idx, toRaw(val, kPoints[idx].scale))) {
            out = errorPdu(invoke, service, 2, 37);                       // value-out-of-range
            return true;
        }
        out = wrap({0x20, invoke, 15});   // SimpleACK
        return true;
    }

    bool propertyValue(const BacsSystem& sys, bool isDev, int otype, uint32_t inst, int zi, int idx, int prop,
                       std::vector<uint8_t>& v) {
        std::string name, desc;
        if (isDev) { name = "BACS"; desc = "Контроллер климата здания"; }
        else {
            name = "Z" + std::to_string(zi + 1) + "_" + kPoints[idx].key;
            desc = sys.zones[zi].name + ": " + kPoints[idx].name;
        }
        switch (prop) {
            case 75: appOid(v, otype, inst); return true;
            case 77: appString(v, name); return true;
            case 79: appEnum(v, otype); return true;
            case 28: appString(v, desc); return true;
            default: break;
        }
        if (isDev) return false;
        switch (prop) {
            case 85: {
                const auto x = readPoint(sys, zi, idx);
                appReal(v, x ? float(*x) : std::nanf(""));
                return true;
            }
            case 117: appEnum(v, unitsOf(kPoints[idx].unit)); return true;
            case 36: { const auto x = readPoint(sys, zi, idx); v = {0x82, 0x04, uint8_t(x ? 0x00 : 0x40)}; return true; }  // бит fault при отсутствии данных
            case 81: v.push_back(0x10); return true;   // out-of-service = FALSE
            default: return false;
        }
    }

    int fd_ = -1, port_ = 0;
    std::string bind_;
};

} // namespace bacs
#endif
