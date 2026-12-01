#!/usr/bin/env node
/**
 * DTMS device simulator.
 *
 * Pretends to be a DTMS and posts the v3 telemetry schema to whichever
 * server you point it at. It replays the real substation capture in the
 * repository root, so the numbers, the imbalance and the neutral current
 * are all real rather than invented.
 *
 * What this is for: everything downstream of the device — the backend,
 * the dashboard, the alerting, and later the optimisation engine — can be
 * exercised and debugged before a single CT is clamped on. It also gives
 * you a known-good reference: if the simulator syncs and the hardware
 * does not, the problem is in the device, not the server.
 *
 * Node built-ins only, no npm install.
 *
 * Usage:
 *   node simulate-dtms.mjs
 *   node simulate-dtms.mjs --server http://localhost:5000 --speed 60
 *   node simulate-dtms.mjs --server https://chetrika-rayz.onrender.com --count 10
 *   node simulate-dtms.mjs --dry-run --count 2
 *
 * Replay the capture 60x faster than real time to fill a day of history
 * in about 20 minutes:
 *   node simulate-dtms.mjs --speed 60 --interval 250
 */

import fs from 'node:fs';
import readline from 'node:readline';
import { parseArgs } from 'node:util';

const { values: opt } = parseArgs({
  options: {
    server: { type: 'string', default: 'http://localhost:5000' },
    'api-key': { type: 'string', default: 'cms-device-key-default' },
    device: { type: 'string', default: 'SIMDTMS000001' },
    csv: { type: 'string', default: '../substation_1_data (6).csv' },
    interval: { type: 'string', default: '15000' },
    speed: { type: 'string', default: '1' },
    count: { type: 'string' },
    loop: { type: 'boolean', default: false },
    'dry-run': { type: 'boolean', default: false },
    'fw-version': { type: 'string', default: '3.0.0' },
    quiet: { type: 'boolean', default: false },
    help: { type: 'boolean', default: false },
  },
});

if (opt.help) {
  console.log(`DTMS device simulator

  --server <url>        target (default http://localhost:5000)
  --api-key <key>       device key (default cms-device-key-default)
  --device <id>         device_id to report as (default SIMDTMS000001)
  --csv <path>          capture to replay
  --interval <ms>       wall-clock gap between posts (default 15000)
  --speed <n>           capture rows consumed per post (default 1)
  --count <n>           stop after n posts
  --loop                restart the capture when it runs out
  --dry-run             print payloads, post nothing
  --fw-version <v>      firmware version to report (default 3.0.0)
  --quiet               one line per post instead of a summary block
`);
  process.exit(0);
}

const SERVER = opt.server.replace(/\/$/, '');
const INTERVAL = Number(opt.interval);
const SPEED = Math.max(1, Number(opt.speed));
const LIMIT = opt.count ? Number(opt.count) : Infinity;

// ---------------------------------------------------------------------
// Capture
// ---------------------------------------------------------------------
const COLUMNS = {
  timestamp: 0,
  v1: 1, i1: 2, p1: 3, e1: 4, f1: 5, pf1: 6,
  v2: 7, i2: 8, p2: 9, e2: 10, f2: 11, pf2: 12,
  v3: 13, i3: 14, p3: 15, e3: 16, f3: 17, pf3: 18,
  i_n: 19,
};

const PLAUSIBLE = { v: [80, 300], i: [0, 2000], f: [45, 55], pf: [0, 1] };

/** Same gate the firmware applies before it uploads anything. */
function plausible(r) {
  for (const k of ['v1', 'v2', 'v3']) if (r[k] < PLAUSIBLE.v[0] || r[k] > PLAUSIBLE.v[1]) return false;
  for (const k of ['i1', 'i2', 'i3', 'i_n']) if (r[k] < PLAUSIBLE.i[0] || r[k] > PLAUSIBLE.i[1]) return false;
  for (const k of ['f1', 'f2', 'f3']) if (r[k] < PLAUSIBLE.f[0] || r[k] > PLAUSIBLE.f[1]) return false;
  for (const k of ['pf1', 'pf2', 'pf3']) if (r[k] < PLAUSIBLE.pf[0] || r[k] > PLAUSIBLE.pf[1]) return false;
  return true;
}

async function loadCapture(path) {
  if (!fs.existsSync(path)) {
    console.error(`capture not found: ${path}`);
    console.error(`pass --csv <path>, or run this from the local/ directory`);
    process.exit(1);
  }

  const rows = [];
  let dropped = 0;
  let first = true;

  const rl = readline.createInterface({
    input: fs.createReadStream(path),
    crlfDelay: Infinity,
  });

  for await (const line of rl) {
    if (first) { first = false; continue; }
    if (!line.trim()) continue;

    const c = line.split(',');
    if (c.length < 20) { dropped++; continue; }

    const r = {};
    let ok = true;
    for (const [name, idx] of Object.entries(COLUMNS)) {
      if (name === 'timestamp') { r.timestamp = c[idx]; continue; }
      const n = Number.parseFloat(c[idx]);
      if (!Number.isFinite(n)) { ok = false; break; }
      r[name] = n;
    }
    if (!ok) { dropped++; continue; }

    // The capture contains a handful of corrupt rows, including one
    // reporting a neutral current of 86,815,720 A. The firmware's
    // plausibility gate drops them on the device, so the simulator must
    // drop them too or it would be feeding the backend data no real
    // device would ever send.
    if (!plausible(r)) { dropped++; continue; }

    rows.push(r);
  }

  console.log(`loaded ${rows.length} rows from ${path} (dropped ${dropped} implausible)`);
  return rows;
}

// ---------------------------------------------------------------------
// Payload — must match firmware/dtms/telemetry.h recordToJson()
// ---------------------------------------------------------------------
function expectedNeutral(ir, iy, ib) {
  const d = ir * ir + iy * iy + ib * ib - ir * iy - iy * ib - ib * ir;
  return d <= 0 ? 0 : Math.sqrt(d);
}

const FLAG_ALL_CHANNELS_OK = 0x0f;
const FLAG_CLOCK_OK = 0x20;

function buildPayload(row, uptimeSeconds) {
  const r2 = (x) => Number(x.toFixed(2));
  const r1 = (x) => Number(x.toFixed(1));
  const r3 = (x) => Number(x.toFixed(3));

  return {
    device_id: opt.device,
    fw_version: opt['fw-version'],
    cmd: 1,
    // The device stamps samples from AT+CCLK. Using the capture's own
    // timestamp would backdate everything to June 2026, so this reports
    // now, which is what a live device does.
    ts: Math.floor(Date.now() / 1000),
    uptime: uptimeSeconds,

    v1: r1(row.v1), i1: r2(row.i1), p1: r1(row.p1), e1: r2(row.e1), f1: r2(row.f1), pf1: r3(row.pf1),
    v2: r1(row.v2), i2: r2(row.i2), p2: r1(row.p2), e2: r2(row.e2), f2: r2(row.f2), pf2: r3(row.pf2),
    v3: r1(row.v3), i3: r2(row.i3), p3: r1(row.p3), e3: r2(row.e3), f3: r2(row.f3), pf3: r3(row.pf3),

    i_n: r2(row.i_n),
    i_n_exp: r2(expectedNeutral(row.i1, row.i2, row.i3)),
    flags: FLAG_ALL_CHANNELS_OK | FLAG_CLOCK_OK,
  };
}

function buildHeartbeat(uptimeSeconds, stats) {
  return {
    device_id: opt.device,
    fw_version: opt['fw-version'],
    wifi_status: 'connected',
    free_heap: 180000 + Math.floor(Math.random() * 20000),
    uptime: uptimeSeconds,
    rssi: -70 - Math.floor(Math.random() * 15),
    operator: 'SIMULATED',
    rat: 'LTE',
    spool: 0,
    spool_dropped: 0,
    uploads_ok: stats.ok,
    uploads_fail: stats.fail,
  };
}

// ---------------------------------------------------------------------
// Transport
// ---------------------------------------------------------------------
async function post(path, body) {
  const url = `${SERVER}${path}${path.includes('?') ? '&' : '?'}api_key=${encodeURIComponent(opt['api-key'])}`;
  const res = await fetch(url, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body),
    signal: AbortSignal.timeout(30000),
  });

  const text = await res.text();
  let json = null;
  try { json = JSON.parse(text); } catch { /* not all errors are JSON */ }
  return { status: res.status, text, json };
}

// ---------------------------------------------------------------------
// Main
// ---------------------------------------------------------------------
const rows = await loadCapture(opt.csv);
if (rows.length === 0) {
  console.error('no usable rows in the capture');
  process.exit(1);
}

console.log(`\ntarget   : ${opt['dry-run'] ? '(dry run, posting nothing)' : SERVER}`);
console.log(`device   : ${opt.device}  fw ${opt['fw-version']}`);
console.log(`cadence  : one post every ${INTERVAL} ms, advancing ${SPEED} capture row(s) each time`);
if (LIMIT !== Infinity) console.log(`stopping : after ${LIMIT} posts`);
console.log('');

const started = Date.now();
const stats = { ok: 0, fail: 0, posts: 0 };
let cursor = 0;
let stop = false;

process.on('SIGINT', () => {
  stop = true;
  console.log('\nstopping...');
});

const sleep = (ms) => new Promise((r) => setTimeout(r, ms));

while (!stop && stats.posts < LIMIT) {
  if (cursor >= rows.length) {
    if (!opt.loop) {
      console.log('\nreached the end of the capture');
      break;
    }
    cursor = 0;
    console.log('--- capture exhausted, looping ---');
  }

  const row = rows[cursor];
  cursor += SPEED;

  const uptime = Math.floor((Date.now() - started) / 1000);
  const payload = buildPayload(row, uptime);
  stats.posts++;

  if (opt['dry-run']) {
    console.log(JSON.stringify(payload, null, opt.quiet ? 0 : 2));
    if (stats.posts < LIMIT) await sleep(Math.min(INTERVAL, 50));
    continue;
  }

  try {
    const { status, json, text } = await post('/api/data', payload);

    if (status >= 200 && status < 300) {
      stats.ok++;
      const imbalance = payload.i_n;
      const summary =
        `R ${payload.i1.toFixed(1)}A  Y ${payload.i2.toFixed(1)}A  B ${payload.i3.toFixed(1)}A  ` +
        `N ${imbalance.toFixed(2)}A`;
      console.log(`#${stats.posts}  ${status}  ${summary}`);

      if (json?.command) {
        console.log(`      <- command: ${json.command.type} ${JSON.stringify(json.command.params ?? {})}`);
        if (json.command.type === 'ota') {
          console.log(`         (a real device would download and flash here; the simulator ignores it)`);
        }
      }
    } else {
      stats.fail++;
      console.log(`#${stats.posts}  ${status}  ${text.slice(0, 200)}`);
      if (status === 401)
        console.log(`      the server rejected the api_key. Check DEVICE_API_KEY on the backend.`);
    }
  } catch (err) {
    stats.fail++;
    console.log(`#${stats.posts}  ERR  ${err.message}`);
    if (err.message.includes('fetch failed') || err.cause?.code === 'ECONNREFUSED')
      console.log(`      nothing is listening on ${SERVER}. Is the backend or bench server running?`);
  }

  // A real device heartbeats every 5 minutes; approximate that relative
  // to the post cadence so the dashboard's liveness view behaves.
  if (stats.posts % Math.max(1, Math.round(300000 / INTERVAL)) === 0) {
    try {
      const { status } = await post('/api/heartbeat', buildHeartbeat(uptime, stats));
      console.log(`      heartbeat ${status}`);
    } catch {
      /* heartbeats are best effort, same as on the device */
    }
  }

  if (stats.posts < LIMIT && !stop) await sleep(INTERVAL);
}

console.log(`\n${stats.posts} posts, ${stats.ok} accepted, ${stats.fail} failed`);
process.exit(stats.fail > 0 && stats.ok === 0 ? 1 : 0);
