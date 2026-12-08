#!/usr/bin/env python3
"""Сетевые интерфейсы BACS: HTTP API (с защитой от чужих сайтов), Modbus TCP, BACnet/IP, OPC UA, MQTT.
Запуск: test_protocols.py <путь к bacs> <каталог web>"""
import json, random, socket, struct, subprocess, sys, tempfile, threading, time, urllib.error, urllib.request

BACS, WEB = sys.argv[1], sys.argv[2]
base = random.randint(20000, 55000)
HTTP, MB, BN, UA, MQ = base, base + 1, base + 2, base + 3, base + 4

# Поддельный MQTT-брокер: принимает CONNECT, собирает темы PUBLISH.
topics = []
broker = socket.socket(); broker.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
broker.bind(("127.0.0.1", MQ)); broker.listen(1); broker.settimeout(20)
def serve_broker():
    c, _ = broker.accept(); c.recv(256); c.send(bytes([0x20, 2, 0, 0])); c.settimeout(10)
    buf = b""
    try:
        while len(buf) < 2000: buf += c.recv(4096)
    except OSError: pass
    topics.extend(t.decode() for t in __import__("re").findall(rb"bacs/z\d/[a-z_]+", buf))
threading.Thread(target=serve_broker, daemon=True).start()

tmp = tempfile.TemporaryDirectory()
srv = subprocess.Popen([BACS, "--serve", "--port", str(HTTP), "--modbus", str(MB), "--bacnet", str(BN),
                        "--opcua", str(UA), "--mqtt", f"localhost:{MQ}", "--web", WEB],
                       cwd=tmp.name, stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
try:
    for _ in range(50):
        try: socket.create_connection(("127.0.0.1", HTTP), 0.2).close(); break
        except OSError: time.sleep(0.1)

    # ---- HTTP ----
    def http(path, body=None, headers=None):
        r = urllib.request.Request(f"http://127.0.0.1:{HTTP}{path}", data=body.encode() if body else None,
                                   headers=headers or {}, method="POST" if body else "GET")
        try:
            with urllib.request.urlopen(r, timeout=5) as resp: return resp.status, resp.read().decode()
        except urllib.error.HTTPError as e: return e.code, e.read().decode()
    cmd = lambda c: http("/api/cmd", c)[1]
    assert http("/api/state")[0] == 200
    assert http("/api/cmd", "sp 3 27", {"Origin": "http://evil.example"})[0] == 403, "CSRF не отклонён"
    assert http("/api/state", None, {"Host": "evil.example"})[0] == 403, "чужой Host не отклонён"
    assert http("/api/cmd", "sp 1 23", {"Origin": f"http://127.0.0.1:{HTTP}"})[0] == 200
    assert "не больше суток" in cmd("run 100000")
    # Медленный клиент держит цикл не дольше 0,5 с.
    slow = socket.create_connection(("127.0.0.1", HTTP)); slow.send(b"GET /api/state HTTP/1.1\r\n")
    t = time.time(); http("/api/state"); assert time.time() - t < 1.5, "медленный клиент держит сервер"
    slow.close()

    # Активная тревога видна даже после сотни других.
    cmd("speed 0"); cmd("fault 2 rh offline"); cmd("run 2")
    for _ in range(70): cmd("fault 1 temp offline"); cmd("run 1"); cmd("repair 1 temp"); cmd("run 1")
    alarms = json.loads(http("/api/state")[1])["alarms"]
    assert any(a["cleared"] is None and a["source"].startswith("Переговорная / Датчик влажности") for a in alarms), \
        "активная тревога пропала из списка"
    cmd("repair all"); cmd("sp 2 21.5")

    # ---- Modbus TCP ----
    mb = socket.create_connection(("127.0.0.1", MB), 2)
    def modbus(pdu):
        mb.send(struct.pack(">HHHB", 1, 0, len(pdu) + 1, 1) + pdu); return mb.recv(300)
    r = modbus(struct.pack(">BHH", 3, 0, 13)); assert r[7] == 3 and r[8] == 26
    assert struct.unpack(">h", r[9 + 8:11 + 8])[0] == 230           # уставка зоны 1 = 23.0
    modbus(struct.pack(">BHh", 6, 20, 235))                          # уставка зоны 2 = 23.5
    assert struct.unpack(">h", modbus(struct.pack(">BHH", 3, 20, 1))[9:11])[0] == 235
    assert modbus(struct.pack(">BHh", 6, 0, 1))[7:9] == bytes([0x86, 2]), "запись в R-точку не отклонена"

    # ---- BACnet/IP ----
    bn = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); bn.settimeout(2)
    def bacnet(apdu):
        bn.sendto(bytes([0x81, 0x0A]) + struct.pack(">H", 6 + len(apdu)) + bytes([1, 0]) + apdu, ("127.0.0.1", BN))
        return bn.recv(1500)
    assert bacnet(bytes([0x10, 0x08]))[6:8] == bytes([0x10, 0x00])  # I-Am
    oid = struct.pack(">I", (2 << 22) | 20)                         # AV20 — уставка зоны 2
    rp = bacnet(bytes([0, 5, 1, 12, 0x0C]) + oid + bytes([0x19, 85]))
    assert abs(struct.unpack(">f", rp[-5:-1])[0] - 23.5) < 1e-6
    wp = bacnet(bytes([0, 5, 2, 15, 0x0C]) + oid + bytes([0x19, 85, 0x3E, 0x44]) + struct.pack(">f", 40.0) + bytes([0x3F]))
    assert wp[6] == 0x50, "значение вне диапазона не отклонено"

    # ---- OPC UA ----
    ua = socket.create_connection(("127.0.0.1", UA), 2)
    u32 = lambda v: struct.pack("<I", v)
    ustr = lambda x: struct.pack("<i", len(x.encode())) + x.encode()
    nid = lambda s: bytes([3]) + struct.pack("<H", 2) + ustr(s)
    num = lambda i: bytes([1, 0]) + struct.pack("<H", i)
    hdr = bytes([0, 0]) + struct.pack("<Q", 0) + u32(1) + u32(0) + struct.pack("<i", -1) + u32(5000) + bytes([0, 0, 0])
    def chunk(kind, body):
        ua.send(kind + u32(8 + len(body)) + body)
        h = ua.recv(8); n = struct.unpack("<I", h[4:])[0]; b = b""
        while len(b) < n - 8: b += ua.recv(n - 8 - len(b))
        return h[:3], b
    assert chunk(b"HELF", u32(0) + u32(65535) * 2 + u32(0) * 2 + ustr("opc.tcp://127.0.0.1"))[0] == b"ACK"
    _, b = chunk(b"OPNF", u32(0) + ustr("http://opcfoundation.org/UA/SecurityPolicy#None") + struct.pack("<i", -1) * 2
                 + u32(1) * 2 + num(446) + hdr + u32(0) * 2 + u32(1) + struct.pack("<i", -1) + u32(600000))
    ch, seq = struct.unpack("<I", b[:4])[0], [10]
    def call(type_id, payload):
        seq[0] += 1
        return chunk(b"MSGF", u32(ch) + u32(1) + u32(seq[0]) * 2 + num(type_id) + hdr + payload)[1]
    call(461, b""); call(467, b"")
    def read(node):
        b = call(631, struct.pack("<d", 0) + u32(0) + struct.pack("<i", 1) + nid(node) + u32(13)
                 + struct.pack("<i", -1) + struct.pack("<Hi", 0, -1))
        p = 16 + 4 + 8 + 4 + 4 + 1 + 4 + 3 + 4                          # заголовки, длина массива
        return struct.unpack_from("<d", b, p + 2)[0] if b[p] == 1 else None
    def write(node, v):
        b = call(673, struct.pack("<i", 1) + nid(node) + u32(13) + struct.pack("<i", -1) + bytes([1, 11]) + struct.pack("<d", v))
        return struct.unpack_from("<I", b, 16 + 4 + 8 + 4 + 4 + 1 + 4 + 3 + 4)[0]
    assert abs(read("BACS.Z2.sp_temp") - 23.5) < 1e-9
    assert write("BACS.Z2.sp_temp", 22.0) == 0 and read("BACS.Z2.sp_temp") == 22.0
    assert write("BACS.Z2.temp", 1.0) == 0x803B0000, "запись в R-узел не отклонена"

    # ---- MQTT (адрес задан именем хоста) ----
    for _ in range(100):
        if topics: break
        time.sleep(0.1)
    assert "bacs/z1/temp" in topics, f"MQTT: нет публикаций ({topics[:3]})"
    print("protocols: ok")
finally:
    srv.terminate(); srv.wait(5)
