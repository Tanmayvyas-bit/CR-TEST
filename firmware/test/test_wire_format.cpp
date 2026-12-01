// =====================================================================
//  Host tests for the dependency-free parts of the DTMS firmware
//
//  Covers measurement.h, ct_scale.h and wire_format.h, which between
//  them own every arithmetic step between a PZEM register and the JSON
//  that reaches the server. A bug in any of them is invisible in the
//  field: readings stay plausible and stay wrong.
//
//  The quantisation and neutral-current checks run against the real
//  substation capture in the repository root, not synthetic values.
//
//  Build and run:
//      cd firmware/test && make
// =====================================================================

#include "../dtms/measurement.h"
#include "../dtms/ct_scale.h"
#include "../dtms/wire_format.h"

#include <cstdio>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <fstream>
#include <sstream>
#include <algorithm>

static int g_failures = 0;
static int g_checks = 0;

static void check(bool cond, const char *what)
{
  g_checks++;
  if (!cond)
  {
    g_failures++;
    std::printf("  FAIL  %s\n", what);
  }
}

static void checkNear(float got, float want, float tol, const char *what)
{
  g_checks++;
  if (!(std::fabs(got - want) <= tol))
  {
    g_failures++;
    std::printf("  FAIL  %s: got %.6f want %.6f (tol %.6f)\n", what, got, want, tol);
  }
}

// =====================================================================
//  Neutral current
// =====================================================================

static void testNeutralFormula()
{
  std::printf("neutral current formula\n");

  checkNear(expectedNeutralCurrent(100, 100, 100), 0.0f, 1e-3f,
            "balanced load gives zero neutral");
  checkNear(expectedNeutralCurrent(100, 0, 0), 100.0f, 1e-3f,
            "single loaded phase returns its own current");
  checkNear(expectedNeutralCurrent(0, 0, 0), 0.0f, 1e-6f, "no load");

  // The worked example from the architecture document, section 6.
  checkNear(expectedNeutralCurrent(100, 55, 35), 57.66f, 0.01f,
            "doc example before swap");
  checkNear(expectedNeutralCurrent(72, 55, 63), 14.73f, 0.01f,
            "doc example after SW-01 R->B");

  // Equivalence with the spread of the three phase currents:
  //   I_N = sqrt(1.5 * sum of squared deviations from the mean)
  float ir = 83.0f, iy = 41.0f, ib = 29.0f;
  float mean = (ir + iy + ib) / 3.0f;
  float ss = (ir - mean) * (ir - mean) + (iy - mean) * (iy - mean) +
             (ib - mean) * (ib - mean);
  checkNear(expectedNeutralCurrent(ir, iy, ib), std::sqrt(1.5f * ss), 0.01f,
            "equals 2.121 * sigma of the phase currents");

  // Order independence: the formula is symmetric, so which phase carries
  // which load cannot change the neutral current. This is what makes the
  // optimiser a partitioning problem.
  checkNear(expectedNeutralCurrent(83, 41, 29), expectedNeutralCurrent(29, 83, 41),
            1e-3f, "symmetric under permutation of phases");

  // Moving load from the heaviest phase toward the mean must reduce it.
  check(expectedNeutralCurrent(90, 45, 45) > expectedNeutralCurrent(70, 55, 55),
        "balancing reduces neutral current");
}

// =====================================================================
//  CT scaling and headroom
// =====================================================================

static ChannelCal mkCal(float pri, float sec, float turns, float gain = 1.0f)
{
  ChannelCal c;
  std::memset(&c, 0, sizeof(c));
  c.ct_primary = pri;
  c.ct_secondary = sec;
  c.turns = turns;
  c.gain = gain;
  return c;
}

static void testCtScaling()
{
  std::printf("CT scaling and headroom\n");

  ChannelCal c500_1 = mkCal(500, 5, 1);
  checkNear(channelScale(c500_1), 100.0f, 1e-4f, "500/5 at 1 turn scales by 100");

  ChannelCal c500_10 = mkCal(500, 5, 10);
  checkNear(channelScale(c500_10), 10.0f, 1e-4f, "500/5 at 10 turns scales by 10");

  // The ratio the previous firmware hard-coded, CT_RATIO 40, corresponds
  // to a 200/5 CT. That is what the captured dataset was recorded on.
  ChannelCal c200_1 = mkCal(200, 5, 1);
  checkNear(channelScale(c200_1), 40.0f, 1e-4f,
            "200/5 at 1 turn reproduces the old CT_RATIO of 40");

  checkNear(channelScale(mkCal(500, 5, 1, 1.02f)), 102.0f, 1e-3f,
            "gain trim multiplies the scale");

  // Guards against a corrupt NVS blob zeroing the scale path.
  checkNear(channelScale(mkCal(500, 0, 1)), 1.0f, 1e-6f,
            "zero secondary falls back to unity");
  checkNear(channelScale(mkCal(500, 5, 0)), 1.0f, 1e-6f,
            "zero turns falls back to unity");

  // ---- the headroom problem ----
  // Observed mean neutral current on the captured feeder.
  const float neutral_typical = 31.77f;

  checkNear(pzemSideCurrent(c500_1, neutral_typical), 0.3177f, 1e-3f,
            "32 A neutral is 0.32 A at the meter on a 1-turn 500/5");
  check(rangeUtilisation(c500_1, neutral_typical) < 0.004f,
        "1-turn 500/5 puts typical neutral under 0.4% of PZEM range");
  check(pzemSideCurrent(c500_1, neutral_typical) > PZEM_START_A,
        "typical neutral is at least above the 0.02 A dead band");

  checkNear(pzemSideCurrent(c500_10, neutral_typical), 3.177f, 1e-2f,
            "10 turns lifts it to 3.18 A at the meter");
  check(rangeUtilisation(c500_10, neutral_typical) > 0.03f,
        "10 turns puts typical neutral above 3% of range");

  // Full primary load must still fit inside the PZEM's 100 A range.
  check(pzemSideCurrent(c500_10, 500.0f) <= PZEM_RANGE_A,
        "10 turns keeps 500 A primary within the PZEM range");
  checkNear(pzemSideCurrent(c500_10, 500.0f), 50.0f, 0.1f,
            "500 A primary lands at half scale with 10 turns");

  // Twenty turns would overflow at full load: 5 A * 20 = 100 A, exactly
  // at the limit with no headroom for a fault.
  check(pzemSideCurrent(mkCal(500, 5, 20), 500.0f) >= PZEM_RANGE_A,
        "20 turns has no headroom at rated primary current");

  // Resolution and dead band follow the scale.
  checkNear(resolutionPrimary(c500_1), 0.1f, 1e-4f, "1 turn resolves 0.1 A primary");
  checkNear(resolutionPrimary(c500_10), 0.01f, 1e-4f, "10 turns resolves 0.01 A primary");
  checkNear(deadBandPrimary(c500_1), 2.0f, 1e-3f, "1 turn has a 2 A dead band");
  checkNear(deadBandPrimary(c500_10), 0.2f, 1e-3f, "10 turns has a 0.2 A dead band");
}

// =====================================================================
//  Plausibility gate
// =====================================================================

static ChannelReading mkPhase(float v, float i, float f, float pf)
{
  ChannelReading r;
  std::memset(&r, 0, sizeof(r));
  r.voltage = v;
  r.current = i;
  r.frequency = f;
  r.pf = pf;
  r.valid = true;
  return r;
}

static void testPlausibility()
{
  std::printf("plausibility gate\n");

  check(phaseChannelPlausible(mkPhase(235.3f, 27.0f, 50.0f, 0.98f)),
        "accepts a normal reading");
  check(phaseChannelPlausible(mkPhase(80.0f, 0.0f, 45.0f, 0.0f)),
        "accepts the limits themselves");

  check(!phaseChannelPlausible(mkPhase(0.0f, 27.0f, 50.0f, 0.98f)),
        "rejects zero voltage");
  check(!phaseChannelPlausible(mkPhase(2400.0f, 27.0f, 50.0f, 0.98f)),
        "rejects a decimal-point error in voltage");
  check(!phaseChannelPlausible(mkPhase(235.0f, 27.0f, 0.0f, 0.98f)),
        "rejects zero frequency");
  check(!phaseChannelPlausible(mkPhase(235.0f, 27.0f, 50.0f, 1.4f)),
        "rejects a power factor above unity");
  check(!phaseChannelPlausible(mkPhase(235.0f, -5.0f, 50.0f, 0.98f)),
        "rejects negative current");
  check(!phaseChannelPlausible(mkPhase(235.0f, 86815720.0f, 50.0f, 0.98f)),
        "rejects the 86.8 MA spike present in the captured data");

  // The neutral channel has no voltage of its own, so it is gated only
  // on current. This is the case the previous firmware got wrong.
  ChannelReading n;
  std::memset(&n, 0, sizeof(n));
  n.current = 31.8f;
  check(neutralChannelPlausible(n), "accepts neutral current with no voltage");
  n.current = 86815720.0f;
  check(!neutralChannelPlausible(n), "rejects an impossible neutral current");

  check(sanitise(NAN) == 0.0f, "NaN sanitises to zero");
  check(sanitise(INFINITY) == 0.0f, "infinity sanitises to zero");
  checkNear(sanitise(27.5f), 27.5f, 1e-6f, "finite values pass through");
}

// =====================================================================
//  Wire format round trip
// =====================================================================

static TransformerSample mkSample(float v[3], float i[4], float pf[3], float f)
{
  TransformerSample s;
  std::memset(&s, 0, sizeof(s));
  s.uptime_s = 1234;
  s.complete = true;
  for (int k = 0; k < 3; k++)
  {
    s.ch[k].voltage = v[k];
    s.ch[k].current = i[k];
    s.ch[k].pf = pf[k];
    s.ch[k].frequency = f;
    s.ch[k].energy = 10.0f * (k + 1);
    s.ch[k].valid = true;
  }
  s.ch[CH_N].current = i[3];
  s.ch[CH_N].valid = true;
  return s;
}

static void testWireFormat()
{
  std::printf("wire format\n");

  check(sizeof(SpoolRecord) == 40, "record is 40 bytes");

  float v[3] = {235.3f, 235.6f, 234.0f};
  float i[4] = {27.0f, 18.88f, 16.04f, 10.84f};
  float pf[3] = {0.98f, 1.0f, 0.97f};
  TransformerSample s = mkSample(v, i, pf, 50.0f);

  SpoolRecord r = encodeSample(s, 1800000000u);

  checkNear(recVoltage(r, 0), 235.3f, 0.05f, "voltage round trips");
  checkNear(recCurrent(r, CH_R), 27.0f, 0.005f, "R current round trips");
  checkNear(recCurrent(r, CH_Y), 18.88f, 0.005f, "Y current round trips");
  checkNear(recCurrent(r, CH_N), 10.84f, 0.005f, "neutral current round trips");
  checkNear(recPf(r, 0), 0.98f, 0.0025f, "power factor round trips");
  checkNear(recPf(r, 1), 1.0f, 0.0025f, "unity power factor round trips");
  checkNear(recFrequency(r), 50.0f, 0.005f, "frequency round trips");
  checkNear(recEnergy(r, 0), 10.0f, 0.005f, "energy round trips");

  check((r.flags & FLAG_CLOCK_OK) != 0, "clock flag set when epoch supplied");
  check((r.flags & FLAG_SATURATED) == 0, "no saturation on normal values");
  check((r.flags & FLAG_CH_R_OK) && (r.flags & FLAG_CH_N_OK),
        "validity flags follow the sample");

  // Power is recomputed on decode rather than spooled.
  checkNear(recPower(r, 0), 235.3f * 27.0f * 0.98f, 1.0f,
            "power recomputed from V, I and pf");

  // Clock not synced.
  SpoolRecord r0 = encodeSample(s, 0);
  check((r0.flags & FLAG_CLOCK_OK) == 0, "clock flag clear when epoch is zero");

  // ---- saturation, not wrapping ----
  float big[4] = {700.0f, 20.0f, 20.0f, 30.0f};
  TransformerSample sbig = mkSample(v, big, pf, 50.0f);
  SpoolRecord rbig = encodeSample(sbig, 1u);
  check((rbig.flags & FLAG_SATURATED) != 0, "over-range sets the saturation flag");
  check(recCurrent(rbig, CH_R) > 650.0f,
        "over-range saturates high instead of wrapping low");

  // ---- invalid channels ----
  TransformerSample sbad = mkSample(v, i, pf, 50.0f);
  sbad.ch[CH_N].valid = false;
  SpoolRecord rbad = encodeSample(sbad, 1u);
  check((rbad.flags & FLAG_CH_N_OK) == 0, "invalid neutral clears its flag");
  check((rbad.flags & FLAG_CH_R_OK) != 0, "other channels unaffected");

  // ---- NaN must not become a huge integer ----
  float nanI[4] = {NAN, 18.0f, 16.0f, 10.0f};
  TransformerSample snan = mkSample(v, nanI, pf, 50.0f);
  SpoolRecord rnan = encodeSample(snan, 1u);
  check(r.i_cA[CH_R] != 0 && rnan.i_cA[CH_R] == 0, "NaN current encodes as zero");
}

// =====================================================================
//  Against the real capture
// =====================================================================

struct Row
{
  float v[3], i[3], pf[3], f[3], i_n;
};

static bool loadCapture(const std::string &path, std::vector<Row> &out,
                        int &rejected)
{
  std::ifstream in(path);
  if (!in) return false;

  std::string line;
  if (!std::getline(in, line)) return false; // header

  rejected = 0;
  while (std::getline(in, line))
  {
    std::stringstream ss(line);
    std::string cell;
    std::vector<std::string> c;
    while (std::getline(ss, cell, ',')) c.push_back(cell);
    if (c.size() < 20) continue;

    Row r;
    try
    {
      // timestamp,v1,i1,p1,e1,f1,pf1,v2,i2,p2,e2,f2,pf2,v3,i3,p3,e3,f3,pf3,i_n
      r.v[0] = std::stof(c[1]);  r.i[0] = std::stof(c[2]);
      r.f[0] = std::stof(c[5]);  r.pf[0] = std::stof(c[6]);
      r.v[1] = std::stof(c[7]);  r.i[1] = std::stof(c[8]);
      r.f[1] = std::stof(c[11]); r.pf[1] = std::stof(c[12]);
      r.v[2] = std::stof(c[13]); r.i[2] = std::stof(c[14]);
      r.f[2] = std::stof(c[17]); r.pf[2] = std::stof(c[18]);
      r.i_n = std::stof(c[19]);
    }
    catch (...)
    {
      rejected++;
      continue;
    }

    ChannelReading a = mkPhase(r.v[0], r.i[0], r.f[0], r.pf[0]);
    ChannelReading b = mkPhase(r.v[1], r.i[1], r.f[1], r.pf[1]);
    ChannelReading d = mkPhase(r.v[2], r.i[2], r.f[2], r.pf[2]);
    ChannelReading n;
    std::memset(&n, 0, sizeof(n));
    n.current = r.i_n;

    if (!phaseChannelPlausible(a) || !phaseChannelPlausible(b) ||
        !phaseChannelPlausible(d) || !neutralChannelPlausible(n))
    {
      rejected++;
      continue;
    }

    out.push_back(r);
  }
  return true;
}

static void testAgainstCapture(const std::string &path)
{
  std::printf("against the real capture\n");

  std::vector<Row> rows;
  int rejected = 0;
  if (!loadCapture(path, rows, rejected))
  {
    std::printf("  SKIP  capture not found at %s\n", path.c_str());
    return;
  }

  std::printf("  loaded %zu clean rows, gate rejected %d\n", rows.size(), rejected);
  check(!rows.empty(), "capture has usable rows");
  check(rejected > 0, "gate rejects the known-bad rows in the capture");
  check(rejected < (int)rows.size() / 100,
        "gate rejects well under 1% of the capture");

  // ---- quantisation error over real values ----
  double maxCurErr = 0, maxVErr = 0, maxPfErr = 0, sumCurErr = 0;
  int saturated = 0;

  for (const Row &r : rows)
  {
    float v[3] = {r.v[0], r.v[1], r.v[2]};
    float i[4] = {r.i[0], r.i[1], r.i[2], r.i_n};
    float pf[3] = {r.pf[0], r.pf[1], r.pf[2]};
    TransformerSample s = mkSample(v, i, pf, r.f[0]);
    SpoolRecord rec = encodeSample(s, 1800000000u);

    if (rec.flags & FLAG_SATURATED) saturated++;

    for (int k = 0; k < 3; k++)
    {
      maxVErr = std::max(maxVErr, (double)std::fabs(recVoltage(rec, k) - v[k]));
      maxPfErr = std::max(maxPfErr, (double)std::fabs(recPf(rec, k) - pf[k]));
    }
    for (int k = 0; k < CH_COUNT; k++)
    {
      double e = std::fabs(recCurrent(rec, k) - i[k]);
      maxCurErr = std::max(maxCurErr, e);
      sumCurErr += e;
    }
  }

  std::printf("  quantisation: max current err %.4f A, mean %.7f A\n", maxCurErr,
              sumCurErr / (rows.size() * CH_COUNT));
  std::printf("  quantisation: max voltage err %.4f V, max pf err %.5f\n", maxVErr,
              maxPfErr);
  std::printf("  saturated records: %d\n", saturated);

  check(maxCurErr <= 0.005001, "current quantisation stays within half an LSB");
  check(maxVErr <= 0.0501, "voltage quantisation stays within half an LSB");
  check(maxPfErr <= 0.0025001, "pf quantisation stays within half an LSB");
  check(saturated == 0, "no record in the capture saturates the wire format");

  // ---- neutral model against the measured neutral ----
  double sumAbs = 0, sumSigned = 0, sumSq = 0;
  for (const Row &r : rows)
  {
    double e = expectedNeutralCurrent(r.i[0], r.i[1], r.i[2]) - r.i_n;
    sumAbs += std::fabs(e);
    sumSigned += e;
    sumSq += e * e;
  }
  double mae = sumAbs / rows.size();
  double bias = sumSigned / rows.size();
  double rmse = std::sqrt(sumSq / rows.size());

  std::printf("  neutral model: MAE %.2f A, bias %+.2f A, RMSE %.2f A\n", mae, bias,
              rmse);

  // These bounds are what the model actually achieves on this feeder.
  // They are regression guards: if a change to the formula or the scaling
  // moves them, the firmware is no longer consistent with the data the
  // optimisation engine was characterised against.
  check(mae < 5.0, "neutral model MAE under 5 A on real data");
  check(std::fabs(bias) < 3.0, "neutral model bias under 3 A on real data");
  check(rmse < 6.0, "neutral model RMSE under 6 A on real data");
}

// =====================================================================

int main(int argc, char **argv)
{
  std::printf("==== DTMS host tests ====\n\n");

  testNeutralFormula();
  testCtScaling();
  testPlausibility();
  testWireFormat();

  std::string capture = argc > 1 ? argv[1] : "../../substation_1_data (6).csv";
  testAgainstCapture(capture);

  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
