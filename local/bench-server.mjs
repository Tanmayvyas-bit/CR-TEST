#!/usr/bin/env node
/**
 * DTMS bench server — a stand-in for the real backend's device endpoints.
 *
 * Why this exists: when a device will not sync, you need to know whether
 * the firmware is talking correctly or the backend is misconfigured. This
 * answers the first question with nothing else running. No MongoDB, no
 * Express, no npm install: Node built-ins only.
 *
 * It implements exactly the endpoints a DTMS touches, with the same
 * semantics as website/backend/server.js, and prints every payload it
 * receives along with a neutral-current cross-check so you can tell from
 * the console whether the CTs are wired correctly.
 *
 *   POST /api/data                           telemetry, returns a command
 *   POST /api/heartbeat                      liveness
 *   GET  /api/commands/:deviceId             command poll
 *   POST /api/iot/firmware/check             OTA manifest
 *   POST /api/iot/firmware/status            OTA progress reports
 *   GET  /api/iot/firmware/download/:version OTA payload, range capable
 *
 * Usage:
 *   node bench-server.mjs
 *   node bench-server.mjs --port 5000 --firmware ../build/dtms.ino.bin
 *
 * Type a command name at the prompt to queue it for the next poll:
 *   ota, restart, reset_energy
 */

import http from 'node:http';
import fs from 'node:fs';
import crypto from 'node:crypto';
import readline from 'node:readline';
import { parseArgs } from 'node:util';

const { values: opt } = parseArgs({
  options: {
    port: { type: 'string', default: '5000' },
    'api-key': { type: 'string', default: 'cms-device-key-default' },
    firmware: { type: 'string' },
    'firmware-version': { type: 'string', default: '3.0.1' },
    'block-log': { type: 'boolean', default: false },
    help: { type: 'boolean', default: false },
  },
});

if (opt.help) {
  console.log(`DTMS bench server

  --port <n>                 listen port (default 5000)
  --api-key <key>            expected device key (default cms-device-key-default)
  --firmware <path>          .bin to offer over OTA
  --firmware-version <v>     version to advertise for it (default 3.0.1)
  --block-log                log every OTA range request
`);
  process.exit(0);
}

const PORT = Number(opt.port);
const API_KEY = opt['api-key'];

// ---------------------------------------------------------------------
// Firmware, if one was supplied
// ---------------------------------------------------------------------
let firmware = null;

function loadFirmware() {
  if (!opt.firmware) return;
  try {
    const binary = fs.readFileSync(opt.firmware);
    firmware = {
      version: opt['firmware-version'],
      binary,
      size: binary.length,
      sha256: crypto.createHash('sha256').update(binary).digest('hex'),
    };
    console.log(
      `firmware  v${firmware.version}  ${(firmware.size / 1024).toFixed(1)} KB  ` +
        `sha256 ${firmware.sha256.slice(0, 16)}...`
    );
  } catch (err) {
    console.error(`could not read ${opt.firmware}: ${err.message}`);
    process.exit(1);
  }
}

// ---------------------------------------------------------------------
// State
// ---------------------------------------------------------------------
const queuedCommands = []; // { type, params }
const devices = new Map(); // deviceId -> { samples, lastSeen, fw, rat }

let totalSamples = 0;
let rejected = 0;

// ---------------------------------------------------------------------
// Neutral-current cross-check
//
// Same formula the firmware uses. For a 3-phase 4-wire system with
// similar power factor across phases, the neutral carries the phasor sum
// of the three phase currents:
//
//   I_N = sqrt(Ir^2 + Iy^2 + Ib^2 - Ir*Iy - Iy*Ib - Ib*Ir)
//
// Printing measured against expected makes a miswired or mis-scaled
// neutral CT obvious from the console on the first sample, instead of
// after a day of collecting data that looks fine.
// ---------------------------------------------------------------------
function expectedNeutral(ir, iy, ib) {
  const d = ir * ir + iy * iy + ib * ib - ir * iy - iy * ib - ib * ir;
  return d <= 0 ? 0 : Math.sqrt(d);
}

const PLAUSIBLE = {
  v: [80, 300],
  i: [0, 2000],
  f: [45, 55],
  pf: [0, 1],
};

function describeSample(d) {
  const num = (x) => (typeof x === 'number' && Number.isFinite(x) ? x : null);

  const v = [num(d.v1), num(d.v2), num(d.v3)];
  const i = [num(d.i1), num(d.i2), num(d.i3)];
  const pf = [num(d.pf1), num(d.pf2), num(d.pf3)];
  const inMeasured = num(d.i_n);

  const problems = [];
  const names = ['R', 'Y', 'B'];

  for (let k = 0; k < 3; k++) {
    if (v[k] === null || i[k] === null) {
      problems.push(`${names[k]}: missing v/i`);
      continue;
    }
    if (v[k] < PLAUSIBLE.v[0] || v[k] > PLAUSIBLE.v[1])
      problems.push(`${names[k]}: V=${v[k]} out of range`);
    if (i[k] < PLAUSIBLE.i[0] || i[k] > PLAUSIBLE.i[1])
      problems.push(`${names[k]}: I=${i[k]} out of range`);
    if (pf[k] !== null && (pf[k] < PLAUSIBLE.pf[0] || pf[k] > PLAUSIBLE.pf[1]))
      problems.push(`${names[k]}: pf=${pf[k]} out of range`);
  }

  if (inMeasured === null) problems.push('i_n missing');

  let line =
    `R ${fmt(v[0], 1)}V ${fmt(i[0], 2)}A  ` +
    `Y ${fmt(v[1], 1)}V ${fmt(i[1], 2)}A  ` +
    `B ${fmt(v[2], 1)}V ${fmt(i[2], 2)}A  ` +
    `N ${fmt(inMeasured, 2)}A`;

  if (i.every((x) => x !== null) && inMeasured !== null) {
    const exp = expectedNeutral(i[0], i[1], i[2]);
    const div = Math.abs(inMeasured - exp);
    line += `  (expected ${exp.toFixed(2)}A`;

    // Only meaningful once there is enough load for the comparison to
    // mean anything; below a few amps the CT dead band dominates.
    if (exp > 5 && div > 0.5 * exp) {
      line += `, OFF BY ${div.toFixed(2)}A)`;
      problems.push(
        `neutral disagrees with phase currents by ${div.toFixed(1)}A — ` +
          `check the neutral CT: polarity, open secondary, wrong channel, wrong ratio`
      );
    } else {
      line += `, delta ${div.toFixed(2)}A)`;
    }
  }

  return { line, problems };
}

function fmt(x, dp) {
  return x === null ? '--'.padStart(dp + 4) : x.toFixed(dp).padStart(dp + 4);
}

// ---------------------------------------------------------------------
// HTTP plumbing
// ---------------------------------------------------------------------
function readBody(req) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    req.on('data', (c) => {
      size += c.length;
      if (size > 5 * 1024 * 1024) {
        reject(new Error('body too large'));
        req.destroy();
        return;
      }
      chunks.push(c);
    });
    req.on('end', () => resolve(Buffer.concat(chunks).toString('utf8')));
    req.on('error', reject);
  });
}

function sendJson(res, obj, status = 200) {
  const body = JSON.stringify(obj);
  res.writeHead(status, {
    'Content-Type': 'application/json',
    'Content-Length': Buffer.byteLength(body),
  });
  res.end(body);
}

function keyOk(url) {
  // The real backend accepts the key in either the x-api-key header or
  // an api_key query parameter; the firmware uses the query parameter.
  return url.searchParams.get('api_key') === API_KEY;
}

function stamp() {
  return new Date().toISOString().slice(11, 23);
}

// ---------------------------------------------------------------------
// Handlers
// ---------------------------------------------------------------------
async function handleData(req, res, url) {
  if (!keyOk(url)) {
    console.log(`${stamp()}  401  /api/data  bad or missing api_key`);
    return sendJson(res, { error: 'Invalid API key' }, 401);
  }

  const raw = await readBody(req);
  let d;
  try {
    d = JSON.parse(raw);
  } catch {
    rejected++;
    console.log(`${stamp()}  400  /api/data  unparseable JSON:`);
    console.log(`        ${raw.slice(0, 300)}`);
    return sendJson(res, { error: 'Invalid JSON' }, 400);
  }

  const id = d.device_id || 'unknown';
  const dev = devices.get(id) || { samples: 0, fw: d.fw_version };
  dev.samples++;
  dev.lastSeen = Date.now();
  dev.fw = d.fw_version || dev.fw;
  devices.set(id, dev);
  totalSamples++;

  const { line, problems } = describeSample(d);

  // ts and i_n_exp are v3 additions; their presence tells you which
  // firmware generation is talking.
  const tags = [];
  if (d.ts) tags.push(`ts=${d.ts}`);
  if (d.i_n_exp !== undefined) tags.push(`i_n_exp=${d.i_n_exp}`);
  if (d.flags !== undefined) tags.push(`flags=0b${Number(d.flags).toString(2).padStart(6, '0')}`);

  console.log(`${stamp()}  ${id}  #${dev.samples}  ${line}`);
  if (tags.length) console.log(`        ${tags.join('  ')}`);
  for (const p of problems) console.log(`        WARN  ${p}`);

  // Deliver a queued command, same envelope shape as the real backend.
  const next = queuedCommands.shift();
  if (!next) return sendJson(res, { received: true });

  const envelope = { command: { id: `bench-${Date.now()}`, type: next.type, params: next.params || {} } };

  if (next.type === 'ota') {
    if (!firmware) {
      console.log(`        ota queued but no --firmware was supplied; sending empty params`);
    } else {
      const host = req.headers.host || `localhost:${PORT}`;
      Object.assign(envelope.command.params, {
        version: firmware.version,
        firmware_url: `http://${host}/api/iot/firmware/download/${firmware.version}?token=bench`,
        size: firmware.size,
        sha256: firmware.sha256,
      });
    }
  }

  console.log(`        -> command: ${next.type}`);
  sendJson(res, envelope);
}

async function handleHeartbeat(req, res, url) {
  if (!keyOk(url)) return sendJson(res, { error: 'Invalid API key' }, 401);

  const raw = await readBody(req);
  let d = {};
  try {
    d = JSON.parse(raw);
  } catch {
    /* fall through and report what we can */
  }

  const bits = [
    d.device_id,
    `fw=${d.fw_version}`,
    `rat=${d.rat ?? '?'}`,
    `rssi=${d.rssi ?? '?'}dBm`,
    `heap=${d.free_heap ?? '?'}`,
    `up=${d.uptime ?? '?'}s`,
    `spool=${d.spool ?? '?'}`,
    `ok/fail=${d.uploads_ok ?? '?'}/${d.uploads_fail ?? '?'}`,
  ];
  console.log(`${stamp()}  heartbeat  ${bits.join('  ')}`);

  if (d.spool_dropped > 0)
    console.log(`        WARN  spool dropped ${d.spool_dropped} records (ring overflowed)`);

  sendJson(res, { received: true });
}

function handleCommandPoll(req, res, url, deviceId) {
  if (!keyOk(url)) return sendJson(res, { error: 'Invalid API key' }, 401);

  const next = queuedCommands.shift();
  if (!next) return sendJson(res, { command: null });

  const envelope = { command: { id: `bench-${Date.now()}`, type: next.type, params: next.params || {} } };

  if (next.type === 'ota' && firmware) {
    const host = req.headers.host || `localhost:${PORT}`;
    Object.assign(envelope.command.params, {
      version: firmware.version,
      firmware_url: `http://${host}/api/iot/firmware/download/${firmware.version}?token=bench`,
      size: firmware.size,
      sha256: firmware.sha256,
    });
  }

  console.log(`${stamp()}  ${deviceId}  poll -> command: ${next.type}`);
  sendJson(res, envelope);
}

async function handleFirmwareCheck(req, res) {
  const raw = await readBody(req);
  let d = {};
  try {
    d = JSON.parse(raw);
  } catch {
    /* ignore */
  }

  if (!firmware) {
    console.log(`${stamp()}  ${d.device_id ?? '?'}  firmware/check  v${d.current_version} -> none offered`);
    return sendJson(res, { update_available: false });
  }

  const host = req.headers.host || `localhost:${PORT}`;
  console.log(
    `${stamp()}  ${d.device_id ?? '?'}  firmware/check  v${d.current_version} -> v${firmware.version}`
  );

  sendJson(res, {
    update_available: true,
    version: firmware.version,
    firmware_url: `http://${host}/api/iot/firmware/download/${firmware.version}?token=bench`,
    size: firmware.size,
    sha256: firmware.sha256,
  });
}

async function handleFirmwareStatus(req, res) {
  const raw = await readBody(req);
  let d = {};
  try {
    d = JSON.parse(raw);
  } catch {
    /* ignore */
  }
  const marker = d.status === 'failed' ? 'FAIL' : d.status === 'success' ? 'OK  ' : '    ';
  console.log(
    `${stamp()}  ${d.device_id ?? '?'}  ota ${marker} ${d.status}  ${d.detail ?? ''}`
  );
  sendJson(res, { received: true });
}

function handleFirmwareDownload(req, res, url, version) {
  if (!firmware) return sendJson(res, { error: 'No firmware loaded' }, 404);
  if (version !== firmware.version)
    return sendJson(res, { error: 'Firmware version not found' }, 404);

  // Mirrors website/backend/server.js: `end` is exclusive, the response
  // is 206 when a partial slice was taken and 200 for the whole object.
  const total = firmware.size;
  const start = Math.max(0, Number.parseInt(url.searchParams.get('start') ?? '0', 10) || 0);
  const endRaw = url.searchParams.get('end');
  const end = Math.min(endRaw === null ? total : Number.parseInt(endRaw, 10) || total, total);
  const chunk = firmware.binary.subarray(start, Math.max(start, end));

  if (opt['block-log'] || chunk.length === 0) {
    const pct = total ? ((end / total) * 100).toFixed(0) : '0';
    console.log(
      `${stamp()}  ota range  ${start}-${end} (${chunk.length} B)  ${pct}%` +
        (chunk.length === 0 ? '  WARN empty slice' : '')
    );
  }

  res.writeHead(chunk.length < total ? 206 : 200, {
    'Content-Type': 'application/octet-stream',
    'Content-Length': chunk.length,
    'Content-Range': `bytes ${start}-${start + chunk.length - 1}/${total}`,
    'X-Total-Size': String(total),
    ...(chunk.length === total ? { 'X-SHA256': firmware.sha256 } : {}),
  });
  res.end(chunk);
}

// ---------------------------------------------------------------------
// Router
// ---------------------------------------------------------------------
const server = http.createServer(async (req, res) => {
  const url = new URL(req.url, `http://${req.headers.host ?? 'localhost'}`);
  const path = url.pathname;

  try {
    if (req.method === 'POST' && path === '/api/data') return await handleData(req, res, url);
    if (req.method === 'POST' && path === '/api/heartbeat') return await handleHeartbeat(req, res, url);
    if (req.method === 'POST' && path === '/api/iot/firmware/check') return await handleFirmwareCheck(req, res);
    if (req.method === 'POST' && path === '/api/iot/firmware/status') return await handleFirmwareStatus(req, res);

    let m = path.match(/^\/api\/commands\/([^/]+)$/);
    if (req.method === 'GET' && m) return handleCommandPoll(req, res, url, m[1]);

    m = path.match(/^\/api\/iot\/firmware\/download\/(.+)$/);
    if (req.method === 'GET' && m) return handleFirmwareDownload(req, res, url, m[1]);

    if (req.method === 'GET' && path === '/health')
      return sendJson(res, { ok: true, samples: totalSamples, devices: devices.size });

    console.log(`${stamp()}  404  ${req.method} ${path}`);
    sendJson(res, { error: 'Not found' }, 404);
  } catch (err) {
    console.log(`${stamp()}  500  ${req.method} ${path}  ${err.message}`);
    sendJson(res, { error: err.message }, 500);
  }
});

// ---------------------------------------------------------------------
// Console
// ---------------------------------------------------------------------
function printStatus() {
  console.log(`\n--- bench server ---`);
  console.log(`samples received : ${totalSamples}  (rejected ${rejected})`);
  console.log(`firmware offered : ${firmware ? 'v' + firmware.version : 'none'}`);
  console.log(`queued commands  : ${queuedCommands.length ? queuedCommands.map((c) => c.type).join(', ') : 'none'}`);
  if (devices.size === 0) {
    console.log(`devices          : none have reported yet`);
  } else {
    for (const [id, d] of devices) {
      const age = ((Date.now() - d.lastSeen) / 1000).toFixed(0);
      console.log(`  ${id}  fw=${d.fw}  ${d.samples} samples  last ${age}s ago`);
    }
  }
  console.log(`--------------------\n`);
}

loadFirmware();

server.listen(PORT, () => {
  console.log(`\nDTMS bench server on http://0.0.0.0:${PORT}`);
  console.log(`api_key: ${API_KEY}`);
  console.log(`\nPoint the firmware at this with:`);
  console.log(`  -D API_SERVER='"http://<this-pc-lan-ip>:${PORT}"'`);
  console.log(`\nCommands: ota | restart | reset_energy | status | quit\n`);

  const rl = readline.createInterface({ input: process.stdin, output: process.stdout, prompt: '> ' });
  rl.prompt();

  rl.on('line', (line) => {
    const cmd = line.trim().toLowerCase();

    if (cmd === 'quit' || cmd === 'exit') {
      rl.close();
      server.close(() => process.exit(0));
      return;
    }
    if (cmd === 'status' || cmd === 's') {
      printStatus();
    } else if (cmd === 'ota' || cmd === 'restart' || cmd === 'reset_energy') {
      if (cmd === 'ota' && !firmware) {
        console.log(`no firmware loaded; restart with --firmware <path.bin>`);
      } else {
        queuedCommands.push({ type: cmd });
        console.log(`queued "${cmd}" — delivered on the next /api/data or command poll`);
      }
    } else if (cmd === 'reload' && opt.firmware) {
      loadFirmware();
    } else if (cmd !== '') {
      console.log(`unknown: ${cmd}   (ota | restart | reset_energy | status | reload | quit)`);
    }

    rl.prompt();
  });
});
