#pragma once
// OPC UA (UA-TCP / UA-SC binary, SecurityPolicy None, анонимный доступ).
// Сервисы: GetEndpoints, CreateSession, ActivateSession, CloseSession, Browse, Read, Write.
// Адресное пространство: Objects/BACS/Z<N>/<точка>, ns=2;s=BACS.Z<N>.<точка>.
#ifndef _WIN32
#include <chrono>
#include <cstring>
#include "Protocols.hpp"

namespace bacs {

namespace ua {

constexpr uint32_t BadUnsupported = 0x800B0000, BadNodeUnknown = 0x80340000, BadAttrInvalid = 0x80350000,
                   BadNotWritable = 0x803B0000, BadTypeMismatch = 0x80740000, BadOutOfRange = 0x803C0000,
                   BadNoComm = 0x80310000, BadDecoding = 0x80070000;

struct Rd {
    const uint8_t* p; std::size_t n, pos = 0; bool ok = true;
    Rd(const uint8_t* d, std::size_t len) : p(d), n(len) {}
    bool need(std::size_t k) { if (pos + k > n) ok = false; return ok; }
    uint8_t u8() { if (!need(1)) return 0; return p[pos++]; }
    uint16_t u16() { if (!need(2)) return 0; uint16_t v = p[pos] | (p[pos + 1] << 8); pos += 2; return v; }
    uint32_t u32() { if (!need(4)) return 0; uint32_t v; std::memcpy(&v, p + pos, 4); pos += 4; return v; }
    int32_t i32() { return (int32_t)u32(); }
    uint64_t u64() { if (!need(8)) return 0; uint64_t v; std::memcpy(&v, p + pos, 8); pos += 8; return v; }
    double f64() { uint64_t u = u64(); double d; std::memcpy(&d, &u, 8); return d; }
    std::string str() {
        const int32_t l = i32();
        if (l <= 0 || !need(l)) return {};
        std::string s((const char*)p + pos, l);
        pos += l;
        return s;
    }
    void skipBytes() { const int32_t l = i32(); if (l > 0 && need(l)) pos += l; }
};

struct NodeId { int ns = 0; bool isStr = false; uint32_t num = 0; std::string s; };

inline NodeId readNodeId(Rd& r) {
    NodeId id;
    const uint8_t e = r.u8() & 0x3F;
    switch (e) {
        case 0: id.num = r.u8(); break;
        case 1: id.ns = r.u8(); id.num = r.u16(); break;
        case 2: id.ns = r.u16(); id.num = r.u32(); break;
        case 3: id.ns = r.u16(); id.isStr = true; id.s = r.str(); break;
        default: r.ok = false;
    }
    return id;
}

struct Wr {
    std::vector<uint8_t> b;
    void u8(uint8_t v) { b.push_back(v); }
    void u16(uint16_t v) { b.push_back(v); b.push_back(v >> 8); }
    void u32(uint32_t v) { for (int i = 0; i < 4; ++i) b.push_back(v >> (8 * i)); }
    void i32(int32_t v) { u32((uint32_t)v); }
    void u64(uint64_t v) { for (int i = 0; i < 8; ++i) b.push_back(v >> (8 * i)); }
    void f64(double d) { uint64_t u; std::memcpy(&u, &d, 8); u64(u); }
    void str(const std::string& s) { i32((int32_t)s.size()); b.insert(b.end(), s.begin(), s.end()); }
    void nullStr() { i32(-1); }
    void nodeNum(int ns, uint32_t id) {
        if (ns == 0 && id < 256) { u8(0); u8(id); }
        else if (ns < 256 && id < 65536) { u8(1); u8(ns); u16(id); }
        else { u8(2); u16(ns); u32(id); }
    }
    void nodeStr(int ns, const std::string& s) { u8(3); u16(ns); str(s); }
    void qname(int ns, const std::string& s) { u16(ns); str(s); }
    void ltext(const std::string& s) { u8(0x02); str(s); }
};

inline uint64_t filetimeNow() {
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    return uint64_t(ns / 100) + 116444736000000000ULL;
}

} // namespace ua

class OpcUaServer {
public:
    ~OpcUaServer() {
        for (auto& c : clients_) ::close(c.fd);
        if (fd_ >= 0) ::close(fd_);
    }

    bool start(int port, const std::string& bindAddr) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        if (fd_ < 0) return false;
        int one = 1;
        ::setsockopt(fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(port);
        inet_pton(AF_INET, bindAddr.c_str(), &a.sin_addr);
        if (::bind(fd_, (sockaddr*)&a, sizeof a) < 0 || ::listen(fd_, 8) < 0) { ::close(fd_); fd_ = -1; return false; }
        ::fcntl(fd_, F_SETFL, O_NONBLOCK);
        port_ = port;
        bind_ = bindAddr;
        return true;
    }
    bool running() const { return fd_ >= 0; }
    int port() const { return port_; }
    const std::string& bindAddr() const { return bind_; }
    std::size_t clientCount() const { return clients_.size(); }
    unsigned long requests = 0, errors = 0;

    void service(BacsSystem& sys) {
        if (fd_ < 0) return;
        for (int c; (c = ::accept(fd_, nullptr, nullptr)) >= 0;) {
            ::fcntl(c, F_SETFL, O_NONBLOCK);
            if (clients_.size() >= 8) { ::close(c); continue; }
            clients_.push_back({c, {}, 0, 0, 0, {}});
        }
        for (std::size_t i = 0; i < clients_.size();) {
            Client& c = clients_[i];
            uint8_t tmp[4096];
            bool dead = false;
            for (;;) {
                const ssize_t n = ::recv(c.fd, tmp, sizeof tmp, 0);
                if (n > 0) c.buf.insert(c.buf.end(), tmp, tmp + n);
                else { dead = (n == 0); break; }
            }
            while (!dead && c.buf.size() >= 8) {
                uint32_t size;
                std::memcpy(&size, &c.buf[4], 4);
                if (size < 8 || size > 65536) { dead = true; break; }
                if (c.buf.size() < size) break;
                std::vector<uint8_t> msg(c.buf.begin(), c.buf.begin() + size);
                c.buf.erase(c.buf.begin(), c.buf.begin() + size);
                std::vector<uint8_t> out;
                if (!handleChunk(sys, c, msg, out)) { dead = true; break; }
                if (!out.empty()) ::send(c.fd, out.data(), out.size(), MSG_NOSIGNAL);
            }
            if (dead) { ::close(c.fd); clients_.erase(clients_.begin() + i); }
            else ++i;
        }
    }

private:
    struct Client { int fd; std::vector<uint8_t> buf; uint32_t seq, channel, token; std::string endpoint; };

    // ---- адресное пространство ----
    struct Node { enum K { None, Std, Objects, Folder, Zone, Point } k = None; int zi = 0, idx = 0; uint32_t stdId = 0; };

    Node resolve(const BacsSystem& s, const ua::NodeId& id) const {
        Node n;
        if (id.ns == 0 && !id.isStr) {
            if (id.num == 85) { n.k = Node::Objects; return n; }
            if (id.num == 2255 || id.num == 2254) { n.k = Node::Std; n.stdId = id.num; return n; }
            return n;
        }
        if (id.ns != 2 || !id.isStr) return n;
        const std::string& x = id.s;
        if (x == "BACS") { n.k = Node::Folder; return n; }
        if (x.rfind("BACS.Z", 0) != 0) return n;
        std::size_t dot = x.find('.', 6);
        const int zn = std::atoi(x.c_str() + 6);
        if (zn < 1 || zn > (int)s.zones.size()) return n;
        n.zi = zn - 1;
        if (dot == std::string::npos) { n.k = Node::Zone; return n; }
        const std::string key = x.substr(dot + 1);
        for (const auto& pd : kPoints)
            if (key == pd.key) { n.k = Node::Point; n.idx = pd.idx; return n; }
        n.k = Node::None;
        return n;
    }
    static std::string pointId(int zi, int idx) { return "BACS.Z" + std::to_string(zi + 1) + "." + kPoints[idx].key; }

    // ---- DataValue ----
    static void dvStatus(ua::Wr& w, uint32_t st) { w.u8(0x02); w.u32(st); }
    static void dvVariantDouble(ua::Wr& w, double v) { w.u8(0x01); w.u8(11); w.f64(v); }
    static void dvInt32(ua::Wr& w, int32_t v) { w.u8(0x01); w.u8(6); w.i32(v); }

    void readAttr(const BacsSystem& s, const Node& n, const ua::NodeId& id, uint32_t attr, ua::Wr& w) const {
        if (n.k == Node::None) { dvStatus(w, ua::BadNodeUnknown); return; }
        if (n.k == Node::Std) {
            if (attr != 13) { dvStatus(w, ua::BadAttrInvalid); return; }
            w.u8(0x01); w.u8(0x80 | 12);
            if (n.stdId == 2255) { w.i32(2); w.str("http://opcfoundation.org/UA/"); w.str("urn:bacs:climate"); }
            else { w.i32(1); w.str("urn:bacs:climate:server"); }
            return;
        }
        const bool isPoint = n.k == Node::Point;
        std::string bname, dname;
        if (n.k == Node::Objects) { bname = "Objects"; dname = "Objects"; }
        else if (n.k == Node::Folder) { bname = "BACS"; dname = "BACS"; }
        else if (n.k == Node::Zone) { bname = "Z" + std::to_string(n.zi + 1); dname = s.zones[n.zi].name; }
        else { bname = kPoints[n.idx].key; dname = std::string(kPoints[n.idx].name) + (kPoints[n.idx].unit[0] ? std::string(", ") + kPoints[n.idx].unit : ""); }
        switch (attr) {
            case 1: w.u8(0x01); w.u8(17); if (id.isStr) w.nodeStr(id.ns, id.s); else w.nodeNum(id.ns, id.num); return;
            case 2: dvInt32(w, isPoint ? 2 : 1); return;
            case 3: w.u8(0x01); w.u8(20); w.qname(n.k == Node::Objects ? 0 : 2, bname); return;
            case 4: w.u8(0x01); w.u8(21); w.ltext(dname); return;
            case 13: {
                if (!isPoint) { dvStatus(w, ua::BadAttrInvalid); return; }
                const auto v = readPoint(s, n.zi, n.idx);
                if (!v) { dvStatus(w, ua::BadNoComm); return; }
                dvVariantDouble(w, *v);
                return;
            }
            case 14: if (!isPoint) break; w.u8(0x01); w.u8(17); w.nodeNum(0, 11); return;
            case 15: if (!isPoint) break; dvInt32(w, -1); return;
            case 17: case 18: if (!isPoint) break; w.u8(0x01); w.u8(3); w.u8(kPoints[n.idx].writable ? 3 : 1); return;
            default: break;
        }
        dvStatus(w, ua::BadAttrInvalid);
    }

    // ---- Browse ----
    struct Ref { std::string sid; uint32_t stdNum; std::string bname, dname; uint32_t cls; };
    std::vector<Ref> children(const BacsSystem& s, const Node& n) const {
        std::vector<Ref> r;
        if (n.k == Node::Objects) r.push_back({"BACS", 0, "BACS", "BACS", 1});
        else if (n.k == Node::Folder)
            for (std::size_t i = 0; i < s.zones.size(); ++i)
                r.push_back({"BACS.Z" + std::to_string(i + 1), 0, "Z" + std::to_string(i + 1), s.zones[i].name, 1});
        else if (n.k == Node::Zone)
            for (const auto& pd : kPoints) r.push_back({pointId(n.zi, pd.idx), 0, pd.key, pd.name, 2});
        return r;
    }

    // ---- служебные кодеры ----
    static void respHeader(ua::Wr& w, uint32_t handle, uint32_t result) {
        w.u64(ua::filetimeNow()); w.u32(handle); w.u32(result);
        w.u8(0);        // ServiceDiagnostics
        w.i32(-1);      // StringTable
        w.u8(0); w.u8(0); w.u8(0);   // AdditionalHeader (null ExtensionObject)
    }
    static void appDescription(ua::Wr& w, const std::string& url) {
        w.str("urn:bacs:climate:server"); w.str("urn:bacs:climate"); w.ltext("BACS Climate Controller");
        w.u32(0); w.nullStr(); w.nullStr(); w.i32(1); w.str(url);
    }
    static void endpoints(ua::Wr& w, const std::string& url) {
        w.i32(1);
        w.str(url);
        appDescription(w, url);
        w.i32(-1);                       // ServerCertificate
        w.u32(1);                        // MessageSecurityMode None
        w.str("http://opcfoundation.org/UA/SecurityPolicy#None");
        w.i32(1);                        // UserIdentityTokens
        w.str("anonymous"); w.u32(0); w.nullStr(); w.nullStr(); w.nullStr();
        w.str("http://opcfoundation.org/UA-Profile/Transport/uatcp-uasc-uabinary");
        w.u8(0);                         // SecurityLevel
    }

    std::vector<uint8_t> frame(const char* type, const std::vector<uint8_t>& body) {
        std::vector<uint8_t> o{(uint8_t)type[0], (uint8_t)type[1], (uint8_t)type[2], 'F'};
        const uint32_t size = 8 + body.size();
        for (int i = 0; i < 4; ++i) o.push_back(size >> (8 * i));
        o.insert(o.end(), body.begin(), body.end());
        return o;
    }

    bool handleChunk(BacsSystem& sys, Client& c, const std::vector<uint8_t>& m, std::vector<uint8_t>& out) {
        const std::string type((const char*)m.data(), 3);
        ua::Rd r(m.data() + 8, m.size() - 8);
        ++requests;
        if (type == "HEL") {
            r.u32(); r.u32(); r.u32(); r.u32(); r.u32();
            c.endpoint = r.str();
            if (!r.ok) return false;
            ua::Wr w;
            w.u32(0); w.u32(65535); w.u32(65535); w.u32(0); w.u32(0);
            out = frame("ACK", w.b);
            return true;
        }
        if (type == "CLO") return false;
        if (type == "OPN") {
            r.u32(); r.str(); r.skipBytes(); r.skipBytes();
            r.u32(); const uint32_t reqId = r.u32();
            ua::readNodeId(r);   // OpenSecureChannelRequest
            ua::readNodeId(r); r.u64(); const uint32_t handle = r.u32(); r.u32(); r.str(); r.u32();   // RequestHeader
            { ua::readNodeId(r); const uint8_t enc = r.u8(); if (enc == 1 || enc == 2) r.skipBytes(); }
            if (!r.ok) return false;
            c.channel = ++channelCounter_;
            c.token = 1;
            ua::Wr w;
            w.u32(c.channel);
            w.str("http://opcfoundation.org/UA/SecurityPolicy#None"); w.i32(-1); w.i32(-1);
            w.u32(++c.seq); w.u32(reqId);
            w.nodeNum(0, 449);
            respHeader(w, handle, 0);
            w.u32(0);
            w.u32(c.channel); w.u32(c.token); w.u64(ua::filetimeNow()); w.u32(3600000);
            w.i32(-1);
            out = frame("OPN", w.b);
            return true;
        }
        if (type != "MSG") return false;
        r.u32(); r.u32();   // channel, token
        r.u32();            // seq
        const uint32_t reqId = r.u32();
        const ua::NodeId svc = ua::readNodeId(r);
        ua::readNodeId(r); r.u64(); const uint32_t handle = r.u32(); r.u32(); r.str(); r.u32();
        { ua::readNodeId(r); const uint8_t enc = r.u8(); if (enc == 1 || enc == 2) r.skipBytes(); }
        if (!r.ok) return false;

        ua::Wr b;
        switch (svc.num) {
            case 428: case 422: {   // GetEndpoints / FindServers (одинаковый ответ: список endpoint)
                const bool find = svc.num == 422;
                b.nodeNum(0, find ? 425 : 431);
                respHeader(b, handle, 0);
                if (find) { b.i32(1); appDescription(b, url(c)); }
                else endpoints(b, url(c));
                break;
            }
            case 461:   // CreateSession
                b.nodeNum(0, 464);
                respHeader(b, handle, 0);
                b.nodeNum(1, 1000); b.nodeNum(1, 1001);
                b.f64(60000.0);
                b.i32(32); for (int i = 0; i < 32; ++i) b.u8(uint8_t(i * 7 + 1));
                b.i32(-1);
                endpoints(b, url(c));
                b.i32(0);
                b.nullStr(); b.i32(-1);
                b.u32(0);
                break;
            case 467:   // ActivateSession
                b.nodeNum(0, 470);
                respHeader(b, handle, 0);
                b.i32(-1); b.i32(0); b.i32(-1);
                break;
            case 473:   // CloseSession
                b.nodeNum(0, 476);
                respHeader(b, handle, 0);
                break;
            case 631: {   // Read
                r.f64(); r.u32();
                const int32_t cnt = r.i32();
                if (!r.ok || cnt < 0 || cnt > 1000) return false;
                ua::Wr res;
                int done = 0;
                for (int i = 0; i < cnt; ++i) {
                    const ua::NodeId id = ua::readNodeId(r);
                    const uint32_t attr = r.u32();
                    r.str(); r.u16(); r.str();
                    if (!r.ok) return false;
                    readAttr(sys, resolve(sys, id), id, attr, res);
                    ++done;
                }
                b.nodeNum(0, 634);
                respHeader(b, handle, 0);
                b.i32(done);
                b.b.insert(b.b.end(), res.b.begin(), res.b.end());
                b.i32(-1);
                break;
            }
            case 673: {   // Write
                const int32_t cnt = r.i32();
                if (!r.ok || cnt < 0 || cnt > 1000) return false;
                std::vector<uint32_t> st;
                for (int i = 0; i < cnt; ++i) {
                    const ua::NodeId id = ua::readNodeId(r);
                    const uint32_t attr = r.u32();
                    r.str();
                    const uint8_t mask = r.u8();
                    double val = 0;
                    bool have = false, bad = false;
                    if (mask & 0x01) {
                        const uint8_t vt = r.u8();
                        if (vt & 0xC0) bad = true;
                        else switch (vt) {
                            case 10: { uint32_t u = r.u32(); float f; std::memcpy(&f, &u, 4); val = f; have = true; break; }
                            case 11: val = r.f64(); have = true; break;
                            case 6: val = r.i32(); have = true; break;
                            case 7: val = r.u32(); have = true; break;
                            case 4: val = (int16_t)r.u16(); have = true; break;
                            case 5: val = r.u16(); have = true; break;
                            case 3: val = r.u8(); have = true; break;
                            default: bad = true;
                        }
                    }
                    if (mask & 0x02) r.u32();
                    if (mask & 0x04) r.u64();
                    if (mask & 0x08) r.u64();
                    if (mask & 0x10) r.u16();
                    if (mask & 0x20) r.u16();
                    if (!r.ok || bad) return false;
                    const Node n = resolve(sys, id);
                    uint32_t s = 0;
                    if (n.k == Node::None) s = ua::BadNodeUnknown;
                    else if (attr != 13 || n.k != Node::Point || !kPoints[n.idx].writable) s = ua::BadNotWritable;
                    else if (!have) s = ua::BadTypeMismatch;
                    else if (!std::isfinite(val) || !writePoint(sys, n.zi, n.idx, toRaw(val, kPoints[n.idx].scale))) s = ua::BadOutOfRange;
                    st.push_back(s);
                }
                b.nodeNum(0, 676);
                respHeader(b, handle, 0);
                b.i32((int32_t)st.size());
                for (uint32_t s : st) b.u32(s);
                b.i32(-1);
                break;
            }
            case 527: {   // Browse
                ua::readNodeId(r); r.u64(); r.u32();   // View
                r.u32();                                // RequestedMaxReferencesPerNode
                const int32_t cnt = r.i32();
                if (!r.ok || cnt < 0 || cnt > 100) return false;
                ua::Wr res;
                for (int i = 0; i < cnt; ++i) {
                    const ua::NodeId id = ua::readNodeId(r);
                    const uint32_t dir = r.u32();
                    ua::readNodeId(r); r.u8(); r.u32(); r.u32();
                    if (!r.ok) return false;
                    const Node n = resolve(sys, id);
                    if (n.k == Node::None || n.k == Node::Std) { res.u32(ua::BadNodeUnknown); res.i32(-1); res.i32(0); continue; }
                    const auto kids = (dir == 0 || dir == 2) ? children(sys, n) : std::vector<Ref>{};
                    res.u32(0); res.i32(-1);
                    res.i32((int32_t)kids.size());
                    for (const auto& k : kids) {
                        res.nodeNum(0, 35);             // Organizes
                        res.u8(1);                      // IsForward
                        res.nodeStr(2, k.sid);          // ExpandedNodeId
                        res.qname(2, k.bname);
                        res.ltext(k.dname);
                        res.u32(k.cls);
                        res.nodeNum(0, k.cls == 2 ? 63 : 61);   // BaseDataVariableType / FolderType
                    }
                }
                b.nodeNum(0, 530);
                respHeader(b, handle, 0);
                b.i32(cnt);
                b.b.insert(b.b.end(), res.b.begin(), res.b.end());
                b.i32(-1);
                break;
            }
            default:
                ++errors;
                b.nodeNum(0, 397);   // ServiceFault
                respHeader(b, handle, ua::BadUnsupported);
        }
        ua::Wr w;
        w.u32(c.channel); w.u32(c.token); w.u32(++c.seq); w.u32(reqId);
        w.b.insert(w.b.end(), b.b.begin(), b.b.end());
        out = frame("MSG", w.b);
        return true;
    }

    std::string url(const Client& c) const {
        return c.endpoint.empty() ? "opc.tcp://" + bind_ + ":" + std::to_string(port_) : c.endpoint;
    }

    int fd_ = -1, port_ = 0;
    std::string bind_;
    uint32_t channelCounter_ = 0;
    std::vector<Client> clients_;
};

} // namespace bacs
#endif
