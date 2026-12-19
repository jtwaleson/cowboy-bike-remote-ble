'use strict';

/*
 * The Live tab: the bike's own dashboard stream and the motor controller's
 * live registers, drawn over time.
 *
 * The bike sends its dashboard as protobuf notifications on c0b0a00a. Bronco's
 * dashboard.proto names the fields; some units are guesses, so those are
 * plotted as raw numbers. A notification only holds the fields that changed.
 * The motor controller doesn't send anything by itself, so we ask it every
 * POLL_MS through the UART.
 */

const POLL_MS = 500;
const KEEP_MS = 10 * 60 * 1000;
const GAP_MS = 3000;   // a longer pause between samples breaks the line

/* Motor registers read on every poll: [first, count]. */
const LIVE_RANGES = [[259, 7], [266, 5], [331, 2]];

/* What we know of the dashboard's fields, from Bronco. */
const DASH_FIELDS = {
  1: 'trip id', 2: 'trip duration', 3: 'speed', 4: 'power', 5: 'distance', 6: 'battery',
  7: 'assistance', 8: 'lights', 9: 'battery voltage (mV)', 10: 'unknown 10',
  11: 'battery temperature', 12: 'unknown 12', 13: 'unknown 13', 14: 'unknown 14',
  15: 'active duration', 16: 'moving duration', 17: 'pedal torque',
};

/* Dashboard fields we plot: field -> series id and conversion. */
const DASH_SERIES = {
  3: ['d3', (v) => v],
  4: ['d4', (v) => v],
  6: ['d6', (v) => v],
  9: ['d9', (v) => v / 1000],
  /* Bronco says 0.1 K. In case it is plain °C on some firmware, only convert big numbers. */
  11: ['d11', (v) => (v > 1000 ? v / 10 - 273.15 : v)],
  17: ['d17', (v) => v],
};
/* Bronco treats speed and power as 0 when they haven't been sent for a second. */
const DASH_ZERO_AFTER = { d3: 1000, d4: 1000 };

const PANELS = [
  { title: 'Speed', unit: 'km/h', digits: 1, zero: true, series: [['m260', 'motor controller']] },
  { title: 'Battery power', unit: 'W', digits: 0, zero: true,
    series: [['m268', 'motor controller']] },
  { title: 'Current', unit: 'A', digits: 1, zero: true,
    series: [['m266', 'battery'], ['m262', 'motor']] },
  { title: 'Pedal torque', unit: 'Nm', digits: 1, zero: true,
    series: [['m332', 'motor controller']] },
  { title: 'Cadence', unit: 'rpm', digits: 0, zero: true, series: [['m331', 'motor controller']] },
  { title: 'Torque sensor', unit: 'V', digits: 3, series: [['m270', 'signal']],
    reference: () => (torqueOffset === null ? null : { name: 'offset', value: torqueOffset }) },
  { title: 'Battery voltage', unit: 'V', digits: 1,
    series: [['m265', 'motor controller'], ['d9', 'bike']] },
  { title: 'Battery charge', unit: '%', digits: 0, zero: true, max: 100,
    series: [['m267', 'motor controller'], ['d6', 'bike']] },
  { title: 'Temperature', unit: '°C', digits: 0,
    series: [['m259', 'controller'], ['m261', 'motor'], ['d11', 'battery']] },
  { title: 'Speed, bike stream', unit: 'raw', digits: 0, zero: true, series: [['d3', 'bike']] },
  { title: 'Power, bike stream', unit: 'raw', digits: 0, zero: true, series: [['d4', 'bike']] },
  { title: 'Pedal torque, bike stream', unit: 'raw', digits: 0, zero: true,
    series: [['d17', 'bike']] },
];

const samples = {};     // series id -> [{ t, v, held }], oldest first
const dashLast = {};    // dashboard field -> { v, t }, as received
let live = null;        // { c, failures } while running
let drawTimer = 0;
let frozenAt = 0;       // the end of the time axis once stopped
let hoverT = null;      // the time under the crosshair, or null for "latest"
let windowMs = 120e3;
let torqueOffset = null;

const svgNS = 'http://www.w3.org/2000/svg';
function svg(tag, attrs = {}) {
  const node = document.createElementNS(svgNS, tag);
  for (const [k, v] of Object.entries(attrs)) {
    node.setAttribute(k, v);
  }
  return node;
}

function addSample(id, v, t, held = false) {
  if (!Number.isFinite(v)) {
    return;
  }
  (samples[id] ||= []).push({ t, v, held });
}

/* ---- Reading ---- */

function decodeProtobuf(bytes) {
  const fields = {};
  let i = 0;
  const varint = () => {
    let result = 0n;
    for (let shift = 0n; shift < 70n; shift += 7n) {
      if (i >= bytes.length) {
        throw new Error('cut short');
      }
      const b = bytes[i++];
      result |= BigInt(b & 0x7f) << shift;
      if (!(b & 0x80)) {
        return result;
      }
    }
    throw new Error('varint too long');
  };
  while (i < bytes.length) {
    const key = Number(varint());
    const field = key >>> 3;
    const type = key & 7;
    if (type === 0) {
      fields[field] = Number(BigInt.asIntN(64, varint()));   // int32 negatives take 10 bytes
    } else if (type === 5) {
      if (i + 4 > bytes.length) {
        throw new Error('cut short');
      }
      fields[field] = new DataView(bytes.buffer, bytes.byteOffset + i, 4).getFloat32(0, true);
      i += 4;
    } else if (type === 1) {
      i += 8;
    } else if (type === 2) {
      i += Number(varint());
    } else {
      throw new Error(`wire type ${type}`);
    }
  }
  return fields;
}

function onDashboard(event) {
  const bytes = bytesOf(event.target.value);
  let fields;
  try {
    fields = decodeProtobuf(bytes);
  } catch (err) {
    trace(`Can't decode the dashboard ${hex(bytes)}: ${err.message}`);
    return;
  }
  trace('dashboard', fields);
  const t = Date.now();
  for (const [field, v] of Object.entries(fields)) {
    dashLast[field] = { v, t };
    if (DASH_SERIES[field]) {
      const [id, convert] = DASH_SERIES[field];
      addSample(id, convert(v), t);
    }
  }
}

/*
 * The dashboard only sends what changed, so between notifications a value is
 * still what it was. Draw it that way, apart from speed and power.
 */
function holdDashboard(now) {
  for (const [id] of Object.values(DASH_SERIES)) {
    const list = samples[id];
    if (!list || !list.length) {
      continue;
    }
    const last = list[list.length - 1];
    const real = [...list].reverse().find((s) => !s.held);
    if (now - last.t < 500) {
      continue;
    }
    const zero = DASH_ZERO_AFTER[id] && now - real.t > DASH_ZERO_AFTER[id];
    addSample(id, zero ? 0 : real.v, now, true);
  }
}

async function pollMotor(c) {
  for (const [address, count] of LIVE_RANGES) {
    const values = await readRange(c, MOTOR, address, count, { quiet: true });
    const t = Date.now();
    values.forEach((raw, i) => {
      if (raw !== null) {
        addSample(`m${address + i}`, registerNumber(address + i, raw), t);
      }
    });
  }
}

async function pollLoop(run) {
  while (live === run) {
    const started = Date.now();
    let wait = POLL_MS;
    /* Buttons go first: skip a turn while one is busy. */
    if (!busy) {
      try {
        await pollMotor(run.c);
        if (run.failures >= 3) {
          log('The motor controller answers again');
          setLiveNote('');
        }
        run.failures = 0;
      } catch (err) {
        if (live !== run) {
          break;
        }
        run.failures++;
        if (!(err instanceof NoAnswer)) {
          logFailure('Reading live values failed', err);
        } else if (run.failures === 3) {
          log('The motor controller isn\'t answering');
          setLiveNote('The motor controller isn\'t answering, so only the bike\'s own stream ' +
                      'is shown. Is the bike on? Trying again every 5 s.');
        }
        if (run.failures >= 3) {
          wait = 5000;
        }
      }
    }
    await sleep(Math.max(0, wait - (Date.now() - started)));
  }
}

async function startLive(c) {
  const run = { c, failures: 0 };
  live = run;
  frozenAt = 0;
  setLiveNote('');
  log('Live data started');

  if (c.dashboard && (c.dashboard.properties.notify || c.dashboard.properties.indicate)) {
    c.dashboard.addEventListener('characteristicvaluechanged', onDashboard);
    try {
      await exclusive(() => step('subscribe to the dashboard',
                                 () => c.dashboard.startNotifications()));
    } catch (err) {
      logFailure('Couldn\'t subscribe to the bike\'s dashboard stream', err);
    }
  } else {
    log('This bike has no dashboard stream; only the motor controller is shown');
  }

  /* The torque sensor's resting voltage, to draw against its signal. */
  if (settings && known(settings.motor[182])) {
    torqueOffset = registerNumber(182, settings.motor[182]);
  } else {
    try {
      const [raw] = await readRegisters(c, MOTOR, 182, 1, { quiet: true });
      torqueOffset = registerNumber(182, raw);
    } catch (err) {
      trace(`Couldn't read the torque sensor offset: ${err.message}`);
    }
  }

  if (live !== run) {
    return;   // stopped or disconnected meanwhile
  }
  pollLoop(run);
  clearInterval(drawTimer);
  drawTimer = setInterval(tick, 250);
  renderLiveControls();
  tick();
}

function stopLive(message) {
  if (!live) {
    return;
  }
  const { c } = live;
  live = null;
  clearInterval(drawTimer);
  frozenAt = Date.now();
  if (c.dashboard) {
    c.dashboard.removeEventListener('characteristicvaluechanged', onDashboard);
    if (device && device.gatt.connected) {
      exclusive(() => c.dashboard.stopNotifications()).catch(() => {});
    }
  }
  log(message);
  renderLiveControls();
  drawAll();
}

function tick() {
  const now = Date.now();
  holdDashboard(now);
  for (const id of Object.keys(samples)) {
    const list = samples[id];
    const keepFrom = list.findIndex((s) => s.t >= now - KEEP_MS);
    list.splice(0, keepFrom < 0 ? list.length : keepFrom);
  }
  drawAll();
}

/* ---- Drawing ---- */

function niceTicks(min, max, count = 4) {
  const span = max - min;
  const rough = span / count;
  const power = 10 ** Math.floor(Math.log10(rough));
  const step = [1, 2, 2.5, 5, 10].map((f) => f * power).find((s) => span / s <= count) || 10 * power;
  const ticks = [];
  for (let v = Math.floor(min / step) * step; v <= max + step * 1e-9; v += step) {
    ticks.push(Number(v.toFixed(10)));
  }
  if (ticks[ticks.length - 1] < max) {
    ticks.push(Number((ticks[ticks.length - 1] + step).toFixed(10)));
  }
  return ticks;
}

/* Time labels at round steps, at least 64 px apart. */
function timeTicks(win, plotW) {
  const fits = Math.max(2, Math.floor(plotW / 64));
  const step = [5e3, 10e3, 15e3, 30e3, 60e3, 120e3, 300e3].find((s) => win / s <= fits) || win;
  const ticks = [];
  for (let ago = 0; ago <= win; ago += step) {
    ticks.push(ago);
  }
  return ticks;
}

function agoLabel(ms) {
  if (ms === 0) {
    return 'now';
  }
  return ms % 60e3 ? `−${ms / 1000} s` : `−${ms / 60e3} min`;
}

/* The sample nearest to t, or null if none is close. */
function nearest(list, t) {
  if (!list || !list.length) {
    return null;
  }
  let lo = 0;
  let hi = list.length - 1;
  while (lo < hi) {
    const mid = (lo + hi) >> 1;
    if (list[mid].t < t) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  const candidates = [list[lo], list[lo - 1]].filter(Boolean);
  const best = candidates.reduce((a, b) => (Math.abs(a.t - t) <= Math.abs(b.t - t) ? a : b));
  return Math.abs(best.t - t) <= GAP_MS ? best : null;
}

function formatValue(v, digits) {
  return v.toLocaleString('en-US', { minimumFractionDigits: digits, maximumFractionDigits: digits })
    .replace('-', '−');
}

function colors() {
  const style = getComputedStyle(document.documentElement);
  const get = (name) => style.getPropertyValue(name).trim();
  return {
    series: [get('--series-1'), get('--series-2'), get('--series-3')],
    grid: get('--grid'), axis: get('--axis'), muted: get('--muted'), surface: get('--card'),
  };
}

function buildPanels() {
  const box = $('charts');
  for (const [index, panel] of PANELS.entries()) {
    panel.index = index;
    panel.readout = el('div', { className: 'readout' });
    panel.svg = svg('svg', { role: 'img', tabindex: '0', class: 'chart',
                             'aria-label': `${panel.title} over time. The table below has the ` +
                                           'latest values.' });
    panel.el = el('figure', { className: 'panel', hidden: true },
      el('figcaption', {},
        el('span', { className: 'panel-title', textContent: panel.title }),
        el('span', { className: 'panel-unit', textContent: panel.unit })),
      panel.readout, panel.svg);
    panel.svg.addEventListener('pointermove', (e) => hoverAt(panel, e.offsetX));
    panel.svg.addEventListener('pointerleave', () => setHover(null));
    panel.svg.addEventListener('focus', () => setHover(hoverT ?? axisEnd()));
    panel.svg.addEventListener('blur', () => setHover(null));
    panel.svg.addEventListener('keydown', (e) => {
      const stepMs = Math.max(1000, windowMs / 60);
      if (e.key === 'ArrowLeft' || e.key === 'ArrowRight') {
        e.preventDefault();
        const t = (hoverT ?? axisEnd()) + (e.key === 'ArrowLeft' ? -stepMs : stepMs);
        setHover(Math.min(axisEnd(), Math.max(axisEnd() - windowMs, t)));
      } else if (e.key === 'Escape') {
        setHover(null);
      }
    });
    box.append(panel.el);
  }
}

function axisEnd() {
  return live ? Date.now() : frozenAt || Date.now();
}

function hoverAt(panel, x) {
  const g = panel.geom;
  if (!g) {
    return;
  }
  const f = Math.min(1, Math.max(0, (x - g.left) / g.plotW));
  setHover(g.x0 + f * g.win);
}

function setHover(t) {
  hoverT = t;
  drawAll();
}

function drawAll() {
  if ($('tab-live').hidden) {
    return;
  }
  const end = axisEnd();
  const c = colors();
  let shown = 0;
  for (const panel of PANELS) {
    const has = panel.series.some(([id]) => samples[id] && samples[id].length);
    panel.el.hidden = !has;
    if (has) {
      drawPanel(panel, end, c);
      shown++;
    }
  }
  $('charts-empty').hidden = shown > 0;
  $('live-csv').disabled = !shown;
  $('live-at').textContent = hoverT === null ? 'Latest values'
    : `At ${new Date(hoverT).toLocaleTimeString([], { hour12: false })}`;
  renderLiveTable(end);
}

function drawPanel(panel, end, c) {
  const W = panel.readout.clientWidth;   // the panel's inner width
  const H = 132;
  const multi = panel.series.length > 1;
  const m = { top: 10, right: multi ? 92 : 14, bottom: 22, left: 44 };
  const plotW = Math.max(40, W - m.left - m.right);
  const plotH = H - m.top - m.bottom;
  const win = windowMs;
  const x0 = end - win;
  panel.geom = { left: m.left, plotW, x0, win };
  const x = (t) => m.left + ((t - x0) / win) * plotW;

  /* The y range: what's visible, plus 0 or the reference where that helps. */
  const visible = panel.series.map(([id]) => (samples[id] || []).filter((s) => s.t >= x0 - GAP_MS));
  const values = visible.flat().map((s) => s.v);
  const reference = panel.reference ? panel.reference() : null;
  if (reference) {
    values.push(reference.value);
  }
  if (panel.zero) {
    values.push(0);
  }
  let lo = Math.min(...values);
  let hi = Math.max(...values);
  if (panel.max !== undefined && hi <= panel.max) {
    hi = panel.max;
  }
  if (!Number.isFinite(lo)) {
    lo = 0;
    hi = 1;
  }
  if (hi - lo < 1e-9) {
    const pad = Math.abs(hi) * 0.1 || 1;
    lo -= panel.zero && lo >= 0 ? 0 : pad;
    hi += pad;
  }
  const ticks = niceTicks(lo, hi);
  const tickDigits = Math.min(4, Math.max(...ticks.map((v) => (String(v).split('.')[1] || '').length)));
  const y0 = ticks[0];
  const y1 = ticks[ticks.length - 1];
  const y = (v) => m.top + plotH - ((v - y0) / (y1 - y0)) * plotH;

  const root = panel.svg;
  root.replaceChildren();
  root.setAttribute('viewBox', `0 0 ${W} ${H}`);
  root.setAttribute('width', W);
  root.setAttribute('height', H);

  const clipId = `clip-${panel.index}`;
  root.append(svg('clipPath', { id: clipId }));
  root.lastChild.append(svg('rect', { x: m.left, y: 0, width: plotW, height: H }));

  for (const v of ticks) {
    root.append(svg('line', { x1: m.left, x2: m.left + plotW, y1: y(v), y2: y(v),
                              stroke: v === y0 ? c.axis : c.grid, 'stroke-width': 1,
                              'shape-rendering': 'crispEdges' }));
    const label = svg('text', { x: m.left - 6, y: y(v), 'text-anchor': 'end',
                                'dominant-baseline': 'middle', class: 'tick' });
    label.textContent = formatValue(v, tickDigits);
    root.append(label);
  }
  for (const ago of timeTicks(win, plotW)) {
    const label = svg('text', { x: x(end - ago), y: H - 6, class: 'tick',
                                'text-anchor': ago === 0 ? 'end' : ago === win ? 'start' : 'middle' });
    label.textContent = agoLabel(ago);
    root.append(label);
  }

  if (reference) {
    root.append(svg('line', { x1: m.left, x2: m.left + plotW, y1: y(reference.value),
                              y2: y(reference.value), stroke: c.muted, 'stroke-width': 1.5,
                              'stroke-dasharray': '6 4' }));
  }

  /* The lines, broken where samples are missing. */
  const lines = svg('g', { 'clip-path': `url(#${clipId})`, fill: 'none', 'stroke-width': 2,
                           'stroke-linejoin': 'round', 'stroke-linecap': 'round' });
  root.append(lines);
  const ends = [];
  visible.forEach((list, i) => {
    let d = '';
    let prev = null;
    for (const s of list) {
      d += `${prev && s.t - prev.t <= GAP_MS ? 'L' : 'M'}${x(s.t).toFixed(1)},${y(s.v).toFixed(1)}`;
      prev = s;
    }
    if (d) {
      lines.append(svg('path', { d, stroke: c.series[i] }));
    }
    const last = list[list.length - 1];
    if (last && last.t >= x0 && end - last.t <= GAP_MS) {
      ends.push({ i, x: x(last.t), y: y(last.v) });
    }
  });

  if (reference) {
    const label = svg('text', { x: m.left + plotW, y: y(reference.value) - 5, class: 'tick halo',
                                'text-anchor': 'end' });
    label.textContent = `${reference.name} ${formatValue(reference.value, panel.digits)} ${panel.unit}`;
    root.append(label);
  }

  /* Crosshair, or dots on the latest values. */
  const dots = [];
  if (hoverT !== null && hoverT >= x0 && hoverT <= end) {
    root.append(svg('line', { x1: x(hoverT), x2: x(hoverT), y1: m.top, y2: m.top + plotH,
                              stroke: c.muted, 'stroke-width': 1 }));
    panel.series.forEach(([id], i) => {
      const s = nearest(samples[id], hoverT);
      if (s && s.t >= x0) {
        dots.push({ i, x: x(s.t), y: y(s.v) });
      }
    });
  } else {
    dots.push(...ends);
  }
  for (const dot of dots) {
    root.append(svg('circle', { cx: dot.x, cy: dot.y, r: 4, fill: c.series[dot.i],
                                stroke: c.surface, 'stroke-width': 2 }));
  }

  /* Names at the line ends, unless they would collide; the legend above has them too. */
  if (multi && ends.length) {
    const sorted = [...ends].sort((a, b) => a.y - b.y);
    const apart = sorted.every((e, k) => k === 0 || e.y - sorted[k - 1].y >= 13);
    if (apart) {
      for (const e of ends) {
        const label = svg('text', { x: m.left + plotW + 8, y: e.y, class: 'tick end-label',
                                    'dominant-baseline': 'middle' });
        label.textContent = panel.series[e.i][1];
        root.append(label);
      }
    }
  }

  /* The readout: values at the crosshair, or the latest. Doubles as the legend. */
  const at = hoverT ?? end;
  panel.readout.replaceChildren(...panel.series.map(([id, name], i) => {
    const s = hoverT === null ? latest(id) : nearest(samples[id], at);
    const item = el('span', { className: 'item' });
    if (multi) {
      item.append(el('span', { className: 'key', style: `background:${c.series[i]}` }));
    }
    item.append(el('strong', { textContent: s ? formatValue(s.v, panel.digits) : '–' }));
    if (multi) {
      item.append(el('span', { className: 'name', textContent: name }));
    }
    return item;
  }));
}

function latest(id) {
  const list = samples[id];
  return list && list.length ? list[list.length - 1] : null;
}

/* ---- The table and the controls ---- */

function renderLiveTable(end) {
  const rows = [];
  const age = (t) => `${Math.max(0, Math.round((end - t) / 1000))} s ago`;
  for (const panel of PANELS) {
    for (const [id, name] of panel.series) {
      const real = [...(samples[id] || [])].reverse().find((s) => !s.held);
      if (real) {
        rows.push([panel.title, name, `${formatValue(latest(id).v, panel.digits)} ${panel.unit}`,
                   age(real.t)]);
      }
    }
  }
  for (const [field, { v, t }] of Object.entries(dashLast)) {
    if (!DASH_SERIES[field]) {
      rows.push([DASH_FIELDS[field] || `field ${field}`, 'bike', `${formatNumber(v)} raw`, age(t)]);
    }
  }
  $('live-rows').replaceChildren(...rows.map((cells) =>
    el('tr', {}, ...cells.map((text, k) => el('td', { textContent: text,
                                                      className: k >= 2 ? 'num' : '' })))));
  $('live-table-wrap').hidden = !rows.length;
}

function setLiveNote(text) {
  $('live-note').textContent = text;
  $('live-note').hidden = !text;
}

function renderLiveControls() {
  $('live-start').hidden = Boolean(live);
  $('live-stop').hidden = !live;
}

function liveCsv() {
  const name = {};
  const unit = {};
  for (const panel of PANELS) {
    for (const [id, source] of panel.series) {
      name[id] = `${panel.title} (${source})`;
      unit[id] = panel.unit;
    }
  }
  const rows = [];
  for (const [id, list] of Object.entries(samples)) {
    for (const s of list) {
      if (!s.held) {
        rows.push([s.t, id, s.v]);
      }
    }
  }
  rows.sort((a, b) => a[0] - b[0]);
  return ['time,series,unit,value', ...rows.map(([t, id, v]) =>
    [new Date(t).toISOString(), name[id] || ASI_REGISTERS[id.slice(1)]?.[0] || id,
     unit[id] || ASI_REGISTERS[id.slice(1)]?.[1] || '', v].map(csvField).join(','))].join('\n');
}

$('live-start').onclick = task(async () => {
  const c = await ensureConnected();
  render();
  setStatus('Starting live data…', 'working');
  await startLive(c);
  setStatus('Connected', 'ok');
});
$('live-stop').onclick = () => stopLive('Live data stopped');
$('live-csv').onclick = () => download(`cowboy-live-${stamp(new Date())}.csv`, 'text/csv',
                                       liveCsv());
for (const input of document.querySelectorAll('input[name="live-window"]')) {
  input.onchange = () => {
    windowMs = Number(input.value) * 1000;
    drawAll();
  };
}
new ResizeObserver(() => drawAll()).observe($('charts'));

renderHooks.push((usable) => {
  $('live-start').disabled = !usable;
  renderLiveControls();
});
disconnectHooks.push(() => stopLive('Live data stopped: the bike disconnected'));

buildPanels();
