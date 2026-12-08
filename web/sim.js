// BACS — браузерная модель (демо-режим без сервера, например на GitHub Pages).
// Порт логики из src/*.hpp: датчики, исполнители, ПИД, физика зон, FDD, тревоги, команды.
// Отдаёт те же структуры, что и HTTP API сервера (/api/state, /api/trend, /api/points, /api/cmd).
// shortcut: ручная копия src/Zone.hpp, FaultDetector.hpp, Alarm.hpp — правки вносить в оба места;
// если копии начнут расходиться, собрать C++-ядро в WebAssembly (Emscripten) и удалить этот файл.
(function () {
  'use strict';
  const DT = 10;
  const clamp = (v, a, b) => Math.min(b, Math.max(a, v));
  let spare = null;
  function randn() {
    if (spare !== null) { const s = spare; spare = null; return s; }
    let u = 0, v = 0;
    while (u === 0) u = Math.random();
    v = Math.random();
    const r = Math.sqrt(-2 * Math.log(u));
    spare = r * Math.sin(2 * Math.PI * v);
    return r * Math.cos(2 * Math.PI * v);
  }
  const pad2 = n => String(n).padStart(2, '0');
  function formatTime(t) {
    let s = Math.floor(t) + 8 * 3600;
    const day = Math.floor(s / 86400) + 1; s %= 86400;
    return `Д${day} ${pad2(Math.floor(s / 3600))}:${pad2(Math.floor(s / 60) % 60)}:${pad2(s % 60)}`;
  }
  const SENSOR_FAULT = { none: 'исправен', offline: 'обрыв связи', stuck: 'залипание', spikes: 'выбросы', short: 'КЗ цепи' };
  const ACT_FAULT = { none: 'исправен', fail: 'отказ', stuckon: 'залип во вкл.' };

  class Sensor {
    constructor(name, min, max, noise, maxStep, hist = 60) {
      Object.assign(this, { name, min, max, noise, maxStep, hist });
      this.fault = 'none'; this.reading = null; this.history = []; this.stuckValue = 0;
    }
    sample(v) {
      let r;
      switch (this.fault) {
        case 'offline': r = null; break;
        case 'stuck': r = this.stuckValue; break;
        case 'spikes': r = v + randn() * this.noise;
          if (Math.random() < 0.25) r += (Math.random() < 0.5 ? -1 : 1) * this.maxStep * (3 + 5 * Math.random()); break;
        case 'short': r = this.max + (this.max - this.min) * 0.5; break;
        default: r = v + randn() * this.noise;
      }
      this.reading = r;
      this.history.push(r);
      if (this.history.length > this.hist) this.history.shift();
    }
    inject(f) { if (f === 'stuck') this.stuckValue = this.reading ?? (this.min + this.max) / 2; this.fault = f; }
    repair() { this.fault = 'none'; }
    inRange(v) { return v >= this.min && v <= this.max; }
    isStuck() {
      if (this.history.length < this.hist || this.history.some(h => h === null)) return false;
      return Math.max(...this.history) - Math.min(...this.history) < 1e-9;
    }
    jumpCount() {
      let n = 0;
      for (let i = 1; i < this.history.length; i++) {
        const a = this.history[i], b = this.history[i - 1];
        if (a !== null && b !== null && Math.abs(a - b) > this.maxStep) n++;
      }
      return n;
    }
  }

  class Actuator {
    constructor(name) { this.name = name; this.cmd = 0; this.fault = 'none'; this.runtime = 0; }
    command(c) { this.cmd = clamp(c, 0, 1); }
    output() { return this.fault === 'fail' ? 0 : this.fault === 'stuckon' ? 1 : this.cmd; }
    feedback() { return this.output(); }
    tick(dt) { if (this.output() > 0.01) this.runtime += dt; }
  }

  class Pid {
    constructor(kp, ki, kd, lo, hi) { Object.assign(this, { kp, ki, kd, lo, hi }); this.reset(); }
    reset() { this.i = 0; this.prev = null; }
    update(sp, pv, dt) {
      const e = sp - pv;
      const d = this.prev === null ? 0 : -(pv - this.prev) / dt;
      this.prev = pv;
      const ic = this.i + this.ki * e * dt;
      let u = this.kp * e + ic + this.kd * d;
      if (u > this.hi) { u = this.hi; if (e < 0) this.i = ic; }
      else if (u < this.lo) { u = this.lo; if (e > 0) this.i = ic; }
      else this.i = ic;
      return u;
    }
  }

  class Zone {
    constructor(name, p, spT, spH) {
      Object.assign(this, { name, p, spTemp: spT, spRh: spH });
      this.mode = 'auto'; this.co2Low = 600; this.co2High = 1000;
      this.T = spT - 2; this.RH = 35; this.CO2 = 450;
      this.filterClog = 0.1; this.filterClogRate = 2e-7; this.occupants = 0;
      this.tempS = new Sensor('Датчик температуры', -40, 80, 0.05, 0.5);
      this.rhS = new Sensor('Датчик влажности', 0, 100, 0.4, 3.0);
      this.co2S = new Sensor('Датчик CO2', 300, 5000, 8.0, 80.0);
      this.dpS = new Sensor('Датчик перепада на фильтре', -50, 1000, 2.0, 120.0);
      this.heater = new Actuator('Нагреватель'); this.cooler = new Actuator('Охладитель');
      this.humidifier = new Actuator('Увлажнитель'); this.fan = new Actuator('Вентилятор');
      this.tempPid = new Pid(0.4, 0.4 / 900, 0, -1, 1);
      this.rhPid = new Pid(0.08, 0.08 / 600, 0, 0, 1);
      this.tempOk = this.rhOk = this.co2Ok = this.dpOk = true;
      this.fallback = false; this.settleUntil = 5400;
    }
    airflowFrac() { return this.fan.output() * (1 - 0.6 * this.filterClog); }
    filterDp() { const f = this.fan.output(); return f * f * (80 + 420 * this.filterClog); }
    simulate(dt, tOut) {
      const p = this.p, af = this.airflowFrac();
      const q = p.ua * (tOut - this.T) + af * p.vent * (tOut - this.T) + this.heater.output() * p.heat -
        this.cooler.output() * p.cool + p.internal + this.occupants * 0.1;
      this.T += q / p.C * dt;
      const ach = af * p.airflow / p.V;
      this.CO2 += (this.occupants * 5.2e-6 * 1e6 / p.V - ach * (this.CO2 - 420)) * dt;
      this.RH += (ach * 0.5 * (20 - this.RH) + this.humidifier.output() * p.humid + this.occupants * 0.0004 -
        this.cooler.output() * 0.003 + 0.0001 * (30 - this.RH)) * dt;
      this.RH = clamp(this.RH, 5, 95);
      this.filterClog = Math.min(1, this.filterClog + this.filterClogRate * this.fan.output() * dt);
      [this.heater, this.cooler, this.humidifier, this.fan].forEach(a => a.tick(dt));
    }
    measure() {
      this.tempS.sample(this.T); this.rhS.sample(this.RH); this.co2S.sample(this.CO2); this.dpS.sample(this.filterDp());
    }
    control(dt, tOut) {
      if (this.mode === 'off') {
        [this.heater, this.cooler, this.humidifier, this.fan].forEach(a => a.command(0));
        this.tempPid.reset(); this.rhPid.reset(); this.fallback = false; return;
      }
      const tr = this.tempS.reading;
      if (this.tempOk && tr !== null) {
        if (this.fallback) this.tempPid.reset();
        this.fallback = false;
        const u = this.tempPid.update(this.spTemp, tr, dt);
        this.heater.command(u > 0 ? u : 0); this.cooler.command(u < 0 ? -u : 0);
      } else {
        this.fallback = true;
        this.heater.command(tOut < 12 ? this.p.fbHeat : 0); this.cooler.command(this.p.fbCool);
      }
      const hr = this.rhS.reading;
      if (this.rhOk && hr !== null) this.humidifier.command(this.rhPid.update(this.spRh, hr, dt));
      else { this.humidifier.command(0); this.rhPid.reset(); }
      const cr = this.co2S.reading;
      if (this.co2Ok && cr !== null) this.fan.command(clamp(0.2 + 0.8 * (cr - this.co2Low) / (this.co2High - this.co2Low), 0.2, 1));
      else this.fan.command(0.7);
    }
    setTempSetpoint(sp, now) { this.spTemp = sp; this.settleUntil = now + 3600; }
  }

  class Alarms {
    constructor() { this.history = []; this.active = new Map(); this.nextId = 1; this.now = 0; }
    raise(source, code, sev, msg) {
      const key = source + '|' + code, a = this.active.get(key);
      if (a) {
        if (a.sev !== sev) { const up = sev > a.sev; a.sev = sev; a.msg = msg; if (up) a.acked = false; }
        return;
      }
      const n = { id: this.nextId++, source, code, msg, sev, raisedAt: this.now, clearedAt: null, acked: false };
      this.history.push(n); this.active.set(key, n);
    }
    clear(source, code) {
      const key = source + '|' + code, a = this.active.get(key);
      if (!a) return;
      a.clearedAt = this.now; this.active.delete(key);
    }
    set(cond, source, code, sev, msg) { cond ? this.raise(source, code, sev, msg) : this.clear(source, code); }
    ack(id) { const a = this.history.find(x => x.id === id && !x.acked); if (!a) return false; a.acked = true; return true; }
    ackAll() { let n = 0; this.active.forEach(a => { if (!a.acked) { a.acked = true; n++; } }); return n; }
    count(sev) { let n = 0; this.active.forEach(a => { if (a.sev === sev) n++; }); return n; }
    unacked() { let n = 0; this.active.forEach(a => { if (!a.acked) n++; }); return n; }
  }

  const f1 = v => v.toFixed(1), f0 = v => v.toFixed(0);
  const sgn = v => (v >= 0 ? '+' : '') + v.toFixed(1);

  class Detector {
    constructor() { this.timers = new Map(); }
    held(key, cond, dt, delay) {
      const e = cond ? (this.timers.get(key) || 0) + dt : 0;
      this.timers.set(key, e);
      return cond && e >= delay;
    }
    checkSensor(s, zone, am, dt) {
      const src = zone + ' / ' + s.name, r = s.reading;
      const offline = r === null, range = r !== null && !s.inRange(r), stuck = s.isStuck(), noisy = s.jumpCount() >= 4;
      am.set(this.held(src + 'off', offline, dt, 30), src, 'SENSOR_OFFLINE', 2, 'Нет данных (обрыв связи)');
      am.set(this.held(src + 'rng', range, dt, 20), src, 'SENSOR_RANGE', 2, 'Показание вне физического диапазона (КЗ/обрыв цепи)');
      am.set(stuck, src, 'SENSOR_STUCK', 1, 'Показание не меняется 10 мин (залипание)');
      am.set(noisy, src, 'SENSOR_NOISY', 1, 'Недостоверные скачки показаний');
      return !(offline || range || stuck || noisy);
    }
    checkActuator(a, zone, am, dt) {
      const src = zone + ' / ' + a.name;
      am.set(this.held(src + 'nofb', a.cmd > 0.1 && a.feedback() < 0.01, dt, 60), src, 'NO_FEEDBACK', 2,
        'Есть команда, нет обратной связи — отказ устройства');
      am.set(this.held(src + 'unc', a.cmd < 0.01 && a.feedback() > 0.1, dt, 60), src, 'UNCOMMANDED_RUN', 2,
        'Работает без команды — залипание пускателя/клапана');
    }
    evaluate(z, am, t, dt) {
      const zn = z.name;
      z.tempOk = this.checkSensor(z.tempS, zn, am, dt);
      z.rhOk = this.checkSensor(z.rhS, zn, am, dt);
      z.co2Ok = this.checkSensor(z.co2S, zn, am, dt);
      z.dpOk = this.checkSensor(z.dpS, zn, am, dt);
      [z.heater, z.cooler, z.humidifier, z.fan].forEach(a => this.checkActuator(a, zn, am, dt));
      am.set(this.held(zn + 'heatcool', z.heater.feedback() > 0.05 && z.cooler.feedback() > 0.05 && !z.fallback, dt, 120),
        zn + ' / Регулирование', 'HEAT_COOL_CONFLICT', 1, 'Одновременная работа нагрева и охлаждения (перерасход энергии)');
      am.set(z.fallback && z.mode === 'auto', zn + ' / Регулирование', 'FALLBACK_MODE', 1,
        'Аварийный режим: регулирование T по фиксированной мощности');
      if (z.mode === 'off') {
        [['Температура', 'TEMP_DEVIATION'], ['Влажность', 'HUMIDITY_RANGE'], ['Качество воздуха', 'CO2_HIGH'],
         ['Нагреватель', 'LOW_CAPACITY'], ['Охладитель', 'LOW_CAPACITY']].forEach(([s, c]) => am.clear(zn + ' / ' + s, c));
        return;
      }
      const settled = t >= z.settleUntil, tr = z.tempS.reading;
      if (z.tempOk && tr !== null) {
        const dev = tr - z.spTemp;
        const crit = this.held(zn + 'tdev4', Math.abs(dev) > 4, dt, 600) && settled;
        const warn = this.held(zn + 'tdev2', Math.abs(dev) > 2, dt, 1200) && settled;
        const msg = `Температура ${f1(tr)} °C, уставка ${f1(z.spTemp)} °C (откл. ${sgn(dev)})`;
        if (crit) am.raise(zn + ' / Температура', 'TEMP_DEVIATION', 2, msg);
        else am.set(warn, zn + ' / Температура', 'TEMP_DEVIATION', 1, msg);
        am.set(this.held(zn + 'hcap', z.heater.cmd > 0.98 && dev < -1, dt, 1800), zn + ' / Нагреватель', 'LOW_CAPACITY', 1,
          'Нагрев 100% более 30 мин, температура ниже уставки');
        am.set(this.held(zn + 'ccap', z.cooler.cmd > 0.98 && dev > 1, dt, 1800), zn + ' / Охладитель', 'LOW_CAPACITY', 1,
          'Охлаждение 100% более 30 мин, температура выше уставки');
      } else am.clear(zn + ' / Температура', 'TEMP_DEVIATION');
      const hr = z.rhS.reading;
      if (z.rhOk && hr !== null)
        am.set(this.held(zn + 'rh', hr < 25 || hr > 65, dt, 900), zn + ' / Влажность', 'HUMIDITY_RANGE', 1,
          `Влажность ${f0(hr)}% вне диапазона 25..65%`);
      else am.clear(zn + ' / Влажность', 'HUMIDITY_RANGE');
      const cr = z.co2S.reading;
      if (z.co2Ok && cr !== null) {
        const crit = this.held(zn + 'co2c', cr > 2000, dt, 300), warn = this.held(zn + 'co2w', cr > 1200, dt, 600);
        const msg = `CO2 ${f0(cr)} ppm — недостаточная вентиляция`;
        if (crit) am.raise(zn + ' / Качество воздуха', 'CO2_HIGH', 2, msg);
        else am.set(warn, zn + ' / Качество воздуха', 'CO2_HIGH', 1, msg);
      } else am.clear(zn + ' / Качество воздуха', 'CO2_HIGH');
      const dp = z.dpS.reading, f = z.fan.feedback();
      if (z.dpOk && dp !== null && f > 0.15) {
        const norm = dp / (f * f);
        const msg = `Перепад на фильтре ${f0(norm)} Па (приведённый) — требуется замена`;
        const crit = this.held(zn + 'fltc', norm > 420, dt, 300), warn = this.held(zn + 'fltw', norm > 300, dt, 300);
        if (crit) am.raise(zn + ' / Фильтр', 'FILTER_CLOGGED', 2, msg);
        else am.set(warn, zn + ' / Фильтр', 'FILTER_CLOGGED', 1, msg);
      }
    }
  }

  const POINTS = [
    ['temp', 'Температура', '°C', 10, false], ['rh', 'Влажность', '%', 10, false], ['co2', 'CO2', 'ppm', 1, false],
    ['dp', 'Перепад на фильтре', 'Па', 1, false], ['sp_temp', 'Уставка температуры', '°C', 10, true],
    ['sp_rh', 'Уставка влажности', '%', 10, true], ['heat', 'Нагреватель', '%', 1, false], ['cool', 'Охладитель', '%', 1, false],
    ['humid', 'Увлажнитель', '%', 1, false], ['fan', 'Вентилятор', '%', 1, false], ['mode', 'Режим (1=авто, 0=выкл)', '', 1, true],
    ['fallback', 'Аварийный режим', '', 1, false], ['faults', 'Маска неисправных датчиков (T,RH,CO2,dP)', '', 1, false],
  ];

  const HELP = `Команды:
  status | s                 — состояние зон
  run <мин>                  — моделировать N минут (по умолчанию 10)
  alarms | a                 — активные тревоги
  history                    — журнал тревог
  equip                      — наработка и неисправности оборудования
  ack <id> | ack all         — квитировать тревогу
  sp <зона> <°C>             — уставка температуры
  rh <зона> <%>              — уставка влажности
  co2 <зона> <мин> <макс>    — пороги вентиляции по CO2, ppm
  mode <зона> auto|off       — режим зоны
  outdoor <°C>               — наружная температура (базовая)
  speed <0..3600>            — скорость модели
  fault <зона> <устр> <тип>  — внедрить неисправность
      датчики: temp rh co2 dp       типы: offline stuck spikes short
      устройства: heater cooler humid fan    типы: fail stuckon
      фильтр: filter <0..100>
  repair <зона> <устр> | repair all
Зона задаётся номером (1..N).
`;

  class Sim {
    constructor() {
      this.t = 0; this.speed = 60; this.outdoorBase = -6;
      this.alarms = new Alarms(); this.det = new Detector();
      const P = (C, ua, heat, cool, vent, V, airflow, internal, humid, fbHeat, fbCool, maxOcc) =>
        ({ C, ua, heat, cool, vent, V, airflow, internal, humid, fbHeat, fbCool, maxOcc });
      this.zones = [
        new Zone('Офис 101', P(4000, 0.15, 10, 5, 0.30, 150, 0.5, 0.3, 0.03, 0.6, 0, 10), 22, 40),
        new Zone('Переговорная', P(2500, 0.08, 6, 4, 0.20, 80, 0.3, 0.1, 0.03, 0.5, 0, 12), 21.5, 40),
        new Zone('Серверная', P(3000, 0.05, 1, 15, 0.05, 60, 0.1, 8, 0.02, 0, 0.7, 0), 22, 45),
      ];
      this.zones[2].co2Low = 800; this.zones[2].co2High = 1200;
      this.trendT = []; this.trend = this.zones.map(() => []); this.lastTrend = -1e9;
      this.acc = 0; this.last = performance.now();
      setInterval(() => this.tick(), 100);
    }
    hour() { return ((this.t / 3600 + 8) % 24 + 24) % 24; }
    outdoor() { return this.outdoorBase + 3 * Math.sin((this.hour() - 9) / 24 * 2 * Math.PI); }
    occupancy() {
      const h = this.hour(), work = h >= 9 && h < 18, lunch = h >= 13 && h < 14;
      this.zones[0].occupants = work ? (lunch ? 4 : this.zones[0].p.maxOcc) : 0;
      const meet = (h >= 10 && h < 11.5) || (h >= 14 && h < 15.5) || (h >= 16.5 && h < 17.5);
      this.zones[1].occupants = meet ? this.zones[1].p.maxOcc : 0;
      this.zones[2].occupants = 0;
    }
    step() {
      const tOut = this.outdoor();
      this.alarms.now = this.t;
      this.occupancy();
      for (const z of this.zones) { z.measure(); this.det.evaluate(z, this.alarms, this.t, DT); z.control(DT, tOut); z.simulate(DT, tOut); }
      this.t += DT;
      if (this.t - this.lastTrend >= 60 - 1e-9) {
        this.lastTrend = this.t;
        this.trendT.push(this.t); if (this.trendT.length > 360) this.trendT.shift();
        this.zones.forEach((z, i) => { this.trend[i].push([z.T, z.spTemp, z.RH, z.CO2]); if (this.trend[i].length > 360) this.trend[i].shift(); });
      }
    }
    tick() {
      const now = performance.now();
      this.acc += (now - this.last) / 1000 * this.speed; this.last = now;
      let g = 0;
      while (this.acc >= DT && g++ < 400) { this.step(); this.acc -= DT; }
      if (this.acc > 10 * DT) this.acc = 0;
    }
    run(sec) { const end = this.t + sec; while (this.t < end - 1e-9) this.step(); }

    // ---------- API ----------
    state() {
      const r1 = v => v === null ? null : Math.round(v * 10) / 10, r0 = v => v === null ? null : Math.round(v);
      // Активные тревоги отдаются всегда, завершённые — сколько влезет до 120 строк.
      const newest = this.alarms.history.slice().reverse();
      const active = newest.filter(a => a.clearedAt === null);
      const hist = active.concat(newest.filter(a => a.clearedAt !== null).slice(0, Math.max(0, 120 - active.length)));
      const off = { state: 'off', endpoint: 'недоступно в браузерной демо-версии', detail: 'запустите ./build/bacs --serve' };
      return {
        time: formatTime(this.t), tsec: Math.floor(this.t), outdoor: r1(this.outdoor()), speed: this.speed,
        crit: this.alarms.count(2), warn: this.alarms.count(1), unacked: this.alarms.unacked(),
        zones: this.zones.map((z, i) => ({
          id: i + 1, name: z.name, mode: z.mode === 'off' ? 'off' : z.fallback ? 'fallback' : 'auto',
          T: r1(z.tempS.reading), sp: z.spTemp, rh: r0(z.rhS.reading), spRh: z.spRh, co2: r0(z.co2S.reading), dp: r0(z.dpS.reading),
          co2Low: z.co2Low, co2High: z.co2High, occ: z.occupants,
          heat: r0(z.heater.output() * 100), cool: r0(z.cooler.output() * 100), humid: r0(z.humidifier.output() * 100),
          fan: r0(z.fan.output() * 100), filter: r0(z.filterClog * 100),
          ok: { temp: z.tempOk, rh: z.rhOk, co2: z.co2Ok, dp: z.dpOk },
          inject: {
            temp: SENSOR_FAULT[z.tempS.fault], rh: SENSOR_FAULT[z.rhS.fault], co2: SENSOR_FAULT[z.co2S.fault], dp: SENSOR_FAULT[z.dpS.fault],
            heater: ACT_FAULT[z.heater.fault], cooler: ACT_FAULT[z.cooler.fault], humid: ACT_FAULT[z.humidifier.fault], fan: ACT_FAULT[z.fan.fault],
          },
          hours: { heater: r1(z.heater.runtime / 3600), cooler: r1(z.cooler.runtime / 3600), humid: r1(z.humidifier.runtime / 3600), fan: r1(z.fan.runtime / 3600) },
        })),
        alarms: hist.map(a => ({ id: a.id, sev: a.sev, raised: formatTime(a.raisedAt), cleared: a.clearedAt === null ? null : formatTime(a.clearedAt),
          acked: a.acked, source: a.source, code: a.code, msg: a.msg })),
        protocols: [
          Object.assign({ name: 'Modbus TCP', role: 'slave (сервер)' }, off),
          Object.assign({ name: 'MQTT', role: 'publisher (QoS 0, retain)' }, off),
          Object.assign({ name: 'BACnet/IP', role: 'устройство (Who-Is, ReadProperty, WriteProperty)' }, off),
          Object.assign({ name: 'OPC UA', role: 'сервер (None, anonymous: Browse/Read/Write)' }, off),
        ],
      };
    }
    trendData() {
      const r = (v, k) => k === 3 ? Math.round(v) : Math.round(v * 100) / 100;
      return {
        t: this.trendT.slice(),
        zones: this.zones.map((z, i) => ({
          name: z.name,
          T: this.trend[i].map(x => r(x[0], 0)), sp: this.trend[i].map(x => r(x[1], 1)),
          rh: this.trend[i].map(x => r(x[2], 2)), co2: this.trend[i].map(x => r(x[3], 3)),
        })),
      };
    }
    points() {
      const out = [];
      this.zones.forEach((z, zi) => POINTS.forEach(([key, name, unit, scale, rw], idx) => {
        const addr = zi * 16 + idx;
        out.push({ zone: z.name, name, unit, rw, modbus: addr, scale, mqtt: `bacs/z${zi + 1}/${key}`,
          bacnet: (rw ? 'AV' : 'AI') + addr, opcua: `ns=2;s=BACS.Z${zi + 1}.${key}` });
      }));
      return out;
    }
    get(path) {
      if (path === '/api/state') return this.state();
      if (path === '/api/trend') return this.trendData();
      if (path === '/api/points') return this.points();
      throw new Error('unknown path');
    }
    cmd(line) {
      const a = line.trim().split(/\s+/), c = a[0] || '';
      const zone = s => { const i = parseInt(s, 10); return i >= 1 && i <= this.zones.length ? this.zones[i - 1] : null; };
      const badZone = `Неверный номер зоны (1..${this.zones.length})\n`;
      const sensor = (z, n) => ({ temp: z.tempS, rh: z.rhS, co2: z.co2S, dp: z.dpS })[n];
      const act = (z, n) => ({ heater: z.heater, cooler: z.cooler, humid: z.humidifier, fan: z.fan })[n];
      switch (c) {
        case '': return '';
        case 'help': case 'h': case '?': return HELP;
        case 'status': case 's':
          return `${formatTime(this.t)}  Наружный воздух ${f1(this.outdoor())} °C\n` + this.zones.map((z, i) =>
            `${i + 1} ${z.name}: T=${z.tempS.reading === null ? '---' : f1(z.tempS.reading)} уст.${f1(z.spTemp)}  RH=${z.rhS.reading === null ? '---' : f0(z.rhS.reading)}%  CO2=${z.co2S.reading === null ? '---' : f0(z.co2S.reading)}  нагр ${f0(z.heater.output() * 100)}% охл ${f0(z.cooler.output() * 100)}% вент ${f0(z.fan.output() * 100)}%`).join('\n') + '\n';
        case 'alarms': case 'a': {
          const act = [...this.alarms.active.values()].sort((x, y) => y.sev - x.sev || x.id - y.id);
          return act.length ? act.map(x => `${x.acked ? ' ' : '*'}#${x.id} ${['ИНФО', 'ПРЕД', 'АВАР'][x.sev]} ${formatTime(x.raisedAt)}  ${x.source} [${x.code}]: ${x.msg}`).join('\n') + '\n' : 'Активных тревог нет.\n';
        }
        case 'history':
          return 'Журнал тревог:\n' + this.alarms.history.map(x => `  #${x.id} ${['ИНФО', 'ПРЕД', 'АВАР'][x.sev]}  ${formatTime(x.raisedAt)} → ${x.clearedAt === null ? 'активна    ' : formatTime(x.clearedAt)}  ${x.source} [${x.code}]`).join('\n') + '\n';
        case 'equip':
          return 'Наработка и состояние оборудования:\n' + this.zones.map(z => `  ${z.name}: ` +
            [z.heater, z.cooler, z.humidifier, z.fan].map(x => `${x.name} ${f1(x.runtime / 3600)} ч (${ACT_FAULT[x.fault]})`).join(';  ') +
            `;  фильтр загрязнён на ${Math.round(z.filterClog * 100)}%`).join('\n') + '\n';
        case 'run': case 'r': { const m = parseFloat(a[1] || '10'); if (!(m > 0 && m <= 1440)) return 'run <1..1440>\n'; this.run(m * 60); return `Смоделировано ${m} мин.\n`; }
        case 'speed': { const v = parseFloat(a[1]); if (!(v >= 0 && v <= 3600)) return 'speed <0..3600>\n'; this.speed = v; return `Скорость модели: x${Math.round(v)}\n`; }
        case 'ack':
          if (a[1] === 'all') return `Квитировано: ${this.alarms.ackAll()}\n`;
          return this.alarms.ack(parseInt(a[1], 10)) ? '' : 'Нет такой неквитированной тревоги\n';
        case 'sp': case 'rh': {
          const z = zone(a[1]); if (!z) return badZone;
          const v = parseFloat(a[2]); if (isNaN(v)) return 'Укажите значение\n';
          if (c === 'sp') { if (v < 15 || v > 28) return 'Допустимый диапазон уставки 15..28 °C\n'; z.setTempSetpoint(v, this.t); }
          else { if (v < 20 || v > 60) return 'Допустимый диапазон 20..60 %\n'; z.spRh = v; }
          return `Уставка принята: ${z.name}\n`;
        }
        case 'co2': {
          const z = zone(a[1]); if (!z) return badZone;
          const lo = parseFloat(a[2]), hi = parseFloat(a[3]);
          if (!(lo >= 400 && hi > lo)) return 'Пример: co2 1 600 1000\n';
          z.co2Low = lo; z.co2High = hi; return '';
        }
        case 'mode': {
          const z = zone(a[1]); if (!z) return badZone;
          if (a[2] === 'auto') { z.mode = 'auto'; z.settleUntil = this.t + 3600; }
          else if (a[2] === 'off') z.mode = 'off';
          else return 'Режим: auto | off\n';
          return `${z.name}: режим ${a[2]}\n`;
        }
        case 'outdoor': { const v = parseFloat(a[1]); if (!isNaN(v)) this.outdoorBase = v; return ''; }
        case 'fault': {
          const z = zone(a[1]); if (!z) return badZone;
          const dev = a[2], type = a[3];
          if (dev === 'filter') { const v = parseFloat(type); if (isNaN(v)) return 'Пример: fault 2 filter 80\n'; z.filterClog = clamp(v / 100, 0, 1); }
          else if (sensor(z, dev)) { if (!['offline', 'stuck', 'spikes', 'short'].includes(type)) return 'Тип: offline | stuck | spikes | short\n'; sensor(z, dev).inject(type); }
          else if (act(z, dev)) { if (!['fail', 'stuckon'].includes(type)) return 'Тип: fail | stuckon\n'; act(z, dev).fault = type; }
          else return 'Неизвестное устройство\n';
          return `Неисправность внедрена: ${z.name} / ${dev} / ${type}\n`;
        }
        case 'repair': {
          if (a[1] === 'all') {
            this.zones.forEach(z => { [z.tempS, z.rhS, z.co2S, z.dpS].forEach(s => s.repair()); [z.heater, z.cooler, z.humidifier, z.fan].forEach(x => { x.fault = 'none'; }); });
            return 'Все неисправности устранены\n';
          }
          const z = zone(a[1]); if (!z) return 'repair <зона> <устр> | repair all\n';
          const dev = a[2];
          if (dev === 'filter') z.filterClog = 0.05;
          else if (sensor(z, dev)) sensor(z, dev).repair();
          else if (act(z, dev)) act(z, dev).fault = 'none';
          else return 'Неизвестное устройство\n';
          return `Отремонтировано: ${z.name} / ${dev}\n`;
        }
        case 'quit': case 'exit': case 'q': return 'недоступно\n';
        default: return 'Неизвестная команда. help — список команд.\n';
      }
    }
  }

  window.BacsSim = { create: () => new Sim() };
})();
