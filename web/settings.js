'use strict';

/*
 * The Settings tab: reads everything the motor controller and the bike's own
 * controller will tell, and explains the settings that matter. Only reads:
 * nothing here writes to the bike.
 *
 * Register names, units and scales are in asi_registers.js. The explanations
 * below are ours, from ASI's dictionary, Bronco and the Cowboy Untamed docs.
 */

const DICTIONARY_URL = 'https://support.acceleratedsystems.com/BAC6/reference/parameter_dictionary/';
const REGISTER_COUNT = 512;
const BLOCK = 7;   // 7 registers fit one 20-byte notification

let settings = null;   // see ensureSettings(); motor: [raw, null if refused, undefined if not read]
let stopReading = false;

/* A small DOM helper: el('td', { className: 'x' }, 'text', otherNode). */
function el(tag, props = {}, ...children) {
  const node = Object.assign(document.createElement(tag), props);
  for (const child of children) {
    if (child !== null && child !== undefined && child !== false) {
      node.append(child);
    }
  }
  return node;
}

function formatNumber(v) {
  return v.toLocaleString('en-US', { maximumFractionDigits: Math.abs(v) < 10 ? 3 : 2 });
}

/*
 * Registers hold signed 16-bit numbers: on a real bike, every value above
 * 32767 made sense only as a negative one (a phase current gain of -83 A/V, a
 * Hall offset of -5°). Counters, identifiers and execution times can't be
 * negative and may pass 32767, so those stay unsigned.
 */
const UNSIGNED_NAMES = /counter|count\b|cycles|serial|datecode|barcode|revision|version|\bID\b|trip meter|execution time|loop time|1ms time|background period/i;
const UNSIGNED = new Set(ASI_REGISTERS.flatMap((r, address) =>
  (r && UNSIGNED_NAMES.test(r[0]) ? [address] : [])));

function registerNumber(address, raw) {
  const [, , scale] = ASI_REGISTERS[address] || [];
  const v = UNSIGNED.has(address) ? raw : toSigned(raw);
  return typeof scale === 'number' ? v / scale : v;
}

function setBits(address, raw) {
  const names = ASI_BITS[address] || [];
  const set = [];
  for (let bit = 0; bit < 16; bit++) {
    if (raw & (1 << bit)) {
      set.push(names[bit] || `bit ${bit}`);
    }
  }
  return set;
}

/* What a register's raw value means, as text. */
function describeRegister(address, raw) {
  if (raw === null || raw === undefined) {
    return '';
  }
  const [, unit, scale] = ASI_REGISTERS[address] || ['', '', 1];
  if (scale === 'enum') {
    const names = ASI_ENUMS[address] || {};
    return names[raw] !== undefined ? names[raw] : `unknown (${raw})`;
  }
  if (scale === 'bit vector') {
    const set = setBits(address, raw);
    return set.length ? set.join(', ') : 'none';
  }
  if (scale === 'hex') {
    return `0x${raw.toString(16).padStart(4, '0')}`;
  }
  const v = registerNumber(address, raw);
  const text = unit.startsWith('%') ? v.toLocaleString('en-US', { maximumFractionDigits: 1 })
                                    : formatNumber(v);
  return unit ? `${text} ${unit}` : text;
}

function registerName(address) {
  const entry = ASI_REGISTERS[address];
  return entry ? entry[0] : 'Not in ASI\'s dictionary';
}

/* ---- Reading ---- */

/*
 * What has been read so far. summaryAt: when the summary's registers were last
 * read, by either button. allAt: when the last full read started; allComplete
 * says whether it got through all 512.
 */
function ensureSettings() {
  settings ||= { bike: {}, motor: new Array(REGISTER_COUNT).fill(undefined),
                 summaryAt: null, summaryComplete: false, allAt: null, allComplete: false };
  return settings;
}

/* The bike's own controller: only the registers we know. */
async function readBikeSettings(c, s) {
  for (const address of [0, 1, 4]) {
    try {
      [s.bike[address]] = await readRegisters(c, BIKE, address, 1, { quiet: true });
    } catch (err) {
      if (!(err instanceof NoAnswer || err instanceof ModbusError)) {
        throw err;
      }
      s.bike[address] = null;
    }
  }
}

/* Reads count motor registers from address on into s.motor; returns how many were refused. */
async function readMotorRange(c, s, address, count) {
  let values;
  try {
    values = await readRange(c, MOTOR, address, count, { quiet: true });
  } catch (err) {
    if (err instanceof NoAnswer) {
      throw new Error(address === 0 || !s.anyAnswer
        ? 'The motor controller didn\'t answer. Is the bike on?'
        : `The motor controller stopped answering at register ${address}`);
    }
    throw err;
  }
  s.anyAnswer = true;
  values.forEach((v, i) => {
    s.motor[address + i] = v;
  });
  return values.filter((v) => v === null).length;
}

/* The summary's registers, as [first, count] requests: neighbours share one. */
function summaryRanges() {
  const addresses = [...new Set(SUMMARY.flatMap((g) => g.rows.flatMap((r) => r.motor || [])))]
    .sort((a, b) => a - b);
  const ranges = [];
  for (const address of addresses) {
    const last = ranges[ranges.length - 1];
    if (last && address - last[0] < BLOCK) {
      last[1] = address - last[0] + 1;
    } else {
      ranges.push([address, 1]);
    }
  }
  return ranges;
}

/* Only what the summary shows: a few seconds. */
async function refreshSettings(c) {
  const start = performance.now();
  const s = ensureSettings();
  s.anyAnswer = false;
  let complete = false;
  try {
    await readBikeSettings(c, s);
    for (const [address, count] of summaryRanges()) {
      await readMotorRange(c, s, address, count);
    }
    complete = true;
    log(`Read the settings in ${(msSince(start) / 1000).toFixed(1)} s`);
  } finally {
    /* If the motor controller never answered, what's shown is still the last read. */
    if (s.anyAnswer) {
      s.summaryAt = new Date();
      s.summaryComplete = complete;
    }
    renderSettings();
  }
  return 'Read the settings';
}

/* All 512 registers, for the table: from 10 s to over a minute. */
async function readAllRegisters(c) {
  const start = performance.now();
  const s = ensureSettings();
  /* Start afresh, so a stopped read doesn't mix in old values. */
  s.motor.fill(undefined);
  s.allAt = new Date();
  s.allComplete = false;
  s.anyAnswer = false;
  stopReading = false;
  showProgress(0);
  let refused = 0;
  try {
    await readBikeSettings(c, s);
    for (let address = 0; address < REGISTER_COUNT; address += BLOCK) {
      if (stopReading) {
        log(`Stopped reading at motor register ${address}`);
        break;
      }
      const count = Math.min(BLOCK, REGISTER_COUNT - address);
      refused += await readMotorRange(c, s, address, count);
      showProgress(address + count);
      if (address === 0) {
        renderRegisterTable();   // show the table filling up
      }
    }
    s.allComplete = !stopReading;
    s.summaryAt = new Date();
    s.summaryComplete = s.allComplete;
  } finally {
    const seconds = (msSince(start) / 1000).toFixed(1);
    const read = s.motor.filter(known).length;
    log(`Read ${read} motor registers in ${seconds} s` + (refused ? `; ${refused} refused` : ''));
    showProgress(null);
    renderSettings();
  }
  return s.allComplete ? 'Read all registers' : 'Stopped reading the registers';
}

function showProgress(done) {
  const bar = $('settings-progress');
  bar.hidden = done === null;
  $('settings-stop').hidden = done === null;
  if (done !== null) {
    bar.max = REGISTER_COUNT;
    bar.value = done;
    $('settings-progress-text').textContent = `${done} of ${REGISTER_COUNT}`;
  } else {
    $('settings-progress-text').textContent = '';
  }
}

/* ---- The summary ---- */

const motorReg = (address) => (settings ? settings.motor[address] : null);
const motorText = (address) => describeRegister(address, motorReg(address));
const known = (raw) => raw !== null && raw !== undefined;
const span = (first, last) => Array.from({ length: last - first + 1 }, (_, i) => first + i);

/* "motor registers 157–172", "motor registers 258, 299 and 363", "bike register 4". */
function sourceText(row) {
  return ['bike', 'motor'].filter((unit) => row[unit]).map((unit) => {
    const list = row[unit];
    const parts = [];
    for (let i = 0; i < list.length; i++) {
      let j = i;
      while (j + 1 < list.length && list[j + 1] === list[j] + 1) {
        j++;
      }
      parts.push(j - i >= 2 ? `${list[i]}–${list[j]}` : list.slice(i, j + 1).join(', '));
      i = j;
    }
    const text = parts.join(', ').replace(/, (\d+)$/, ' and $1');
    return `${unit} register${list.length > 1 ? 's' : ''} ${text}`;
  }).join(', ');
}

/*
 * Each row: a label, where the value lives, how to show it and what it does.
 * value() returns text, or null when it wasn't read.
 */
const SUMMARY = [
  {
    title: 'Speed',
    rows: [
      {
        label: 'Speed limit',
        bike: [4],
        value: () => {
          const limit = settings.bike[4];
          if (!known(limit)) {
            return null;
          }
          return motorReg(11) === 1 ? `${limit} km/h, not enforced (next row)` : `${limit} km/h`;
        },
        about: 'The bike\'s own limit, which the fob and the app set. The motor controller only ' +
               'keeps to it in "torque mode with speed limiting".',
      },
      {
        label: 'Speed regulation',
        motor: [11],
        value: () => (known(motorReg(11)) ? motorText(11) : null),
        about: '"Torque mode with speed limiting" stops assisting at the speed limit: that\'s the ' +
               'standard setting. "Torque" assists at any speed: the speed limit is removed. ' +
               '"Speed" is for throttle bikes.',
      },
      {
        label: 'Field weakening',
        motor: [129],
        value: () => (known(motorReg(129)) ? motorText(129) : null),
        about: 'Extra current that lets the motor turn faster than its voltage otherwise allows, ' +
               'at the cost of efficiency and heat. 0 % as standard; without the speed limit, ' +
               'more of it raises the top speed. Cowboy Untamed advises at most 25 %.',
      },
    ],
  },
  {
    title: 'Assist',
    rows: [
      {
        label: 'Pedal assist gain',
        motor: [179],
        value: () => (known(motorReg(179)) ? formatNumber(registerNumber(179, motorReg(179))) : null),
        about: 'How strongly the motor answers the force on the pedals. Higher gives more ' +
               'assist for the same push.',
      },
      {
        label: 'Ignored pedal torque',
        motor: [181],
        value: () => (known(motorReg(181)) ? motorText(181) : null),
        about: 'Pedal force below this gives no assist, so resting a foot on a pedal does nothing.',
      },
      {
        label: 'Battery current limit',
        motor: [155],
        value: () => (known(motorReg(155)) ? motorText(155) : null),
        about: 'The most the controller draws from the battery, as a share of the rated battery ' +
               'current.',
      },
      {
        label: 'Rated motor current and power',
        motor: [71, 73],
        value: () => (known(motorReg(71)) && known(motorReg(73))
          ? `${motorText(71)}, ${motorText(73)}` : null),
        about: 'The motor\'s nominal ratings. Many other settings are percentages of these.',
      },
      {
        label: 'Power map',
        motor: span(157, 172),
        value: () => powerMap(),
        about: 'How much power the motor may give at each speed, as a share of its rated power ' +
               'and of the speed limit. Cowboy\'s firmware sets this up for its assist curve.',
      },
    ],
  },
  {
    title: 'Torque sensor',
    rows: [
      {
        label: 'Offset',
        motor: [182],
        value: () => (known(motorReg(182)) ? motorText(182) : null),
        about: 'The sensor\'s voltage with nothing on the pedals; the controller subtracts it.',
      },
      {
        label: 'Reading now',
        motor: [270],
        value: () => torqueCheck(),
        about: 'With the pedals at rest this should be within 0.02 V of the offset. A bigger gap ' +
               'means the sensor drifted: then assist starts by itself, or late. The Live tab ' +
               'graphs it against the offset.',
      },
      {
        label: 'Sensor gain',
        motor: [183],
        value: () => (known(motorReg(183)) ? motorText(183) : null),
        about: 'Pedal torque per volt of sensor signal.',
      },
    ],
  },
  {
    title: 'Motor and wheel',
    rows: [
      {
        label: 'Hall interpolation',
        motor: [128],
        value: () => (known(motorReg(128)) ? `${motorText(128)} steps` : null),
        about: 'Hall sensor steps the controller waits for before it estimates the motor\'s ' +
               'position between them. Mostly changes how smoothly the motor starts.',
      },
      {
        label: 'Wheel and gearing',
        motor: [226, 227],
        value: () => (known(motorReg(226)) && known(motorReg(227))
          ? `${motorText(227)} wheel, gear ratio ${formatNumber(registerNumber(226, motorReg(226)))}:1`
          : null),
        about: 'Used to turn motor speed into road speed, so also into the speed limit.',
      },
      {
        label: 'Motor pole pairs',
        motor: [78],
        value: () => (known(motorReg(78)) ? motorText(78) : null),
        about: 'A property of the motor; the controller needs it to drive it.',
      },
    ],
  },
  {
    title: 'Bike',
    rows: [
      {
        label: 'Lights',
        bike: [1],
        value: () => {
          const v = settings.bike[1];
          return known(v) ? ({ 0: 'off', 1: 'on' }[v] || `unknown (${v})`) : null;
        },
        about: 'What Toggle lights reads and writes.',
      },
      {
        label: 'Auto lock',
        bike: [0],
        value: () => (known(settings.bike[0]) ? `${settings.bike[0]} min` : null),
        about: 'How long the bike waits before locking itself, according to Bronco.',
      },
    ],
  },
  {
    title: 'Health',
    rows: [
      {
        label: 'Status',
        motor: [257],
        value: () => (known(motorReg(257)) ? motorText(257) : null),
        about: '"Run" while the bike is on and fine; "Fault" when something stopped it.',
      },
      {
        label: 'Faults now',
        motor: [258, 299, 363],
        value: () => bitsText([258, 299, 363]),
        about: 'Problems that stop the motor.',
      },
      {
        label: 'Warnings now',
        motor: [277, 359],
        value: () => bitsText([277, 359]),
        about: 'Problems the motor works around, often by giving less power.',
      },
      {
        label: 'Last fault',
        motor: [269],
        value: () => (known(motorReg(269)) ? motorText(269) : null),
        about: 'The most recent fault, even if it\'s gone.',
      },
      {
        label: 'Temperatures',
        motor: [259, 261],
        value: () => (known(motorReg(259)) && known(motorReg(261))
          ? `controller ${motorText(259)}, motor ${motorText(261)}` : null),
        about: 'The controller gives less power when either gets too hot.',
      },
      {
        label: 'Battery',
        motor: [265, 267],
        value: () => (known(motorReg(265)) && known(motorReg(267))
          ? `${motorText(265)}, ${motorText(267)}` : null),
        about: 'As the motor controller measures it.',
      },
      {
        label: 'Firmware',
        motor: [256],
        value: () => (known(motorReg(256)) ? motorText(256) : null),
        about: 'The motor controller\'s firmware, not the bike\'s. The register list here is ' +
               'from firmware 6.027, so a few registers may mean something else on this bike.',
      },
      {
        label: 'Settings saved',
        motor: [432],
        value: () => (known(motorReg(432)) ? `${motorText(432)} times` : null),
        about: 'Goes up by one each time the settings are stored, as the speed buttons do.',
      },
    ],
  },
];

function bitsText(addresses) {
  if (!addresses.every((a) => known(motorReg(a)))) {
    return null;
  }
  const set = addresses.flatMap((a) => setBits(a, motorReg(a)));
  return set.length ? set.join(', ') : 'none';
}

function torqueCheck() {
  if (!known(motorReg(270)) || !known(motorReg(182))) {
    return null;
  }
  const now = registerNumber(270, motorReg(270));
  const offset = registerNumber(182, motorReg(182));
  const gap = now - offset;
  const verdict = Math.abs(gap) <= 0.02 ? 'within 0.02 V of the offset'
                                        : 'more than 0.02 V from the offset; was anyone pedalling?';
  return `${formatNumber(now)} V, ${gap >= 0 ? '+' : '−'}${formatNumber(Math.abs(gap))} V: ${verdict}`;
}

/* The power map as a small table node, or null. */
function powerMap() {
  const points = [];
  for (let i = 0; i < 8; i++) {
    const power = motorReg(157 + i);
    const speed = motorReg(165 + i);
    if (!known(power) || !known(speed)) {
      return null;
    }
    points.push([registerNumber(165 + i, speed), registerNumber(157 + i, power)]);
  }
  const fmt = (v) => `${Math.round(v)} %`;
  return el('table', { className: 'mini' },
    el('tr', {}, el('th', { scope: 'row', textContent: 'Speed' }),
       ...points.map(([s]) => el('td', { textContent: fmt(s) }))),
    el('tr', {}, el('th', { scope: 'row', textContent: 'Power' }),
       ...points.map(([, p]) => el('td', { textContent: fmt(p) }))));
}

/* ---- Showing it ---- */

const clock = (date) => date.toLocaleTimeString([], { hour12: false });

function renderSettings() {
  const summary = $('settings-summary');
  summary.replaceChildren();
  renderRegisterTable();
  if (!settings || !settings.summaryAt) {
    return;
  }
  summary.append(el('p', { className: 'hint', textContent:
    `Read at ${clock(settings.summaryAt)}${settings.summaryComplete ? '' : ', partly'}.` }));
  for (const group of SUMMARY) {
    const list = el('dl', { className: 'settings' });
    for (const row of group.rows) {
      const value = row.value();
      list.append(
        el('dt', { textContent: row.label }),
        el('dd', {},
          el('div', { className: value === null ? 'value missing' : 'value' },
             value === null ? 'not read' : value),
          el('div', { className: 'about' }, row.about, ' ',
             el('span', { className: 'source', textContent: sourceText(row) }))));
    }
    summary.append(el('h3', { textContent: group.title }), list);
  }
}

function renderRegisterTable() {
  const filter = $('register-filter').value.trim().toLowerCase();
  const hideEmpty = $('register-hide-zero').checked;
  const rows = [];
  for (let address = 0; address < REGISTER_COUNT; address++) {
    const raw = settings ? settings.motor[address] : undefined;
    const name = registerName(address);
    if (hideEmpty && !raw) {
      continue;
    }
    if (filter && !name.toLowerCase().includes(filter) && String(address) !== filter) {
      continue;
    }
    rows.push(el('tr', {},
      el('td', { className: 'num', textContent: address }),
      el('td', { textContent: name }),
      el('td', { textContent: known(raw) ? describeRegister(address, raw) : '—' }),
      el('td', { className: 'num mono', textContent: !known(raw)
        ? (raw === null ? 'refused' : 'not read')
        : `${raw} · 0x${raw.toString(16).padStart(4, '0')}` })));
  }
  $('register-rows').replaceChildren(...rows);
  $('register-count').textContent = `${rows.length} of ${REGISTER_COUNT}`;

  let when = 'Not read yet; the summary\'s registers are filled in once you press Read settings.';
  if (settings && settings.allAt) {
    const read = settings.motor.filter((v) => v !== undefined).length;
    when = settings.allComplete ? `Read at ${clock(settings.allAt)}.`
      : `Read ${read} of ${REGISTER_COUNT}, from ${clock(settings.allAt)} on.`;
  } else if (settings && settings.summaryAt) {
    when = 'Only the summary\'s registers are read so far.';
  }
  $('register-when').textContent = when;
  $('settings-csv').disabled = !settings;
  $('settings-json').disabled = !settings;
}

function settingsRows() {
  return settings.motor.map((raw, address) => ({
    unit: 'motor', address, name: registerName(address), raw: known(raw) ? raw : null,
    value: known(raw) ? describeRegister(address, raw) : null,
    note: raw === null ? 'refused' : known(raw) ? undefined : 'not read',
  })).concat(Object.entries(settings.bike).map(([address, raw]) => ({
    unit: 'bike', address: Number(address),
    name: { 0: 'auto lock (min)', 1: 'lights', 4: 'speed limit (km/h)' }[address], raw,
    value: known(raw) ? String(raw) : null,
    note: known(raw) ? undefined : 'not read',
  })));
}

function download(name, type, text) {
  const url = URL.createObjectURL(new Blob([text], { type }));
  const a = el('a', { href: url, download: name });
  document.body.append(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

const csvField = (v) => (v === null || v === undefined ? ''
  : /[",\n]/.test(String(v)) ? `"${String(v).replace(/"/g, '""')}"` : String(v));

function stamp(date) {
  return date.toISOString().slice(0, 19).replace(/[:T]/g, '-');
}

function readButton(run) {
  return task(async () => {
    const c = await ensureConnected();
    render();
    setStatus('Reading the settings…', 'working');
    setStatus(await run(c), 'ok');
  });
}

$('settings-read').onclick = readButton(refreshSettings);
$('registers-read').onclick = readButton(readAllRegisters);
$('settings-stop').onclick = () => {
  stopReading = true;
};
$('register-filter').oninput = renderRegisterTable;
$('register-hide-zero').onchange = renderRegisterTable;
$('settings-json').onclick = () => download(`cowboy-settings-${stamp(new Date())}.json`,
  'application/json', JSON.stringify({
    summaryReadAt: settings.summaryAt, allRegistersReadAt: settings.allAt,
    allRegistersComplete: settings.allComplete, registers: settingsRows(),
  }, null, 2));
$('settings-csv').onclick = () => download(`cowboy-settings-${stamp(new Date())}.csv`, 'text/csv',
  ['unit,address,name,raw,value,note', ...settingsRows().map((r) =>
    [r.unit, r.address, r.name, r.raw, r.value, r.note].map(csvField).join(','))].join('\n'));
$('settings-dictionary').href = DICTIONARY_URL;

renderHooks.push((usable) => {
  $('settings-read').disabled = !usable;
  $('settings-read').textContent = settings && settings.summaryAt ? 'Refresh' : 'Read settings';
  $('registers-read').disabled = !usable;
});
renderRegisterTable();
