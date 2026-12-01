#!/usr/bin/env node
/**
 * Upload a compiled .bin to a DTMS backend so devices can pull it over
 * OTA, then optionally queue the ota command.
 *
 * Works against a local backend or the deployed one. Node built-ins
 * only, no npm install.
 *
 * Usage:
 *   node upload-firmware.mjs --file ../build/dtms.ino.bin --version 3.0.1
 *   node upload-firmware.mjs --file fw.bin --version 3.0.1 \
 *       --server https://chetrika-rayz.onrender.com --user admin --password '...'
 *   node upload-firmware.mjs --list
 *   node upload-firmware.mjs --file fw.bin --version 3.0.1 --deploy SIMDTMS000001
 *
 * The server computes the SHA-256 itself on upload rather than trusting
 * the uploader, and that digest is what the device verifies the download
 * against. This prints the local digest too so you can confirm the two
 * agree and rule out a corrupted upload.
 */

import fs from 'node:fs';
import crypto from 'node:crypto';
import { parseArgs } from 'node:util';

const { values: opt } = parseArgs({
  options: {
    server: { type: 'string', default: 'http://localhost:5000' },
    user: { type: 'string', default: 'admin' },
    password: { type: 'string', default: 'admin@123' },
    file: { type: 'string' },
    version: { type: 'string' },
    channel: { type: 'string', default: 'stable' },
    changelog: { type: 'string', default: '' },
    deploy: { type: 'string' },
    list: { type: 'boolean', default: false },
    help: { type: 'boolean', default: false },
  },
});

if (opt.help) {
  console.log(`Upload firmware for OTA

  --file <path.bin>     compiled image
  --version <x.y.z>     version to publish it as
  --channel <c>         stable | beta | rc   (default stable)
  --changelog <text>    optional notes
  --server <url>        default http://localhost:5000
  --user / --password   dashboard admin credentials
  --deploy <deviceId>   queue the ota command for one device after upload
  --list                list published versions and exit
`);
  process.exit(0);
}

const SERVER = opt.server.replace(/\/$/, '');

async function api(path, { method = 'GET', token, body } = {}) {
  const res = await fetch(`${SERVER}${path}`, {
    method,
    headers: {
      ...(body ? { 'Content-Type': 'application/json' } : {}),
      ...(token ? { Authorization: `Bearer ${token}` } : {}),
    },
    body: body ? JSON.stringify(body) : undefined,
    signal: AbortSignal.timeout(180000), // a multi-MB base64 upload is slow
  });

  const text = await res.text();
  let json = null;
  try { json = JSON.parse(text); } catch { /* keep the raw text */ }
  return { status: res.status, ok: res.ok, json, text };
}

async function login() {
  const r = await api('/api/auth/login', {
    method: 'POST',
    body: { username: opt.user, password: opt.password },
  });

  if (!r.ok || !r.json?.token) {
    console.error(`login failed (${r.status}): ${r.text.slice(0, 200)}`);
    if (r.status === 401)
      console.error(`\nNo such user, or the wrong password. Create one with:\n  node seed.mjs --username ${opt.user} --password '${opt.password}'`);
    if (r.status === 0 || r.text === '')
      console.error(`\nIs the backend running at ${SERVER}?`);
    process.exit(1);
  }

  console.log(`logged in as ${opt.user}`);
  return r.json.token;
}

// ---------------------------------------------------------------------
// Validate locally before touching the network. Learning that you picked
// the wrong file should not require a reachable server.
// ---------------------------------------------------------------------
let binary = null;
let sha256 = null;

if (!opt.list) {
  if (!opt.file || !opt.version) {
    console.error(`--file and --version are both required (or use --list)`);
    process.exit(1);
  }

  if (!/^\d+\.\d+\.\d+$/.test(opt.version)) {
    console.error(`--version must be x.y.z; the server rejects anything else`);
    process.exit(1);
  }

  if (!fs.existsSync(opt.file)) {
    console.error(`not found: ${opt.file}`);
    console.error(`Build one first:  ./build-firmware.sh`);
    process.exit(1);
  }

  binary = fs.readFileSync(opt.file);
  sha256 = crypto.createHash('sha256').update(binary).digest('hex');

  console.log(`file    : ${opt.file}`);
  console.log(`size    : ${binary.length} bytes (${(binary.length / 1024).toFixed(1)} KB)`);
  console.log(`sha256  : ${sha256}`);
  console.log(`version : ${opt.version} (${opt.channel})`);

  if (binary.length === 0) {
    console.error(`\nThe file is empty.`);
    process.exit(1);
  }

  if (binary.length > 4 * 1024 * 1024) {
    console.error(`\nOver the server's 4 MB limit, which is MongoDB's BSON document ceiling.`);
    process.exit(1);
  }

  // An ESP32 application image starts with 0xE9. Catching this here beats
  // discovering it when a device refuses to boot.
  if (binary[0] !== 0xe9) {
    console.error(
      `\nThis does not look like an ESP32 image: first byte is 0x${binary[0]
        .toString(16)
        .padStart(2, '0')}, expected 0xe9.`
    );
    console.error(`Did you pick up the .elf, or a bootloader/partition file, instead of the .bin?`);
    process.exit(1);
  }

  console.log('');
}

// ---------------------------------------------------------------------

let token;
try {
  token = await login();
} catch (err) {
  console.error(`could not reach ${SERVER}: ${err.message}`);
  process.exit(1);
}

if (opt.list) {
  const r = await api('/api/iot/firmware/versions', { token });
  if (!r.ok) {
    console.error(`list failed (${r.status}): ${r.text.slice(0, 200)}`);
    process.exit(1);
  }
  const list = r.json?.firmwares ?? [];
  console.log(`\n${list.length} version(s):`);
  for (const f of list) {
    const flag = f.isLatest ? ' <- latest' : '';
    console.log(
      `  v${f.version}  ${f.channel}  ${(f.size / 1024).toFixed(1)} KB  ` +
        `${String(f.sha256 ?? '').slice(0, 16)}...${flag}`
    );
  }
  if (list.length === 0) console.log(`  none published yet`);
  process.exit(0);
}

console.log(`uploading...`);
const up = await api('/api/iot/firmware/upload', {
  method: 'POST',
  token,
  body: {
    version: opt.version,
    channel: opt.channel,
    binary_base64: binary.toString('base64'),
    changelog: opt.changelog,
  },
});

if (!up.ok) {
  console.error(`upload failed (${up.status}): ${up.text.slice(0, 300)}`);
  if (up.status === 409)
    console.error(`\nThat version already exists. Bump --version, or delete it:\n  DELETE ${SERVER}/api/iot/firmware/${opt.version}`);
  if (up.status === 403)
    console.error(`\n"${opt.user}" needs the admin or superadmin role.`);
  process.exit(1);
}

console.log(`uploaded v${up.json?.version} and marked latest on "${opt.channel}"`);

if (up.json?.sha256 === sha256) {
  console.log(`digest  : matches the local file`);
} else {
  console.error(`\ndigest MISMATCH — the upload was corrupted in transit`);
  console.error(`  local : ${sha256}`);
  console.error(`  server: ${up.json?.sha256}`);
  console.error(`Devices would download this and fail verification. Re-upload.`);
  process.exit(1);
}

if (opt.deploy) {
  const r = await api('/api/commands', {
    method: 'POST',
    token,
    body: { device_id: opt.deploy, command: 'ota', params: { version: opt.version } },
  });

  if (r.ok) {
    console.log(`\nqueued ota -> ${opt.deploy} pinned to v${opt.version}`);
    console.log(`The device picks it up within COMMAND_POLL_INTERVAL_MS (30 s by default).`);
  } else {
    console.error(`\ncould not queue the command (${r.status}): ${r.text.slice(0, 200)}`);
    console.error(`Upload succeeded, so queue it from the dashboard instead.`);
  }
} else {
  console.log(`\nDevices on "${opt.channel}" will take this at their next check.`);
  console.log(`To push it to one device now:  --deploy <deviceId>`);
}
