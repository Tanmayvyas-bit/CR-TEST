// Cross-check: does the device's otaVersionGreater() agree with the
// server's semverGt()?
//
// The server decides whether to advertise an update; the device decides
// whether to accept it. If they disagree, the device either refuses an
// update the server keeps offering, or accepts one it should not, and
// both present as an OTA loop that is awkward to debug from the field.
//
// semverGt below is copied verbatim from website/backend/server.js.
// Run: node semver_parity.js

function semverGt(a, b) {
  const pa = a.split('.').map(Number);
  const pb = b.split('.').map(Number);
  for (let i = 0; i < 3; i++) {
    const va = pa[i] || 0, vb = pb[i] || 0;
    if (va > vb) return true;
    if (va < vb) return false;
  }
  return false;
}

// Mirrors otaParseVersion/otaVersionGreater in firmware/dtms/ota_logic.h.
function deviceParse(s) {
  const out = [0, 0, 0];
  let field = 0, value = 0, anyDigit = false;
  for (let i = 0; i <= s.length && field < 3; i++) {
    const c = s[i];
    if (c >= '0' && c <= '9') {
      value = value * 10 + (c.charCodeAt(0) - 48);
      anyDigit = true;
      continue;
    }
    out[field] = anyDigit ? value : 0;
    value = 0;
    anyDigit = false;
    if (c !== '.') break;
    field++;
  }
  return out;
}

function deviceGreater(a, b) {
  const va = deviceParse(a), vb = deviceParse(b);
  for (let i = 0; i < 3; i++) {
    if (va[i] > vb[i]) return true;
    if (va[i] < vb[i]) return false;
  }
  return false;
}

const versions = [
  '0.0.0', '0.0.1', '1.0.0', '1.0', '1', '1.0.1', '1.1.0', '1.9.9',
  '2.0.0', '3.0.0', '3.0.2', '3.0.9', '3.0.10', '3.1.0', '3.10.0',
  '9.0.0', '10.0.0', '10.20.30',
];

let pairs = 0;
const mismatches = [];

for (const a of versions) {
  for (const b of versions) {
    pairs++;
    const s = semverGt(a, b);
    const d = deviceGreater(a, b);
    if (s !== d) mismatches.push({ a, b, server: s, device: d });
  }
}

console.log(`compared ${pairs} version pairs`);
if (mismatches.length === 0) {
  console.log('PASS  device and server agree on every pair');
  process.exit(0);
}

console.log(`FAIL  ${mismatches.length} mismatch(es):`);
for (const m of mismatches) {
  console.log(`  "${m.a}" > "${m.b}"  server=${m.server}  device=${m.device}`);
}
process.exit(1);
