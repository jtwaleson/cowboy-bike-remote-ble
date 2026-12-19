'use strict';

/*
 * Connecting to the bike and doing what the fob does. The bike's services are
 * in sketch_esp32_cowboy.ino. The registers behind its UART come from Bronco
 * (https://github.com/runerune/BroncoUnleashed) and ASI's parameter dictionary
 * (see asi_registers.js).
 *
 * Web Bluetooth has no way to ask for pairing or to hand over a passkey.
 * The operating system pairs by itself when the bike refuses a request on an
 * unencrypted link, and asks the user for the passkey. See secure().
 */

const BIKE_SERVICE = 'c0b0a000-18eb-499d-b266-2f2910744274';
const ON_OFF = 'c0b0a001-18eb-499d-b266-2f2910744274';
const DASHBOARD = 'c0b0a00a-18eb-499d-b266-2f2910744274';
const UART_SERVICE = '6e400001-b5a3-f393-e0a9-e50e24dcca9e';
const UART_WRITE = '6e400002-b5a3-f393-e0a9-e50e24dcca9e';
const UART_NOTIFY = '6e400003-b5a3-f393-e0a9-e50e24dcca9e';

/* The Modbus units behind the UART. */
const MOTOR = 1;   // the ASI BAC motor controller
const BIKE = 10;   // the bike's own controller: lights, speed limit, auto lock

const ACTIONS = {
  on: { doing: 'Turning on', run: (c) => setOnOff(c, 1) },
  off: { doing: 'Turning off', run: (c) => setOnOff(c, 0) },
  lights: { doing: 'Toggling the lights', run: toggleLights },
  speed25: { doing: 'Setting the speed limit', run: (c) => setSpeedLimit(c, 25) },
  nolimit: {
    doing: 'Removing the speed limit',
    confirm: 'Remove the speed limit, and set field weakening to 15 %?\n\nWith field weakening ' +
             'the bike goes faster than about 29 km/h, and draws more current at speed. ' +
             'The motor controller keeps this until you press ' +
             '"Speed limit 25 km/h". Above 25 km/h the bike is no longer a legal pedelec in ' +
             'the EU, and Cowboy voids the warranty of bikes changed like this.',
    run: removeSpeedLimit,
  },
};

let device = null;    // the chosen bike
let chars = null;     // its characteristics, while connected and subscribed
let busy = false;
let connectedAt = 0;  // performance.now() when the link came up

/* settings.js and live.js hook in here. */
const renderHooks = [];
const disconnectHooks = [];

const $ = (id) => document.getElementById(id);
const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));
const hex = (bytes) => Array.from(bytes, (b) => b.toString(16).padStart(2, '0')).join(' ');
const bytesOf = (view) => new Uint8Array(view.buffer, view.byteOffset, view.byteLength).slice();
const bikeName = (d) => d.name || `unnamed device (${d.id})`;
const msSince = (start) => Math.round(performance.now() - start);
const toSigned = (raw) => (raw >= 0x8000 ? raw - 0x10000 : raw);

/* To the page and the console. */
function log(message) {
  const time = new Date().toLocaleTimeString([], { hour12: false });
  const el = $('log');
  el.textContent += `${time}  ${message}\n`;
  el.scrollTop = el.scrollHeight;
  console.log(`[cowboy] ${message}`);
}

/* Details for the console only. */
function trace(...args) {
  console.log('[cowboy]', ...args);
}

/* Runs one Bluetooth step and puts how it went, and how long it took, in the console. */
async function step(name, fn) {
  const start = performance.now();
  try {
    const result = await fn();
    trace(`${name}: ok, ${msSince(start)} ms`);
    return result;
  } catch (err) {
    console.error(`[cowboy] ${name}: failed after ${msSince(start)} ms: ${err.name}: ${err.message}`,
                  err);
    throw err;
  }
}

const onLinux = /Linux/.test(navigator.userAgent) && !/Android/.test(navigator.userAgent);
const pairFirst = onLinux
  ? 'Pair the bike with bluetoothctl first (see the README), then connect again.'
  : 'Pair the bike in your system\'s Bluetooth settings first, then connect again.';

/* A best guess at what went wrong, from Chrome's error messages and ours. */
function explain(err) {
  const text = `${err.name}: ${err.message}`;
  if (/motor controller didn't answer/i.test(text)) {
    return 'The motor controller only answers while the bike is on. Press Turn on first.';
  }
  if (/optionalServices|blocklist|not allowed to access/i.test(text)) {
    return 'Chrome only lets the page use the services it named when you chose the device. ' +
           'Choose the bike again.';
  }
  if (/not paired|authori[sz]|authenticat|insufficient|encrypt|not permitted/i.test(text)) {
    return `The bike wants a paired link, and pairing didn't happen or failed. ${pairFirst}`;
  }
  if (/no longer in range|disconnected|connection attempt|no answer/i.test(text)) {
    return 'The Bluetooth link failed or dropped. Is the bike in range, and not connected to ' +
           'the Cowboy app on your phone? It may only take one connection.';
  }
  if (/already in progress/i.test(text)) {
    return 'Two things talked to the bike at once. Try again.';
  }
  if (/unknown/i.test(text) && onLinux) {
    return 'BlueZ, Linux\'s Bluetooth service, returned an error Chrome doesn\'t recognise. Most ' +
           'likely the bike refused because the link isn\'t paired, and nothing asked you for the ' +
           `passkey. ${pairFirst} To see what the bike really answered, run \`sudo btmon\` while ` +
           'connecting and look for "Error Response" and "SMP".';
  }
  if (/unknown/i.test(text)) {
    return 'Chrome only got a generic failure. Most likely the bike refused because the link ' +
           `isn't paired. ${pairFirst} chrome://bluetooth-internals shows Chrome's side.`;
  }
  return '';
}

function logFailure(what, err) {
  log(`${what}: ${err.message}`);
  const hint = explain(err);
  if (hint) {
    log(`Possible reason: ${hint}`);
  }
}

function setStatus(text, state) {
  $('status').textContent = text;
  $('dot').dataset.state = state;
}

function render() {
  const usable = Boolean(navigator.bluetooth) && !busy;
  $('bike').textContent = device ? `Bike: ${bikeName(device)}` : 'No bike chosen yet';
  $('connect').textContent = device ? 'Connect' : 'Choose bike';
  $('connect').hidden = Boolean(chars);
  $('connect').disabled = !usable;
  $('disconnect').hidden = !chars;
  $('choose').hidden = !device;
  $('choose').disabled = !usable;
  for (const button of document.querySelectorAll('[data-action]')) {
    button.disabled = !usable;
  }
  for (const hook of renderHooks) {
    hook(usable);
  }
}

/* CRC-16/Modbus, as in src/main.c. Over a whole frame, checksum included, it is 0. */
function crc16(bytes) {
  let crc = 0xffff;
  for (const b of bytes) {
    crc ^= b;
    for (let i = 0; i < 8; i++) {
      crc = crc & 1 ? (crc >>> 1) ^ 0xa001 : crc >>> 1;
    }
  }
  return crc;
}

/* ---- Choosing and connecting ---- */

function useDevice(d) {
  if (device === d) {
    return;
  }
  if (device) {
    device.removeEventListener('gattserverdisconnected', onDisconnected);
    if (device.gatt.connected) {
      device.gatt.disconnect();
    }
  }
  device = d;
  chars = null;
  device.addEventListener('gattserverdisconnected', onDisconnected);
}

async function chooseBike() {
  if (!navigator.bluetooth) {
    throw new Error('This browser has no Web Bluetooth');
  }
  /*
   * We don't know what the bike advertises, so list everything nearby. The
   * services must be named here or the page isn't allowed to use them.
   */
  const picked = await navigator.bluetooth.requestDevice({
    acceptAllDevices: true,
    optionalServices: [BIKE_SERVICE, UART_SERVICE],
  });
  log(`Chose ${bikeName(picked)}`);
  useDevice(picked);
}

/* Chrome can remember the bike between visits, if it supports getDevices(). */
async function restoreBike() {
  if (!navigator.bluetooth.getDevices) {
    return;
  }
  try {
    const known = await navigator.bluetooth.getDevices();
    if (known.length && !device) {
      useDevice(known[0]);
      log(`Remembered ${bikeName(known[0])}`);
      render();
    }
  } catch (err) {
    log(`Couldn't list remembered devices: ${err.message}`);
  }
}

function withTimeout(promise, ms, message) {
  let timer;
  const timeout = new Promise((_, reject) => {
    timer = setTimeout(() => reject(new Error(message)), ms);
  });
  return Promise.race([promise, timeout]).finally(() => clearTimeout(timer));
}

async function connect() {
  const d = device;

  setStatus('Connecting…', 'working');
  log(`Connecting to ${bikeName(d)}`);
  trace('device', { name: d.name, id: d.id });
  try {
    const server = await step('connect', () => withTimeout(
      d.gatt.connect(), 15000, 'No answer from the bike. Is it in range?'));
    connectedAt = performance.now();
    let bike, uart;
    try {
      bike = await step('find the on/off service', () => server.getPrimaryService(BIKE_SERVICE));
      uart = await step('find the UART service', () => server.getPrimaryService(UART_SERVICE));
    } catch (err) {
      throw new Error(`This doesn't look like a Cowboy (${err.message}). Choose another device.`);
    }
    const c = await step('find the characteristics', async () => ({
      onOff: await bike.getCharacteristic(ON_OFF),
      dashboard: await bike.getCharacteristic(DASHBOARD).catch(() => null),
      uartWrite: await uart.getCharacteristic(UART_WRITE),
      uartNotify: await uart.getCharacteristic(UART_NOTIFY),
    }));
    log(`on/off can ${properties(c.onOff)}; uart can ${properties(c.uartWrite)}`);
    await describe([bike, uart]);
    c.uartNotify.addEventListener('characteristicvaluechanged', onNotify);

    setStatus('Pairing… type the passkey if you are asked', 'working');
    await secure(c);
    chars = c;
    log('Ready');
    setStatus('Connected', 'ok');
  } catch (err) {
    if (d.gatt.connected) {
      d.gatt.disconnect();
    }
    throw err;
  }
}

function properties(characteristic) {
  const names = ['read', 'write', 'writeWithoutResponse', 'notify', 'indicate',
                 'authenticatedSignedWrites', 'reliableWrite'];
  return names.filter((name) => characteristic.properties[name]).join(', ') || 'nothing';
}

/* 0x2902 for a standard UUID, the whole thing for a custom one. */
function shortUuid(uuid) {
  const base = '-0000-1000-8000-00805f9b34fb';
  return uuid.endsWith(base) && uuid.startsWith('0000') ? `0x${uuid.slice(4, 8)}` : uuid;
}

/* Everything the page may see of the bike, as a table in the console. */
async function describe(services) {
  const rows = [];
  for (const service of services) {
    let list;
    try {
      list = await service.getCharacteristics();
    } catch (err) {
      trace(`Couldn't list the characteristics of ${service.uuid}: ${err.message}`);
      continue;
    }
    for (const ch of list) {
      let descriptors;
      try {
        descriptors = (await ch.getDescriptors()).map((d) => shortUuid(d.uuid)).join(', ');
      } catch (err) {
        descriptors = `none (${err.name})`;
      }
      rows.push({ service: service.uuid, characteristic: ch.uuid,
                  properties: properties(ch), descriptors });
    }
  }
  trace('What the page can see of the bike:');
  console.table(rows);
}

/*
 * Get the link encrypted, and subscribe: the bike only listens to UART
 * commands while we're subscribed (see subscribe() in src/main.c).
 *
 * The firmware asks for security itself; a page can't. It needs a request that
 * the bike answers with "insufficient authentication": the OS then pairs, asks
 * for the passkey and repeats the request. Commands are no good for this, as a
 * write without response that the bike refuses is just dropped. So read the
 * on/off state, if the bike lets us, and then write the subscription, which
 * both get an answer.
 */
async function secure(c) {
  const start = performance.now();
  if (c.onOff.properties.read) {
    try {
      const value = await step('read on/off', () => c.onOff.readValue());
      log(`on/off reads ${hex(bytesOf(value))}`);
    } catch (err) {
      logFailure('Reading on/off failed', err);
    }
  } else {
    trace('on/off is not readable, so only subscribing can make the OS pair');
  }
  try {
    await step('subscribe to the UART', () => c.uartNotify.startNotifications());
  } catch (err) {
    throw new Error(`Couldn't subscribe to the bike (${err.message})`);
  }

  /* Typing a passkey takes longer than this. */
  const took = msSince(start);
  if (took < 2000) {
    console.info('[cowboy] No passkey was asked for: reading and subscribing worked straight ' +
                 `away (${took} ms). Either this device is already paired with the bike, or ` +
                 'the bike allows them without pairing. If the bike ignores commands, it ' +
                 `probably wants a paired link. ${pairFirst}`);
  } else {
    trace(`Reading and subscribing took ${took} ms, long enough for a passkey prompt`);
  }
}

async function ensureConnected() {
  if (!device) {
    await chooseBike();
  }
  if (!chars) {
    await connect();
  }
  return chars;
}

function onDisconnected() {
  chars = null;
  failPending(new Error('The bike disconnected'));
  rx = [];
  log(connectedAt ? `Disconnected after ${(msSince(connectedAt) / 1000).toFixed(1)} s`
                  : 'Disconnected');
  connectedAt = 0;
  for (const hook of disconnectHooks) {
    hook();
  }
  if (!busy) {
    setStatus('Not connected', 'idle');
  }
  render();
}

/* ---- Talking to the bike ---- */

/*
 * Some systems run one Bluetooth operation at a time per device, and the UART
 * takes one request at a time anyway, so everything that talks to the bike
 * queues up here. Never call exclusive() from inside an exclusive() function.
 */
let gattQueue = Promise.resolve();

function exclusive(fn) {
  const result = gattQueue.then(fn, fn);
  gattQueue = result.catch(() => {});
  return result;
}

/*
 * The firmware writes without response. Where the bike allows it, write with
 * response instead: then a refused write is reported, and makes the OS pair.
 */
function write(characteristic, label, bytes, quiet = false) {
  const data = Uint8Array.from(bytes);
  const withResponse = Boolean(characteristic.properties.write);
  const send = () => (withResponse ? characteristic.writeValueWithResponse(data)
                                   : characteristic.writeValueWithoutResponse(data));
  if (quiet) {
    return send();
  }
  log(`→ ${label}: ${hex(data)}`);
  return step(`write ${label} with${withResponse ? '' : 'out'} response`, send);
}

async function setOnOff(c, value) {
  await exclusive(() => write(c.onOff, 'on/off', [value]));
  return value ? 'Turned the bike on' : 'Turned the bike off';
}

/*
 * The UART carries Modbus RTU frames: unit, function, data, CRC (low byte
 * first). Function 3 reads registers, 16 writes them. Answers come back as
 * notifications, and a long one may be split over several.
 */

/* The unit didn't answer in time. */
class NoAnswer extends Error {}
/* The unit answered, but not with what we asked for. */
class ModbusError extends Error {}

let rx = [];          // received bytes that aren't a whole frame yet
let pending = null;   // the request waiting for its answer

function unitName(unit) {
  return { [MOTOR]: 'The motor controller', [BIKE]: 'The bike\'s controller' }[unit] ||
         `Unit ${unit}`;
}

function onNotify(event) {
  const data = bytesOf(event.target.value);
  if (!pending || !pending.quiet) {
    log(`← ${hex(data)}`);
  }
  rx.push(...data);
  takeFrames();
}

/* The length of the frame at the start of buf, 0 if we can't tell yet, -1 if it makes no sense. */
function frameLength(buf) {
  if (buf.length < 2) {
    return 0;
  }
  const fn = buf[1];
  if (fn & 0x80) {
    return 5;                                   // exception: unit, fn, code, CRC
  }
  if (fn === 3 || fn === 4) {
    return buf.length < 3 ? 0 : 5 + buf[2];     // unit, fn, byte count, data, CRC
  }
  if (fn === 6 || fn === 16) {
    return 8;                                   // unit, fn, register, value or count, CRC
  }
  return -1;
}

function takeFrames() {
  for (;;) {
    const length = frameLength(rx);
    if (length < 0) {
      trace(`Can't make sense of ${hex(rx)} from the bike, dropping it`);
      rx = [];
      return;
    }
    if (length === 0 || rx.length < length) {
      return;
    }
    const frame = Uint8Array.from(rx.slice(0, length));
    rx = rx.slice(length);
    if (crc16(frame) !== 0) {
      trace(`Checksum doesn't match in ${hex(frame)}; using it anyway`);
    }
    onFrame(frame);
  }
}

function onFrame(frame) {
  const p = pending;
  if (!p || frame[0] !== p.unit || (frame[1] & 0x7f) !== p.fn) {
    trace(`An answer nobody asked for: ${hex(frame)}`);
    return;
  }
  pending = null;
  clearTimeout(p.timer);
  if (frame[1] & 0x80) {
    p.reject(new ModbusError(`${unitName(p.unit)} refused the request (Modbus exception ` +
                             `${frame[2]})`));
  } else {
    p.resolve(frame);
  }
}

function failPending(err) {
  if (pending) {
    clearTimeout(pending.timer);
    pending.reject(err);
    pending = null;
  }
}

/* Sends one request (without CRC) and resolves with the answer frame. */
function transact(c, request, { timeout = 1500, quiet = false } = {}) {
  return exclusive(async () => {
    rx = [];
    const answer = new Promise((resolve, reject) => {
      pending = {
        unit: request[0], fn: request[1], quiet, resolve, reject,
        timer: setTimeout(() => {
          pending = null;
          reject(new NoAnswer(`${unitName(request[0])} didn't answer`));
        }, timeout),
      };
    });
    answer.catch(() => {});   // handled below; this only stops "unhandled rejection" noise
    const crc = crc16(request);
    try {
      await write(c.uartWrite, 'uart', [...request, crc & 0xff, crc >>> 8], quiet);
    } catch (err) {
      failPending(err);
      throw err;
    }
    return answer;
  });
}

async function readRegisters(c, unit, address, count = 1, options = {}) {
  const frame = await transact(c, [unit, 3, address >> 8, address & 0xff, 0, count], options);
  if (frame[2] !== count * 2) {
    const err = new ModbusError(`Asked ${unitName(unit).toLowerCase()} for ${count} registers ` +
                                `at ${address}, got ${frame[2] / 2}`);
    err.short = true;
    throw err;
  }
  return Array.from({ length: count }, (_, i) => (frame[3 + 2 * i] << 8) | frame[4 + 2 * i]);
}

/* Resolves true when the unit confirmed the write, false when it didn't answer. */
async function writeRegister(c, unit, address, value, options = {}) {
  const request = [unit, 16, address >> 8, address & 0xff, 0, 1, 2, value >> 8, value & 0xff];
  try {
    const frame = await transact(c, request, { timeout: 1000, ...options });
    if (((frame[2] << 8) | frame[3]) !== address) {
      trace(`Wrote register ${address}, but the answer is about ${(frame[2] << 8) | frame[3]}`);
    }
    return true;
  } catch (err) {
    if (err instanceof NoAnswer) {
      log(`${unitName(unit)} didn't confirm writing ${value} to register ${address}`);
      return false;
    }
    throw err;
  }
}

/*
 * Reads count registers from address on: all in one request while the bike
 * passes those on, else one by one. A register the unit refuses comes back as
 * null. Throws NoAnswer when the unit isn't there (the motor controller is off
 * while the bike is).
 */
let blockReads = true;

async function readRange(c, unit, address, count, options = {}) {
  if (count > 1 && blockReads) {
    try {
      return await readRegisters(c, unit, address, count, options);
    } catch (err) {
      if (!(err instanceof NoAnswer || err instanceof ModbusError)) {
        throw err;
      }
      let failed = err;
      if (err instanceof NoAnswer) {
        /* Gone, or can't take several at once? One register tells. If that
         * works, try them all again: the unit may only just have woken up. */
        try {
          await readRegisters(c, unit, address, 1, options);
        } catch (single) {
          if (single instanceof NoAnswer) {
            throw single;
          }
        }
        try {
          return await readRegisters(c, unit, address, count, options);
        } catch (again) {
          if (!(again instanceof NoAnswer || again instanceof ModbusError)) {
            throw again;
          }
          failed = again;
        }
      }
      /* A refused block may just hold one register the unit doesn't have. */
      if (failed instanceof NoAnswer || failed.short) {
        blockReads = false;
        log('The bike doesn\'t pass on requests for several registers; reading them one by one');
      }
    }
  }
  /* One register that gets no answer counts as refused, unless none answer at all. */
  const values = [];
  let silent = 0;
  let answered = 0;
  for (let i = 0; i < count; i++) {
    try {
      [values[i]] = await readRegisters(c, unit, address + i, 1, options);
      silent = 0;
      answered++;
    } catch (err) {
      if (err instanceof ModbusError) {
        values[i] = null;
        answered++;
        continue;
      }
      if (err instanceof NoAnswer && ++silent < 3 && (answered || i < count - 1)) {
        values[i] = null;
        continue;
      }
      throw err;
    }
  }
  return values;
}

/* ---- What the buttons do ---- */

async function toggleLights(c) {
  let state = null;
  try {
    [state] = await readRegisters(c, BIKE, 1, 1, { timeout: 3000 });
  } catch (err) {
    if (!(err instanceof NoAnswer || err instanceof ModbusError)) {
      throw err;
    }
    log(`Couldn't read the lights (${err.message})`);
  }
  await sleep(300);
  /* Anything other than a clear "on" means we turn them on, as the fob does. */
  const on = state === 1;
  await writeRegister(c, BIKE, 1, on ? 0 : 1);
  return on ? 'Turned the lights off' : 'Turned the lights on';
}

/* Reads the motor registers back, so we only store what arrived. */
async function checkMotor(c, expected) {
  for (const [address, want] of Object.entries(expected)) {
    let got;
    try {
      [got] = await readRegisters(c, MOTOR, Number(address), 1);
    } catch (err) {
      if (err instanceof NoAnswer) {
        throw new Error('The motor controller didn\'t answer, so nothing was saved. Is the ' +
                        'bike on?');
      }
      throw err;
    }
    if (got !== want) {
      throw new Error(`Motor register ${address} reads ${got} instead of ${want}, so nothing ` +
                      'was saved');
    }
  }
}

/* 0x7FFF in register 511 makes the motor controller store its settings in flash. */
async function saveMotorSettings(c) {
  await sleep(300);
  await writeRegister(c, MOTOR, 511, 0x7fff, { timeout: 3000 });
  await sleep(300);
  await writeRegister(c, MOTOR, 511, 0);
}

/* What the fob's trunk + lock does: limit, torque mode with that limit, no field weakening. */
async function setSpeedLimit(c, kmh) {
  await writeRegister(c, BIKE, 4, kmh);
  await sleep(300);
  await writeRegister(c, MOTOR, 11, 2);     // speed regulator mode: torque with speed limiting
  await sleep(300);
  await writeRegister(c, MOTOR, 129, 0);    // maximum field weakening current: 0%
  await sleep(300);
  await checkMotor(c, { 11: 2, 129: 0 });
  await saveMotorSettings(c);
  return `Set the speed limit to ${kmh} km/h`;
}

/* Field weakening that Remove speed limit sets, in % of the rated motor current. */
const FIELD_WEAKENING = 15;

/*
 * Torque mode without speed limiting, as Bronco and Cowboy Untamed do it, and
 * field weakening for a higher top speed. Stores them only when something
 * changes, as every store wears the motor controller's flash.
 */
async function removeSpeedLimit(c) {
  const want = {
    11: 1,                                          // speed regulator mode: torque
    129: Math.round(FIELD_WEAKENING * 40.96),       // maximum field weakening current: 40.96 per %
  };
  let changed = false;
  for (const [address, value] of Object.entries(want)) {
    const [now] = await readRegisters(c, MOTOR, Number(address), 1).catch((err) => {
      if (err instanceof NoAnswer) {
        throw new Error('The motor controller didn\'t answer, so nothing was saved. Is the ' +
                        'bike on?');
      }
      throw err;
    });
    if (now !== value) {
      await writeRegister(c, MOTOR, Number(address), value);
      await sleep(300);
      changed = true;
    }
  }
  if (!changed) {
    log(`The speed limit was already off, and field weakening already ${FIELD_WEAKENING} %`);
    return `Speed limit already removed, field weakening already ${FIELD_WEAKENING} %`;
  }
  await checkMotor(c, want);
  await saveMotorSettings(c);
  return `Removed the speed limit, and set field weakening to ${FIELD_WEAKENING} %`;
}

/* ---- Buttons ---- */

function showError(err) {
  if (err.name === 'NotFoundError' && /cancel/i.test(err.message)) {
    log('No device chosen');
    setStatus(chars ? 'Connected' : 'Not connected', chars ? 'ok' : 'idle');
    return;
  }
  console.error('[cowboy]', err);
  logFailure('Error', err);
  setStatus(err.message, 'error');
}

/* One thing at a time. Runs fn straight away, so that requestDevice() still
 * counts as a response to the click. */
function task(fn) {
  return async () => {
    if (busy) {
      return;
    }
    busy = true;
    render();
    try {
      await fn();
    } catch (err) {
      showError(err);
    } finally {
      busy = false;
      render();
    }
  };
}

$('connect').onclick = task(ensureConnected);
$('choose').onclick = task(async () => {
  await chooseBike();
  render();
  await connect();
});
$('disconnect').onclick = () => device && device.gatt.disconnect();

for (const button of document.querySelectorAll('[data-action]')) {
  const action = ACTIONS[button.dataset.action];
  button.onclick = task(async () => {
    const c = await ensureConnected();
    render();
    if (action.confirm && !window.confirm(action.confirm)) {
      log('Cancelled');
      setStatus('Connected', 'ok');
      return;
    }
    setStatus(`${action.doing}…`, 'working');
    setStatus(await action.run(c), 'ok');
  });
}

/* Let go of the bike when the page goes away, so the phone app can use it. */
document.addEventListener('visibilitychange', () => {
  if (document.visibilityState === 'hidden' && chars && !busy) {
    log('Page hidden, disconnecting');
    device.gatt.disconnect();
  }
});

/* What the console needs to tell whether the browser is the problem. */
function logEnvironment() {
  trace('page', {
    url: location.href,
    secureContext: window.isSecureContext,
    inFrame: window.self !== window.top,
    webBluetooth: Boolean(navigator.bluetooth),
    getDevices: Boolean(navigator.bluetooth && navigator.bluetooth.getDevices),
    userAgent: navigator.userAgent,
  });
  if (window.isSecureContext) {
    trace('Secure context: Bluetooth is allowed here (plain http is fine on localhost)');
  } else {
    console.warn('[cowboy] Not a secure context, so the browser hides Bluetooth. Open the page ' +
                 'over https:// or from localhost.');
  }
}

function init() {
  const warning = $('warning');
  warning.hidden = true;
  logEnvironment();
  if (!navigator.bluetooth) {
    warning.textContent = window.isSecureContext
      ? 'This browser has no Web Bluetooth. Use Chrome or Edge on Android, Windows, macOS, '
        + 'ChromeOS or Linux, or the Bluefy browser on an iPhone.'
      : 'Bluetooth only works on secure pages: open this page over https:// or from localhost.';
    warning.hidden = false;
  } else {
    if (navigator.bluetooth.getAvailability) {
      navigator.bluetooth.getAvailability().then((available) => {
        trace(`Bluetooth adapter available: ${available}`);
        if (!available) {
          warning.textContent = 'Bluetooth is off, or this device has no Bluetooth.';
          warning.hidden = false;
        }
      }, () => {});
    }
    restoreBike();
  }
  render();
}
