// =====================================================================
//  Host tests for firmware/dtms/ota_logic.h
//
//  Version comparison, digest handling and range-block planning. Each of
//  these fails silently in the field: a wrong version comparison either
//  loops the OTA forever or never updates, an off-by-one in the block
//  plan flashes a corrupt image, and a digest comparison that is wrong in
//  the permissive direction defeats the entire point of having one.
//
//  Build and run:
//      cd firmware/test && make
// =====================================================================

#include "../dtms/ota_logic.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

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

// =====================================================================
//  Version comparison
// =====================================================================

static void testVersionCompare()
{
  std::printf("version comparison\n");

  check(otaVersionGreater("3.0.1", "3.0.0"), "patch bump is greater");
  check(otaVersionGreater("3.1.0", "3.0.9"), "minor outranks patch");
  check(otaVersionGreater("4.0.0", "3.99.99"), "major outranks minor");
  check(!otaVersionGreater("3.0.0", "3.0.0"), "equal is not greater");
  check(!otaVersionGreater("3.0.0", "3.0.1"), "older is not greater");
  check(!otaVersionGreater("2.0.0", "3.0.0"), "downgrade is not greater");

  // Multi-digit fields must not compare lexicographically.
  check(otaVersionGreater("3.0.10", "3.0.9"), "10 > 9, not string order");
  check(otaVersionGreater("3.10.0", "3.9.0"), "minor 10 > 9");
  check(otaVersionGreater("10.0.0", "9.0.0"), "major 10 > 9");

  check(otaVersionEqual("3.0.0", "3.0.0"), "equal versions");
  check(!otaVersionEqual("3.0.0", "3.0.1"), "unequal versions");

  // Short and malformed forms degrade to zeros rather than garbage.
  check(otaVersionEqual("3.0", "3.0.0"), "missing patch reads as zero");
  check(otaVersionEqual("3", "3.0.0"), "bare major reads as zero");
  check(!otaVersionGreater("", "0.0.0"), "empty is not greater than zero");

  // This is the agreement that matters: semverGt() in server.js drives
  // the decision to advertise an update, and otaVersionGreater() drives
  // the decision to accept it. If they disagree the device either
  // refuses an update the server keeps offering, or accepts one it
  // should not. Both present as an OTA loop.
  // Expectations are what server.js actually computes, including its
  // treatment of a missing field: `pa[i] || 0` makes "1.0" equal to
  // "1.0.0", so neither is greater than the other.
  struct Case { const char *a; const char *b; bool want; };
  static const Case serverParity[] = {
      {"2.0.0", "1.9.9", true},   {"1.9.9", "2.0.0", false},
      {"3.0.0", "3.0.0", false},  {"0.0.1", "0.0.0", true},
      {"1.0.0", "1.0", false},    {"1.0", "1.0.0", false},
      {"3.0.10", "3.0.2", true},  {"3.1.0", "3.0.10", true},
  };
  for (const Case &c : serverParity)
  {
    char what[96];
    std::snprintf(what, sizeof(what), "server parity: %s > %s is %s", c.a, c.b,
                  c.want ? "true" : "false");
    check(otaVersionGreater(c.a, c.b) == c.want, what);
  }
}

static void testVersionPlausible()
{
  std::printf("version validation\n");

  check(otaVersionPlausible("3.0.0"), "accepts x.y.z");
  check(otaVersionPlausible("10.20.30"), "accepts multi-digit fields");

  check(!otaVersionPlausible(""), "rejects empty");
  check(!otaVersionPlausible(nullptr), "rejects null");
  check(!otaVersionPlausible("3.0"), "rejects a missing field");
  check(!otaVersionPlausible("3.0.0.1"), "rejects a fourth field");
  check(!otaVersionPlausible("3.0.0-beta"), "rejects a prerelease tag");
  check(!otaVersionPlausible("v3.0.0"), "rejects a leading v");
  check(!otaVersionPlausible("../../etc"), "rejects path traversal");
  check(!otaVersionPlausible("3.0.0; rm -rf /"), "rejects injected text");
  check(!otaVersionPlausible("1.2.34567890123456"), "rejects an overlong string");
}

// =====================================================================
//  Digest handling
// =====================================================================

static void testDigest()
{
  std::printf("sha256 digest handling\n");

  const char *valid = "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855";
  check(otaIsHexDigest(valid), "accepts a 64-char lowercase digest");
  check(otaIsHexDigest("E3B0C44298FC1C149AFBF4C8996FB92427AE41E4649B934CA495991B7852B855"),
        "accepts uppercase");

  check(!otaIsHexDigest(""), "rejects empty");
  check(!otaIsHexDigest(nullptr), "rejects null");
  check(!otaIsHexDigest("abc123"), "rejects a short digest");
  check(!otaIsHexDigest("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b8"),
        "rejects 62 chars");
  check(!otaIsHexDigest("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b85zz"),
        "rejects non-hex characters");

  // Round trip through the hex formatter.
  uint8_t digest[32];
  for (int i = 0; i < 32; i++) digest[i] = (uint8_t)(i * 7 + 3);
  char hex[65];
  otaDigestToHex(digest, hex);
  check(std::strlen(hex) == 64, "formatter emits exactly 64 chars");
  check(otaIsHexDigest(hex), "formatter output validates");
  check(otaDigestMatches(hex, digest), "formatted digest matches its source");

  // All-zero and all-FF edges.
  uint8_t zeros[32] = {};
  char zhex[65];
  otaDigestToHex(zeros, zhex);
  check(std::strcmp(zhex, "0000000000000000000000000000000000000000000000000000000000000000") == 0,
        "zero digest formats as 64 zeros");

  uint8_t ff[32];
  std::memset(ff, 0xFF, sizeof(ff));
  char fhex[65];
  otaDigestToHex(ff, fhex);
  check(std::strcmp(fhex, "ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff") == 0,
        "0xFF digest formats as 64 f");

  // Case insensitivity on the expected side.
  char upper[65];
  for (int i = 0; i < 64; i++)
  {
    char c = hex[i];
    upper[i] = (c >= 'a' && c <= 'f') ? (char)(c - 'a' + 'A') : c;
  }
  upper[64] = '\0';
  check(otaDigestMatches(upper, digest), "uppercase expected digest matches");

  // The failure direction that actually matters: a mismatch must be
  // rejected. A single flipped nibble is the realistic corruption case.
  char tampered[65];
  std::strcpy(tampered, hex);
  tampered[0] = (tampered[0] == 'a') ? 'b' : 'a';
  check(!otaDigestMatches(tampered, digest), "rejects a one-nibble difference");

  tampered[0] = hex[0];
  tampered[63] = (hex[63] == 'a') ? 'b' : 'a';
  check(!otaDigestMatches(tampered, digest), "rejects a difference in the last nibble");

  check(!otaDigestMatches("", digest), "rejects an empty expected digest");
  check(!otaDigestMatches(nullptr, digest), "rejects a null expected digest");
  check(!otaDigestMatches("abc", digest), "rejects a truncated expected digest");

  uint8_t other[32];
  std::memset(other, 0x5A, sizeof(other));
  check(!otaDigestMatches(hex, other), "rejects a wholly different image");
}

// =====================================================================
//  Range-block planning
// =====================================================================

static void testBlockPlanning()
{
  std::printf("range block planning\n");

  const size_t BLK = 32768;

  check(otaBlockCount(0, BLK) == 0, "empty image has no blocks");
  check(otaBlockCount(1, BLK) == 1, "one byte is one block");
  check(otaBlockCount(BLK, BLK) == 1, "exactly one block");
  check(otaBlockCount(BLK + 1, BLK) == 2, "one byte over rounds up");
  check(otaBlockCount(BLK * 4, BLK) == 4, "exact multiple");
  check(otaBlockCount(1000000, BLK) == 31, "1 MB image");
  check(otaBlockCount(1000, 0) == 0, "zero block size yields no blocks");

  // ---- full coverage with no gaps and no overlaps ----
  // This is the property that matters. Update.write() is an append-only
  // stream, so a gap or an overlap in the plan does not fail loudly: it
  // flashes a shifted image that passes the length check.
  for (size_t total : {(size_t)1, (size_t)100, BLK - 1, BLK, BLK + 1,
                       BLK * 3, BLK * 3 + 17, (size_t)1048576, (size_t)999983})
  {
    size_t covered = 0;
    size_t expectNextStart = 0;
    bool contiguous = true;
    size_t n = otaBlockCount(total, BLK);

    for (size_t i = 0; i < n; i++)
    {
      OtaBlock b;
      if (!otaPlanBlock(total, BLK, i, b)) { contiguous = false; break; }
      if (b.start != expectNextStart) { contiguous = false; break; }
      if (b.end != b.start + b.length) { contiguous = false; break; }
      if (b.length == 0 || b.length > BLK) { contiguous = false; break; }
      if (b.end > total) { contiguous = false; break; }
      covered += b.length;
      expectNextStart = b.end;
    }

    char what[112];
    std::snprintf(what, sizeof(what),
                  "size %zu: %zu blocks tile the image exactly", total, n);
    check(contiguous && covered == total && expectNextStart == total, what);

    // One past the last block must not plan.
    OtaBlock past;
    std::snprintf(what, sizeof(what), "size %zu: block %zu does not exist",
                  total, n);
    check(!otaPlanBlock(total, BLK, n, past), what);
  }

  // ---- the final short block ----
  OtaBlock b;
  check(otaPlanBlock(BLK * 2 + 100, BLK, 2, b) && b.length == 100 &&
            b.start == BLK * 2 && b.end == BLK * 2 + 100,
        "final partial block is sized to the remainder");

  // ---- resume from an arbitrary offset ----
  check(otaPlanFrom(100000, BLK, 0, b) && b.start == 0 && b.length == BLK,
        "resume from zero gives a full block");
  check(otaPlanFrom(100000, BLK, 1000, b) && b.start == 1000 && b.end == 1000 + BLK,
        "resume honours an unaligned offset");
  check(otaPlanFrom(100000, BLK, 99000, b) && b.length == 1000 && b.end == 100000,
        "resume near the end is clamped to the image");
  check(!otaPlanFrom(100000, BLK, 100000, b), "resume at exactly the end stops");
  check(!otaPlanFrom(100000, BLK, 200000, b), "resume past the end stops");
  check(!otaPlanFrom(100000, 0, 0, b), "zero block size never plans");

  // Resuming repeatedly from written-so-far must tile the image too,
  // which is how otaRun() actually drives it.
  size_t offset = 0, iterations = 0;
  const size_t total = 300000;
  while (otaPlanFrom(total, BLK, offset, b) && iterations < 1000)
  {
    check(b.start == offset, "resume loop starts where the last block ended");
    offset = b.end;
    iterations++;
  }
  check(offset == total, "resume loop covers the whole image");
  check(iterations == otaBlockCount(total, BLK),
        "resume loop uses the expected number of blocks");
}

// =====================================================================
//  Attempt budget
// =====================================================================

static void testAttemptBudget()
{
  std::printf("attempt budget\n");

  check(!otaAttemptsExhausted("3.0.1", "", 0), "no recorded failure, go ahead");
  check(!otaAttemptsExhausted("3.0.1", nullptr, 0), "null failure record");
  check(!otaAttemptsExhausted("3.0.1", "3.0.1", 1), "one failure, retry");
  check(!otaAttemptsExhausted("3.0.1", "3.0.1", 2), "two failures, retry");
  check(otaAttemptsExhausted("3.0.1", "3.0.1", 3), "three failures, stop");
  check(otaAttemptsExhausted("3.0.1", "3.0.1", 99), "well past budget, stop");

  // A different version is not blocked by the previous one's failures,
  // so shipping a fix immediately unblocks the fleet.
  check(!otaAttemptsExhausted("3.0.2", "3.0.1", 99),
        "a newer version is not blocked by the old failure");
  check(!otaAttemptsExhausted("3.0.0", "3.0.1", 99),
        "a different version is not blocked");

  check(otaAttemptsExhausted("3.0.1", "3.0.1.0", 3),
        "version match ignores trailing zero fields");
}

// =====================================================================

int main()
{
  std::printf("==== OTA logic host tests ====\n\n");

  testVersionCompare();
  testVersionPlausible();
  testDigest();
  testBlockPlanning();
  testAttemptBudget();

  std::printf("\n%d checks, %d failures\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
