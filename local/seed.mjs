#!/usr/bin/env node
/**
 * Seed a local database with an admin user so you can log into the
 * dashboard.
 *
 * Use this instead of website/backend/create-user.js, which connects to
 * mongodb://localhost:27017/dtms while server.js defaults to
 * .../chetrikarayz. An admin created by that script exists in a database
 * the server never opens, so the login simply fails with no useful error.
 * This script reads MONGO_URI from website/backend/.env, so it always
 * lands in whichever database the server is actually using.
 *
 * Usage:
 *   node seed.mjs
 *   node seed.mjs --username admin --password 'something long'
 *   node seed.mjs --role superadmin
 *   node seed.mjs --list
 *
 * mongoose is resolved from website/backend/node_modules, so run
 * `npm install` there first. No separate install for this script.
 */

import { createRequire } from 'node:module';
import { fileURLToPath } from 'node:url';
import path from 'node:path';
import fs from 'node:fs';
import { parseArgs } from 'node:util';

const here = path.dirname(fileURLToPath(import.meta.url));
const backendDir = path.resolve(here, '..', 'website', 'backend');

const { values: opt } = parseArgs({
  options: {
    username: { type: 'string', default: 'admin' },
    password: { type: 'string', default: 'admin@123' },
    role: { type: 'string', default: 'superadmin' },
    uri: { type: 'string' },
    list: { type: 'boolean', default: false },
    help: { type: 'boolean', default: false },
  },
});

if (opt.help) {
  console.log(`Seed a local admin user

  --username <name>   default admin
  --password <pw>     default admin@123
  --role <r>          admin | superadmin   (default superadmin)
  --uri <mongo-uri>   override; otherwise read from website/backend/.env
  --list              list existing admins and exit
`);
  process.exit(0);
}

// ---- resolve mongoose and bcryptjs from the backend install ----
const require_ = createRequire(path.join(backendDir, 'package.json'));
let mongoose, bcrypt;
try {
  mongoose = require_('mongoose');
  bcrypt = require_('bcryptjs');
} catch {
  console.error(`Could not load mongoose/bcryptjs from ${backendDir}/node_modules.`);
  console.error(`Run this first:\n  cd website/backend && npm install`);
  process.exit(1);
}

// ---- resolve the Mongo URI the same way server.js does ----
function mongoUriFromEnvFile() {
  const envPath = path.join(backendDir, '.env');
  if (!fs.existsSync(envPath)) return null;
  for (const line of fs.readFileSync(envPath, 'utf8').split('\n')) {
    const m = line.match(/^\s*MONGO_URI\s*=\s*(.+?)\s*$/);
    if (m) return m[1].replace(/^["']|["']$/g, '');
  }
  return null;
}

const SERVER_DEFAULT = 'mongodb://127.0.0.1:27017/chetrikarayz';
const uri = opt.uri || mongoUriFromEnvFile() || SERVER_DEFAULT;
const source = opt.uri ? '--uri' : mongoUriFromEnvFile() ? 'website/backend/.env' : 'server.js default';

console.log(`mongo : ${uri}`);
console.log(`        (from ${source})`);

// Must match the AdminSchema in server.js.
const Admin = mongoose.model(
  'Admin',
  new mongoose.Schema({
    username: { type: String, required: true, unique: true },
    password: { type: String, required: true },
    role: { type: String, enum: ['admin', 'superadmin'], default: 'admin' },
  })
);

try {
  await mongoose.connect(uri, { serverSelectionTimeoutMS: 5000 });
} catch (err) {
  console.error(`\nCould not connect: ${err.message}`);
  console.error(`Is MongoDB running?  cd local && docker compose up -d`);
  process.exit(1);
}

if (opt.list) {
  const admins = await Admin.find({}, { username: 1, role: 1, _id: 0 }).lean();
  console.log(`\n${admins.length} admin(s):`);
  for (const a of admins) console.log(`  ${a.username}  (${a.role})`);
  if (admins.length === 0) console.log(`  none — run without --list to create one`);
  await mongoose.disconnect();
  process.exit(0);
}

if (!['admin', 'superadmin'].includes(opt.role)) {
  console.error(`\n--role must be "admin" or "superadmin"`);
  await mongoose.disconnect();
  process.exit(1);
}

const existing = await Admin.findOne({ username: opt.username });
const hashed = await bcrypt.hash(opt.password, 10);

if (existing) {
  existing.password = hashed;
  existing.role = opt.role;
  await existing.save();
  console.log(`\nupdated "${opt.username}" (${opt.role}) — password reset`);
} else {
  await Admin.create({ username: opt.username, password: hashed, role: opt.role });
  console.log(`\ncreated "${opt.username}" (${opt.role})`);
}

console.log(`\nLog in at http://localhost:3000/admin/login`);
console.log(`  username: ${opt.username}`);
console.log(`  password: ${opt.password}`);

if (opt.password === 'admin@123')
  console.log(`\nThis is the default password. Change it with --password before this host is reachable from anywhere else.`);

await mongoose.disconnect();
