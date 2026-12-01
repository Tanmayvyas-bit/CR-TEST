#pragma once

// =====================================================================
//  OTA decision logic — dependency free, host tested
//
//  Version comparison, digest handling and block planning. Kept out of
//  ota.h so it can be tested without an ESP32, because every one of
//  these is a silent-failure site: an off-by-one in the block plan
//  flashes a corrupt image, and a wrong version comparison either loops
//  forever or never updates.
// =====================================================================

#include <stdint.h>
#include <stddef.h>
#include <string.h>

// ---------------------------------------------------------------------
//  Semantic version comparison
//
//  Must agree with semverGt() in website/backend/server.js, which drives
//  the server's decision to advertise an update. If the two disagree the
//  device either refuses an update the server keeps offering, or accepts
//  one it should not, and both present as an OTA loop.
// ---------------------------------------------------------------------
inline void otaParseVersion(const char *s, int out[3])
{
  out[0] = out[1] = out[2] = 0;
  if (!s) return;

  int field = 0;
  int value = 0;
  bool anyDigit = false;

  for (const char *p = s; field < 3; p++)
  {
    if (*p >= '0' && *p <= '9')
    {
      value = value * 10 + (*p - '0');
      anyDigit = true;
      continue;
    }

    out[field] = anyDigit ? value : 0;
    value = 0;
    anyDigit = false;

    // A dot advances to the next field; anything else (including the
    // terminator, or a '-' starting a prerelease tag) ends parsing.
    if (*p != '.') break;
    field++;
  }
}

inline bool otaVersionGreater(const char *a, const char *b)
{
  int va[3], vb[3];
  otaParseVersion(a, va);
  otaParseVersion(b, vb);

  for (int i = 0; i < 3; i++)
  {
    if (va[i] > vb[i]) return true;
    if (va[i] < vb[i]) return false;
  }
  return false;
}

inline bool otaVersionEqual(const char *a, const char *b)
{
  int va[3], vb[3];
  otaParseVersion(a, va);
  otaParseVersion(b, vb);
  return va[0] == vb[0] && va[1] == vb[1] && va[2] == vb[2];
}

// A version string the device is willing to act on.
inline bool otaVersionPlausible(const char *s)
{
  if (!s || !*s) return false;

  size_t len = strlen(s);
  if (len > 15) return false; // must fit the NVS field

  int dots = 0, digits = 0;
  for (const char *p = s; *p; p++)
  {
    if (*p == '.') dots++;
    else if (*p >= '0' && *p <= '9') digits++;
    else return false; // no prerelease tags: the server enforces x.y.z
  }
  return dots == 2 && digits >= 3;
}

// ---------------------------------------------------------------------
//  SHA-256 digest handling
// ---------------------------------------------------------------------
inline bool otaIsHexDigest(const char *s)
{
  if (!s) return false;
  size_t n = 0;
  for (const char *p = s; *p; p++, n++)
  {
    bool hex = (*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') ||
               (*p >= 'A' && *p <= 'F');
    if (!hex) return false;
  }
  return n == 64;
}

inline void otaDigestToHex(const uint8_t digest[32], char out[65])
{
  static const char *hex = "0123456789abcdef";
  for (int i = 0; i < 32; i++)
  {
    out[i * 2] = hex[(digest[i] >> 4) & 0x0F];
    out[i * 2 + 1] = hex[digest[i] & 0x0F];
  }
  out[64] = '\0';
}

// Case-insensitive fixed-length compare of two hex digests.
inline bool otaDigestMatches(const char *expectedHex, const uint8_t actual[32])
{
  if (!otaIsHexDigest(expectedHex)) return false;

  char actualHex[65];
  otaDigestToHex(actual, actualHex);

  for (int i = 0; i < 64; i++)
  {
    char e = expectedHex[i];
    if (e >= 'A' && e <= 'F') e = (char)(e - 'A' + 'a');
    if (e != actualHex[i]) return false;
  }
  return true;
}

// ---------------------------------------------------------------------
//  Block planning for HTTP range downloads
//
//  The server exposes ?start=&end= on the firmware download endpoint and
//  answers with 206 plus a Content-Range. The old firmware never used
//  it, and instead re-fetched the whole object repeatedly while trying to
//  read at increasing offsets out of the modem's own buffer. Range
//  requests make each block an independent, bounded, retryable
//  transaction, and cap the modem buffer at one block.
//
//  The endpoint treats `end` as exclusive: it slices [start, end).
// ---------------------------------------------------------------------
struct OtaBlock
{
  size_t start;  // inclusive
  size_t end;    // exclusive
  size_t length;
};

inline size_t otaBlockCount(size_t totalSize, size_t blockSize)
{
  if (totalSize == 0 || blockSize == 0) return 0;
  return (totalSize + blockSize - 1) / blockSize;
}

inline bool otaPlanBlock(size_t totalSize, size_t blockSize, size_t index,
                         OtaBlock &out)
{
  if (blockSize == 0) return false;
  size_t start = index * blockSize;
  if (start >= totalSize) return false;

  size_t end = start + blockSize;
  if (end > totalSize) end = totalSize;

  out.start = start;
  out.end = end;
  out.length = end - start;
  return true;
}

// Plan the next block from a byte offset, so a resumed download does not
// have to track block indices.
inline bool otaPlanFrom(size_t totalSize, size_t blockSize, size_t offset,
                        OtaBlock &out)
{
  if (blockSize == 0 || offset >= totalSize) return false;

  size_t end = offset + blockSize;
  if (end > totalSize) end = totalSize;

  out.start = offset;
  out.end = end;
  out.length = end - offset;
  return true;
}

// ---------------------------------------------------------------------
//  Attempt budget
//
//  A broken image that the server still advertises as latest will be
//  downloaded, flashed, rolled back and downloaded again indefinitely.
//  The old firmware had no such guard and polled every 60 s, so a bad
//  release would burn cellular data on the whole fleet until someone
//  noticed. After this many failures for one version, stop trying it.
// ---------------------------------------------------------------------
static const uint8_t OTA_MAX_ATTEMPTS_PER_VERSION = 3;

inline bool otaAttemptsExhausted(const char *candidateVersion,
                                 const char *failedVersion, uint8_t failedCount)
{
  if (!failedVersion || !*failedVersion) return false;
  if (!otaVersionEqual(candidateVersion, failedVersion)) return false;
  return failedCount >= OTA_MAX_ATTEMPTS_PER_VERSION;
}
