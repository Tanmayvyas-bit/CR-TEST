# Local DTMS development setup

Run the whole stack on your PC, verify the DTMS against it, then point the
same firmware at the deployed site by changing one build flag.

## Read this first: the cellular problem

The DTMS reaches the server over the A7672S on a cellular data connection.
**Your PC is not reachable from the cellular network.** No amount of local
setup changes that, so testing happens in three stages, and only the last one
needs the modem to reach your machine at all.

| Stage | What it proves | Needs |
|---|---|---|
| 1. Simulator → backend | backend, dashboard, OTA publishing, data pipeline | nothing |
| 2. Device → bench server over LAN | firmware logic, meter wiring, CT scaling, OTA client | ESP32 + meters |
| 3. Device → tunnel → backend | the real thing, end to end | SIM + tunnel |

Do them in order. Each one removes a layer of doubt, so when something breaks
in stage 3 you already know the other layers work.

---

## Stage 0 — check the tooling works

```bash
cd local
./smoke-test.sh
```

18 checks: the bench server, the simulator against the real capture, a
three-block OTA range download reassembled and hash-verified, and command
delivery. No MongoDB, no npm install, no hardware. If this passes, the tooling
is fine and anything that breaks later is your config or the device.

---

## Stage 1 — backend and dashboard, no hardware

### Start MongoDB

```bash
cd local
docker compose up -d
docker compose ps          # wait for "healthy"
```

### Configure and run the backend

```bash
cp local/backend.env.example website/backend/.env
cd website/backend
npm install
npm start                  # or: npm run dev   (nodemon)
```

Listens on `http://localhost:5000`.

> **Do not use `website/backend/create-user.js`.** It connects to
> `mongodb://localhost:27017/dtms`, while `server.js` defaults to
> `.../chetrikarayz`. An admin created by that script lands in a database the
> server never opens, and the login fails with no useful error. Use the seeder
> below, which reads `MONGO_URI` from the `.env` you just copied.

### Create an admin

```bash
cd local
node seed.mjs                                    # admin / admin@123, superadmin
node seed.mjs --username you --password 'longer' # or your own
node seed.mjs --list
```

### Run the dashboard

```bash
cd website/frontend
npm install
npm run dev
```

`http://localhost:3000`. The components default to `http://localhost:5000` for
the API, so nothing to configure. To point elsewhere, set
`NEXT_PUBLIC_API_URL` in `website/frontend/.env.local`.

### Feed it real data

```bash
cd local
node simulate-dtms.mjs
```

Replays `substation_1_data (6).csv` as v3 telemetry POSTs. The numbers,
the imbalance and the neutral current are all real measurements, not invented
ones, and the five corrupt rows in the capture are dropped by the same
plausibility gate the firmware applies.

```bash
node simulate-dtms.mjs --speed 60 --interval 250   # ~a day of history in 20 min
node simulate-dtms.mjs --count 5                   # five posts and stop
node simulate-dtms.mjs --dry-run --count 1         # print a payload, post nothing
node simulate-dtms.mjs --device DTMS-A &           # several devices at once
node simulate-dtms.mjs --device DTMS-B &
```

At this point the backend, the dashboard and the data pipeline are all
exercised. This is also your reference: if the simulator syncs and the
hardware does not, the problem is in the device.

### Publish firmware for OTA

```bash
cd local
./build-firmware.sh --install              # one time
./build-firmware.sh --server http://localhost:5000
node upload-firmware.mjs --file ../build/dtms.ino.bin --version 3.0.1
node upload-firmware.mjs --list
```

The server computes the SHA-256 itself rather than trusting the uploader, and
that digest is what the device verifies against. The script prints the local
digest and compares, so a corrupted upload is caught here instead of by a
device in the field.

---

## Stage 2 — real device against the bench server over LAN

This is where you actually check the DTMS. The bench server stands in for the
backend and prints every payload with a neutral-current cross-check, so a
miswired CT is visible on the first sample.

### Build and flash

Find your PC's LAN address (`ip addr`, `ifconfig`, or `ipconfig`), then:

```bash
cd local
./build-firmware.sh --server http://192.168.1.50:5000 --upload /dev/ttyUSB0
```

On Windows the port is `COM3` or similar. On macOS, `/dev/cu.usbserial-*`.

The server URL and API key are compiler defines, so the source tree never
needs editing to move between bench, tunnel and production.

### Run the bench server

```bash
cd local
node bench-server.mjs --firmware ../build/dtms.ino.bin --firmware-version 3.0.2
```

Type at its prompt to queue a command for the device: `ota`, `restart`,
`reset_energy`, `status`.

### Watch the device

```bash
./build-firmware.sh --monitor /dev/ttyUSB0
```

Then at the device console:

```
h          help
cal        CT calibration and measurement headroom
s          full status, including the neutral cross-check
ota        OTA probation and lockout state, queue a check
```

### Commissioning order

Work through this before trusting any reading.

1. **Program the meter addresses.** One PZEM on the bus at a time, mains
   powered: `addr 1` for R, `addr 2` for Y, `addr 3` for B, `addr 4` for
   neutral. Label each as you go. With several meters connected they all take
   the same address and none is individually reachable afterwards.
2. **Set the CT ratios**, then `save`:
   ```
   ct r 500 5 1
   ct y 500 5 1
   ct b 500 5 1
   ct n 500 5 10      <- note the 10 turns
   save
   ```
3. **Check headroom** with `cal`. Resolve any warning before going further.
   See the [firmware README](../firmware/dtms/README.md#the-ct-headroom-problem)
   for why neutral needs the extra turns.
4. **Verify the chain** with `s`. The status dump compares measured neutral
   against the value implied by the three phase currents and warns when they
   disagree by more than 50%. A sustained divergence means a CT is reversed,
   open, on the wrong channel, or scaled with the wrong ratio. The bench
   server prints the same comparison.
5. **Trim gains** against a reference clamp meter if you need better than
   CT-class accuracy: `gain r 1.004`, then `save`.

### Testing OTA on the bench

1. Build and flash 3.0.1 to the device.
2. Bump `DTMS_FW_VERSION` in `firmware/dtms/config.h` to `3.0.2` and rebuild
   (do not flash it).
3. Start the bench server with `--firmware ../build/dtms.ino.bin
   --firmware-version 3.0.2 --block-log`.
4. Type `ota` at its prompt.

You should see the device fetch the manifest, pull 32 KB range blocks, log
`sha256 verified`, reboot, then report success once its first telemetry POST
is accepted. The bench server logs each range request.

To watch the **rollback** work, offer an image that cannot run — truncate a
valid one, or build with a deliberate panic in `setup()`. The device flashes
it, fails its boot probation three times, restores the previous partition, and
records the failure. After three such failures that version is locked out;
clear it with `ota clear`.

---

## Stage 3 — real device against the deployed site

Two ways, depending on what you are testing.

### Point straight at production

```bash
cd local
./build-firmware.sh \
  --server https://chetrika-rayz.onrender.com \
  --api-key 'your-production-device-key' \
  --upload /dev/ttyUSB0
```

The device key must match `DEVICE_API_KEY` on the deployed backend, or every
POST comes back 401.

### Or tunnel to your local backend

Useful when you want the real cellular path but your own server, with full
logs and a database you can inspect.

```bash
cloudflared tunnel --url http://localhost:5000
```

That prints a `https://<random>.trycloudflare.com` URL. No account needed.
Rebuild against it:

```bash
./build-firmware.sh --server https://random-words.trycloudflare.com --upload /dev/ttyUSB0
```

`ngrok http 5000` works the same way. The URL changes every restart on both,
so this is for a session of testing, not a standing setup.

---

## Troubleshooting

**Device shows `GSM Failed` / no AT response.** Check PWRKEY is wired to
GPIO4. The firmware pulses it to power the modem on; without that wire it can
only work if something else already powered the radio, and it cannot recover a
hung modem. If your carrier board drives PWRKEY directly rather than through a
transistor, set `MODEM_PWRKEY_ACTIVE_HIGH 0` in `config.h`.

**Registers on the network but no data reaches the server.** Check the APN
(`apn` at the console, `save`, `reset`). Then confirm the URL the firmware was
built with — `s` prints nothing about it, so check your `--server` flag. A
plain `http://` LAN address will not work over cellular; that combination only
works on the bench.

**Every POST returns 401.** `DEVICE_API_KEY` in the firmware does not match
the server's. Rebuild with `--api-key`.

**Neutral current reads 0 while the phases read fine.** The neutral PZEM's
voltage terminals need to be connected across a phase so the meter can power
up and communicate. v3 keeps the current reading even when that reference is
missing, but the meter itself still needs power.

**Neutral reads far below the expected value.** Almost certainly the CT turns
count. A 1-turn 500/5 chain puts a 32 A neutral at 0.32 A on the meter, which
is 0.3% of its range, with a 2 A dead band below which it reports nothing at
all. Use 10 turns and tell the firmware: `ct n 500 5 10`, `save`.

**OTA stalls partway.** Check RSSI — the preflight refuses below -103 dBm, and
a download that dies at 90% costs the same airtime as one that succeeds. On a
2G bearer everything is much slower; the bench server's `--block-log` shows
whether blocks are arriving at all.

**OTA never starts, console says a version is locked out.** Three failures for
one version stops further attempts, which is what prevents a bad release
looping forever across the fleet. `ota clear` at the console resets it, or
publish a newer version.

**Login fails with correct credentials.** The `create-user.js` database
mismatch described above. Run `node seed.mjs --list` to see who exists in the
database the server is actually using.

**`docker compose up` cannot pull the image.** Needs internet the first time.
Afterwards the image is cached locally.

---

## What's here

| File | Purpose |
|---|---|
| `smoke-test.sh` | end-to-end check of this tooling, no deps |
| `bench-server.mjs` | stand-in backend for the device endpoints, no deps |
| `simulate-dtms.mjs` | device simulator replaying the real capture, no deps |
| `upload-firmware.mjs` | publish a .bin for OTA, no deps |
| `seed.mjs` | create a dashboard admin in the right database |
| `build-firmware.sh` | arduino-cli build / flash / monitor |
| `docker-compose.yml` | MongoDB, plus optional mongo-express |
| `backend.env.example` | backend configuration, copy to `website/backend/.env` |

The four `.mjs` scripts use Node built-ins only, so they run without
`npm install`. `seed.mjs` borrows `mongoose` from `website/backend/node_modules`
because it needs to speak to the database directly.
