// SPDX-License-Identifier: GPL-3.0-or-later
// Unit tests for the Vevor 7-in-1 decoder — run WITHOUT hardware.

// Built by tests/run_tests.sh with the compiler in .venv-dev (zig c++). Test frames come from
// tests/frames.py (an independent Python encoder): C++ and Python start from the same spec but
// are written separately, so agreement between them is a real check, not a restatement.

// Usage: tests/test_decoder   (exit code 0 = all passed)

#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "vevor_protocol.h"
#include "vectors.h"
#include "pulses.h"
#include "captures.h"

static int g_failures = 0;
static int g_checks = 0;

static const char *CHECK = "\033[32mOK\033[0m";
static const char *FAIL = "\033[31mFAIL\033[0m";

static void expect(bool condition, const std::string &label) {
  g_checks++;
  if (!condition) {
    g_failures++;
    printf("  [%s] %s\n", FAIL, label.c_str());
  }
}

static void expect_near(float got, float want, float tol, const std::string &label) {
  g_checks++;
  if (std::fabs(got - want) > tol) {
    g_failures++;
    printf("  [%s] %s : got %.3f, wanted %.3f (±%.3f)\n", FAIL, label.c_str(), got, want, tol);
  }
}

// --- 1. Valid frames decode exactly as the encoder announces ------------------
static void test_vectors() {
  printf("Valid and invalid frames (%d scenarios)\n", VEVOR_VECTOR_COUNT);
  for (int i = 0; i < VEVOR_VECTOR_COUNT; i++) {
    const VevorVector &v = VEVOR_VECTORS[i];
    vevor::Frame f;
    const char *reason = "";
    bool ok = vevor::decode(v.raw, f, &reason);

    std::string name(v.name);
    expect(ok == v.valid, name + " : verdict " + (ok ? "valid" : "rejected") +
                                (v.valid ? " (expected valid)" : " (expected rejected, reason " +
                                                                    std::string(reason) + ")"));
    if (!v.valid) {
      expect(std::strlen(reason) > 0, name + " : a reject reason must be provided");
      // The exact reason matters: blaming the wrong plausibility branch ("direction" instead
      // of "wind", e.g.) would otherwise go unnoticed.
      expect(std::strcmp(reason, v.reject_reason) == 0,
             name + " : expected reason '" + std::string(v.reject_reason) + "', got '" +
                 std::string(reason) + "'");
      continue;
    }

    expect(f.id == v.id, name + " : id");
    expect(f.channel == v.channel, name + " : channel");
    expect(f.battery_low == v.battery_low, name + " : battery");
    expect_near(f.temp_c, v.temp_c, 0.06f, name + " : temperature");
    expect(f.humidity == v.humidity, name + " : humidity");
    expect_near(f.wind_kmh, v.wind_kmh, 0.06f, name + " : wind");
    expect_near(f.gust_kmh, v.gust_kmh, 0.06f, name + " : gust");
    expect(f.wind_dir_deg == v.wind_dir_deg, name + " : direction");
    expect_near(f.rain_mm, v.rain_mm, 0.06f, name + " : rain");
    expect(f.uv_index == v.uv, name + " : UV");
    expect(f.lux == v.lux, name + " : lux");
    expect(f.tx_counter == v.tx_counter, name + " : TX counter");
  }
}

// --- 2. rtl_433 reference frame, expected hard-coded ---------------------------
// Expected values computed BY HAND from the rtl_433 source (src/devices/vevor_7in1.c)
// and the frame bytes: the EXTERNAL ANCHOR of decoding.

// A formula error shared by the Python encoder (tests/frames.py) and the C++ would pass the
// whole suite. Useful bytes after the -1 on bytes 8, 9, 11, 12, 13, 14, 16, 17:

//   wind = ((b8<<8)|b9)/8.333f = 13/8.333 = 1.56 km/h ; gust = b10/1.25f = 3/1.25 = 2.4 km/h
//   rain = ((b13<<8)|b14)*0.233f = 55*0.233 = 12.8 mm
//   lux  = (b16<<8)|b17, ×10 if bit 15 set = 14457 lx
static void test_rtl433_reference() {
  printf("rtl_433 reference frame (values computed by hand from the rtl_433 source)\n");
  const uint8_t raw[21] = {0xaa, 0x00, 0xf8, 0xf7, 0x9d, 0x02, 0xe3, 0x32, 0x01, 0x0e, 0x03,
                           0x02, 0x0b, 0x01, 0x38, 0x02, 0x39, 0x7a, 0x86, 0xe0, 0x87};
  vevor::Frame f;
  const char *reason = "";
  expect(vevor::decode(raw, f, &reason), "the reference frame must be accepted");
  expect(f.id == 0xf8f7, "id = 0xf8f7");
  expect(f.temp_c > 23.8f && f.temp_c < 24.0f, "temperature = 23.9 °C");
  expect(f.humidity == 50, "humidity = 50 %");
  expect_near(f.wind_kmh, 1.6f, 0.06f, "wind = 1.6 km/h (13 ticks / 8.333f)");
  expect_near(f.gust_kmh, 2.4f, 0.06f, "gust = 2.4 km/h (3 ticks / 1.25f)");
  expect(f.wind_dir_deg == 266, "direction = 266°");
  expect_near(f.rain_mm, 12.8f, 0.06f, "rain = 12.8 mm (55 ticks × 0.233f)");
  expect(f.uv_index == 1, "UV = 1");
  expect(f.lux == 14457, "lux = 14457 lx");
  expect(f.tx_counter == 0x86, "TX counter = 0x86");
  expect(f.battery_low, "low battery (0x9d)");
}

// --- 2ter. EXTERNAL ANCHOR of the "lux ×10" branch (bit 15 set) -----------------
// The rtl_433 frame above has bit 15 CLEAR (×1 path), so the ×10 branch had no external
// anchor: a factor error shared by the Python encoder and the C++ would self-validate.

// Here the 21 bytes are HARD-CODED and the expected value COMPUTED BY HAND:
//   lux target = 98000 lx (≥ 0x8000 → ×10), lux_raw = 0x8000 | (98000/10) = 0xA648

//   encode b[16]=((0xA648>>8)+1)&0xFF=0xA7 ; b[17]=((0xA648&0xFF)+1)&0xFF=0x49
//   decode (0xA7-1)=0xA6, (0x49-1)=0x48 → 0xA648, bit 15 set → 0x2648×10 = 98000 lx
static void test_lux_x10_anchor() {
  printf("External anchor of the lux ×10 branch (value computed by hand)\n");
  const uint8_t raw[21] = {0xaa, 0x00, 0x1a, 0x2b, 0x1d, 0x02, 0xac, 0x48, 0x01, 0x1c, 0x07,
                           0x01, 0xd7, 0x01, 0x37, 0x0c, 0xa7, 0x49, 0x40, 0x72, 0x41};
  vevor::Frame f;
  const char *reason = "";
  expect(vevor::decode(raw, f, &reason), "the lux ×10 frame must be accepted");
  expect(f.lux == 98000, "lux = 98000 lx ((0xA648 & 0x7FFF) × 10 = 9800 × 10, by hand)");
}

// --- 2bis. Plausibility gate: a "well-formed" but false frame ------------------
// Two REAL frames from a one-hour window (logs/fenetre_1h_cond) passed header + checksum +
// counter yet showed impossible directions (779°, 835°): one-bit shift at extraction.

// They must be REJECTED, not published — the only guard between "coherent" and "correct".
static void test_plausibility() {
  printf("Plausibility gate (false but well-formed frames)\n");
  vevor::Frame f;
  const char *reason = "";

  // Healthy frame from the same window, just before the first faulty frame.
  const uint8_t good[21] = {0xaa, 0x00, 0x84, 0xcb, 0x16, 0x02, 0xb9, 0x38, 0x01, 0x3a, 0x0e,
                             0x02, 0x22, 0x01, 0xff, 0x06, 0x9a, 0x2d, 0x95, 0xd1, 0x96};
  expect(vevor::decode(good, f, &reason), "healthy frame accepted");
  expect(f.wind_dir_deg == 289, "healthy frame: direction 289°");
  expect_near(f.rain_mm, 59.2f, 0.06f, "healthy frame: rain 59.2 mm");

  // Faulty frame #1: direction 779°, rain 178.2 mm, wind 34.2 km/h.
  const uint8_t bogus1[21] = {0xaa, 0x00, 0x84, 0xcb, 0x16, 0x02, 0xbb, 0x38, 0x02, 0x1e, 0x10,
                               0x04, 0x44, 0x03, 0xfe, 0x0b, 0x2f, 0x6e, 0x09, 0x2e, 0x0a};
  expect(!vevor::decode(bogus1, f, &reason),
         "one-bit-shift frame #1 rejected (direction 779° impossible)");
  expect(std::strcmp(reason, "direction") == 0, "reject reason = direction, not a silent rejection");
  // `f` was just filled by a VALID frame above: a rejected frame must NOT stay marked
  // valid (`out.valid` used to be set BEFORE the plausibility gate).
  expect(!f.valid, "rejected frame: `valid` stays false (no residual marking)");

  // Faulty frame #2: direction 835°, same signature.
  const uint8_t bogus2[21] = {0xaa, 0x00, 0x84, 0xcb, 0x16, 0x02, 0xba, 0x38, 0x02, 0x62, 0x24,
                               0x04, 0x0c, 0x03, 0xfe, 0x0d, 0x32, 0x3f, 0xad, 0xc7, 0xae};
  expect(!vevor::decode(bogus2, f, &reason), "one-bit-shift frame #2 rejected (direction 835°)");
}

// --- 3. Robustness: degenerate inputs ------------------------------------------
static void test_robustness() {
  printf("Robustness\n");
  vevor::Frame f;
  const char *reason = "";

  // All bytes 0xAA: the decoder must not accept garbage.
  uint8_t garbage[21];
  std::memset(garbage, 0xAA, sizeof(garbage));
  expect(!vevor::decode(garbage, f, &reason), "21 bytes 0xAA rejected");

  std::memset(garbage, 0x00, sizeof(garbage));
  expect(!vevor::decode(garbage, f, &reason), "21 bytes 0x00 rejected");

  // A single flipped checksum bit must invalidate the frame.
  uint8_t raw[21] = {0xaa, 0x00, 0xf8, 0xf7, 0x9d, 0x02, 0xe3, 0x32, 0x01, 0x0e, 0x03,
                     0x02, 0x0b, 0x01, 0x38, 0x02, 0x39, 0x7a, 0x86, 0xe0, 0x87};
  raw[7] ^= 0x01;  // humidity altered, checksum unchanged
  expect(!vevor::decode(raw, f, &reason), "flipped bit → checksum detects the corruption");
}

// --- 4. The reject reason must be usable in logs -------------------------------
static void test_reasons() {
  printf("Reject reasons (usable by the loop and by eval_frames.py)\n");
  vevor::Frame f;
  const char *reason = "";

  uint8_t bad_header[21] = {0};
  std::memset(bad_header, 0, sizeof(bad_header));
  bad_header[0] = 0xAB;
  expect(!vevor::decode(bad_header, f, &reason) && std::strcmp(reason, "header") == 0,
         "invalid header -> reason 'header'");

  const uint8_t good[21] = {0xaa, 0x00, 0xf8, 0xf7, 0x9d, 0x02, 0xe3, 0x32, 0x01, 0x0e, 0x03,
                            0x02, 0x0b, 0x01, 0x38, 0x02, 0x39, 0x7a, 0x86, 0xe0, 0x87};
  uint8_t broken[21];
  std::memcpy(broken, good, sizeof(good));
  broken[19] ^= 0xFF;
  expect(!vevor::decode(broken, f, &reason) && std::strcmp(reason, "checksum") == 0,
         "invalid checksum -> reason 'checksum'");

  std::memcpy(broken, good, sizeof(good));
  broken[20] = 0x00;
  expect(!vevor::decode(broken, f, &reason) && std::strcmp(reason, "tx_counter") == 0,
         "inconsistent counter -> reason 'tx_counter'");
}

// --- 5. Full chain pulses → bits → frame (async path, no hardware) ---------------
// The real on-board chain: `remote_receiver` delivers signed pulse durations and the decoder
// must recover the frame; durations come from the Python encoder (tests/frames.py --pulses).
static void test_pulse_chain() {
  printf("Pulse chain -> frame (%d scenarios, periods tried by the firmware)\n",
         VEVOR_PULSE_COUNT);
  std::vector<uint8_t> bits(vevor::MAX_BITS);
  for (int i = 0; i < VEVOR_PULSE_COUNT; i++) {
    const VevorPulseScenario &s = VEVOR_PULSE_VECTORS[i];
    uint8_t raw[vevor::FRAME_BYTES];
    int32_t period_used = 0;
    bool inverted = false;
    const bool ok =
        vevor::decode_timings(s.timings, s.count, vevor::PERIOD_CANDIDATES,
                              vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(), raw,
                              &period_used, &inverted);
    std::string name(s.name);
    expect(ok == s.valid, name + " : extraction " + (ok ? "successful" : "empty") +
                                (s.valid ? " (expected successful)" : " (expected empty)"));
    if (!ok || !s.valid) {
      continue;
    }
    vevor::Frame f;
    const char *reason = "";
    expect(vevor::decode(raw, f, &reason), name + " : the extracted frame must be valid");
    expect(f.id == s.id, name + " : id");
    expect_near(f.temp_c, s.temp_c, 0.06f, name + " : temperature");
    expect_near(f.rain_mm, s.rain_mm, 0.06f, name + " : rain");
    // Polarity retained: printing it proves nothing, it must be exercised — the inverted-
    // polarity scenario must really come out inverted, otherwise the polarity flip is untested.

    // Period retained: NOT required to be "== 90", it comes from the MEASUREMENT on the burst
    // (estimate_period_x10): a plausible 50-150 µs value is required, not a grid member — an
    // unknown board is measured, never assumed. Grid selection: test_period_selection().
    expect(period_used >= vevor::PERIOD_MIN_X10 && period_used <= vevor::PERIOD_MAX_X10,
           name + " : retained period plausible (measured on the burst)");
    const bool want_inverted = name.find("inverted_polarity") != std::string::npos;
    expect(inverted == want_inverted,
           name + " : retained polarity " + (inverted ? "inverted" : "normal"));
    printf("    %-30s retained period %d.%d us, polarity %s\n", s.name,
           (int) (period_used / 10), (int) (period_used % 10),
           inverted ? "inverted" : "normal");
  }
}

// --- 6. Stitching two burst fragments ------------------------------------------
// What RMT really delivers when its hardware memory (96 symbols) is full: TWO fragments.
// The cut falls at a pulse boundary or mid-pulse (same sign → the halves are summed).

// Stitching a WHOLE burst in front of the next one published 60 frames for 31 distinct
// measurements (each TX counter twice): hence MAX_FRAGMENT_TIMINGS, also tested here.
static void test_stitching() {
  printf("Stitching of two burst fragments (RMT cut)\n");
  const VevorPulseScenario *nominal = nullptr;
  for (int i = 0; i < VEVOR_PULSE_COUNT; i++) {
    if (std::strcmp(VEVOR_PULSE_VECTORS[i].name, "pulses_nominal") == 0) {
      nominal = &VEVOR_PULSE_VECTORS[i];
    }
  }
  expect(nominal != nullptr, "the reference nominal scenario exists");
  if (nominal == nullptr) {
    return;
  }

  const int32_t *full = nominal->timings;
  const size_t n = nominal->count;
  std::vector<uint8_t> bits(vevor::MAX_BITS);
  int32_t out[512];
  uint8_t raw[vevor::FRAME_BYTES];
  int32_t period_used = 0;
  bool inverted = false;

  // (1) CLEAN cut at a pulse boundary (different signs at the splice)
  size_t k = n / 2;
  while (k > 1 && k + 1 < n && (full[k - 1] >= 0) == (full[k] >= 0)) {
    k++;
  }
  size_t m = vevor::stitch_fragments(full, k, full + k, n - k, out, 512);
  expect(m == n && std::memcmp(out, full, n * sizeof(int32_t)) == 0,
         "clean cut: stitching gives back exactly the original burst");
  expect(vevor::decode_timings(out, m, vevor::PERIOD_CANDIDATES, vevor::PERIOD_CANDIDATE_COUNT,
                               bits.data(), bits.size(), raw, &period_used, &inverted),
         "clean cut: the frame is recovered after stitching");

  // (2) cut MID-PULSE: both halves share the same sign and are merged
  size_t j = 0;
  for (size_t i = n / 3; i < n; i++) {
    if (full[i] > 170 || full[i] < -170) {
      j = i;
      break;
    }
  }
  expect(j != 0, "a multi-bit pulse was found to cut it in two");
  if (j == 0) {
    return;
  }
  std::vector<int32_t> a(full, full + j + 1);
  std::vector<int32_t> b;
  a[j] = full[j] / 2;              // first half
  b.push_back(full[j] - a[j]);     // second half, SAME sign
  b.insert(b.end(), full + j + 1, full + n);
  m = vevor::stitch_fragments(a.data(), a.size(), b.data(), b.size(), out, 512);
  expect(m == n && std::memcmp(out, full, n * sizeof(int32_t)) == 0,
         "mid-pulse cut: the two halves are merged");
  expect(vevor::decode_timings(out, m, vevor::PERIOD_CANDIDATES, vevor::PERIOD_CANDIDATE_COUNT,
                               bits.data(), bits.size(), raw, &period_used, &inverted),
         "mid-pulse cut: the frame is recovered after stitching");

  // (3) a lone fragment (without its twin) must NOT produce a frame — matching the component,
  //     which only stitches a SHORT capture (MAX_FRAGMENT_TIMINGS)
  expect(!vevor::decode_timings(a.data(), a.size(), vevor::PERIOD_CANDIDATES,
                                vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(), raw,
                                &period_used, &inverted),
         "a lone fragment produces no frame (hence the stitching)");
}

// --- 7. Inter-burst hole: the SKIP must really be exercised ---------------------
// `timings_to_bits` SKIPS an over-long pulse (a hole between bursts) instead of converting
// it to bits. If the skip vanishes (threshold ≥ 8000/90 ≈ 88) the hole adds ~88 zero bits.

// The hole must add NO bit: converting WITH and WITHOUT it must give the same bits.
static void test_hole_skip() {
  printf("Inter-burst hole: the skip is really exercised\n");
  const VevorPulseScenario *hole = nullptr;
  for (int i = 0; i < VEVOR_PULSE_COUNT; i++) {
    if (std::strcmp(VEVOR_PULSE_VECTORS[i].name, "pulses_gap_between_bursts") == 0) {
      hole = &VEVOR_PULSE_VECTORS[i];
    }
  }
  expect(hole != nullptr, "the 'inter-burst hole' scenario exists");
  if (hole == nullptr) {
    return;
  }
  std::vector<int32_t> with(hole->timings, hole->timings + hole->count);
  std::vector<int32_t> without;
  for (int32_t t : with) {
    if (t >= -4000 && t <= 4000) {  // the hole measures -8000: removed for comparison
      without.push_back(t);
    }
  }
  expect(without.size() + 1 == with.size(), "exactly one hole pulse was removed");
  std::vector<uint8_t> bits_with(vevor::MAX_BITS);
  std::vector<uint8_t> bits_without(vevor::MAX_BITS);
  const size_t n_with = vevor::timings_to_bits(with.data(), with.size(), 90, false,
                                               bits_with.data(), bits_with.size());
  const size_t n_without = vevor::timings_to_bits(without.data(), without.size(), 90, false,
                                               bits_without.data(), bits_without.size());
  expect(n_with == n_without,
         "the hole adds no bit (skipped, not converted to ~88 zero bits)");
  expect(n_with == n_without && std::memcmp(bits_with.data(), bits_without.data(), n_with) == 0,
         "the bits obtained are identical with and without the hole");
}

// --- 8. Bit-period selection: candidate scan continues after a failure -----------
// Two properties, independent of the candidate-list ORDER:
//  (1) EACH candidate decodes a burst emitted at ITS period → 88, 89 AND 87 are exercised;

//  (2) the scan CONTINUES after a failing candidate: the long-run burst
//      (pulses_long_frame) is period-sensitive and NOT decodable at 88 µs, so the
//      decoder must reach 90 and succeed.
static void test_period_selection() {
  printf("Bit-period selection (candidate scan)\n");
  std::vector<uint8_t> bits(vevor::MAX_BITS);
  uint8_t raw[vevor::FRAME_BYTES];
  int32_t period_used = 0;
  bool inverted = false;

  // (1) each candidate, ALONE, decodes a burst emitted at its period: we call `try_period`
  // (the "given period" layer), not `decode_timings`, which MEASURES the period first — the fixed
  // grid is now only a fallback, and this test exercises that fallback (test_period_measured).
  int exerces = 0;
  for (int i = 0; i < VEVOR_PULSE_COUNT; i++) {
    const VevorPulseScenario &s = VEVOR_PULSE_VECTORS[i];
    if (!s.valid || s.period_us <= 0) {
      continue;
    }
    period_used = s.period_us * 10;
    const bool ok = vevor::try_period(s.timings, s.count, s.period_us * 10, false, bits.data(),
                                      bits.size(), raw, &inverted, nullptr);
    expect(ok, std::string(s.name) + " : decodable with the ONLY candidate " +
                   std::to_string(s.period_us) + " us");
    if (s.period_us == 88 || s.period_us == 89 || s.period_us == 87) {
      exerces++;
    }
  }
  expect(exerces >= 3, "candidates 88, 89 AND 87 were all really exercised");

  // (2) scan after failure, on the period-sensitive burst.
  const VevorPulseScenario *long_frame = nullptr;
  for (int i = 0; i < VEVOR_PULSE_COUNT; i++) {
    if (std::strcmp(VEVOR_PULSE_VECTORS[i].name, "pulses_long_frame") == 0) {
      long_frame = &VEVOR_PULSE_VECTORS[i];
    }
  }
  expect(long_frame != nullptr, "the long-bit-run scenario exists");
  if (long_frame == nullptr) {
    return;
  }
  const int32_t seul88[1] = {88};
  const int32_t without90[2] = {88, 87};
  const int32_t recherche[2] = {88, 90};
  // We exercise the "given period" layer (`try_period`), which carries the scan;
  // `decode_timings` measures the period first, so using it here would test the measurement,
  // not the fallback.
  period_used = 0;
  expect(!vevor::try_period(long_frame->timings, long_frame->count, seul88[0] * 10, true, bits.data(),
                            bits.size(), raw, &inverted, nullptr),
         "long burst: candidate 88 ALONE fails (it is really period-sensitive)");
  bool reussi = false;
  for (int32_t p : without90) {
    if (vevor::try_period(long_frame->timings, long_frame->count, p * 10, true, bits.data(),
                          bits.size(), raw, &inverted, nullptr)) {
      reussi = true;
    }
  }
  expect(!reussi, "long burst: without candidate 90, no candidate decodes (88 and 87 fail)");
  period_used = 0;
  expect(vevor::try_period(long_frame->timings, long_frame->count, 90 * 10, false, bits.data(),
                           bits.size(), raw, &inverted, nullptr),
         "long burst: the scan CONTINUES after 88 fails and reaches 90 (candidate 90 "
         "decodes it)");
  // The production path decodes it by the MEASURED period: the fixed grid is now only a
  // fallback.
  period_used = 0;
  expect(vevor::decode_timings(long_frame->timings, long_frame->count, recherche, 2, bits.data(),
                               bits.size(), raw, &period_used, &inverted) &&
             period_used >= vevor::PERIOD_MIN_X10 && period_used <= vevor::PERIOD_MAX_X10,
         "long burst: decoded by the period measured on the burst");
}

// --- 9. Stitching policy: a FRAGMENT stitches, a COMPLETE burst does not ---------
// The component stitches only when `vevor::is_fragment(size)` holds (predicate shared with
// the test); bounds are MIN_TIMINGS = 40, MAX_FRAGMENT_TIMINGS = 160.

// Stitching a COMPLETE burst re-read the PREVIOUS one (60 frames for 31 distinct measurements).
static void test_fragment_policy() {
  printf("Stitching policy (fragment vs complete burst)\n");
  // predicate bounds: 40 included, 160 included, beyond not.
  expect(!vevor::is_fragment(39), "39 pulses: too short, not a fragment");
  expect(vevor::is_fragment(40), "40 pulses: fragment (lower bound included)");
  expect(vevor::is_fragment(160), "160 pulses: fragment (upper bound included)");
  expect(!vevor::is_fragment(161), "161 pulses: no longer a fragment");
  // REAL sizes measured on this setup: fragments 96 and 82; complete burst 176-184.
  expect(vevor::is_fragment(96) && vevor::is_fragment(82),
         "the two measured fragments (96 + 82) will be stitched");
  expect(!vevor::is_fragment(184),
         "a measured complete burst (184) is NOT a fragment: never stitched");
  expect(!vevor::is_fragment(204), "204 pulses: complete capture, never stitched");

  // "TWO FRAGMENTS" case: the nominal burst cut in two, each half a fragment, then stitched
  // — exactly the component's decision (fragment AND previous fragment).
  const VevorPulseScenario *nominal = nullptr;
  for (int i = 0; i < VEVOR_PULSE_COUNT; i++) {
    if (std::strcmp(VEVOR_PULSE_VECTORS[i].name, "pulses_nominal") == 0) {
      nominal = &VEVOR_PULSE_VECTORS[i];
    }
  }
  expect(nominal != nullptr, "the reference nominal scenario exists");
  if (nominal == nullptr) {
    return;
  }
  const size_t n = nominal->count;
  const size_t k = n / 2;
  expect(vevor::is_fragment(k) && vevor::is_fragment(n - k),
         "the two halves of the nominal burst are fragments");
  std::vector<int32_t> out(n);
  const size_t m = vevor::stitch_fragments(nominal->timings, k, nominal->timings + k, n - k,
                                           out.data(), out.size());
  std::vector<uint8_t> bits(vevor::MAX_BITS);
  uint8_t raw[vevor::FRAME_BYTES];
  int32_t period_used = 0;
  bool inverted = false;
  expect(m == n && vevor::decode_timings(out.data(), m, vevor::PERIOD_CANDIDATES,
                                         vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(),
                                         raw, &period_used, &inverted),
         "two stitched fragments: the frame is recovered");
}

// --- 12. One-bit tolerance on the header byte ----------------------------------
// Real dump bursts regularly arrive with ONE wrong header bit (0xAB, 0xAE or 0xEA instead
// of 0xAA) while the next 16 bytes are exact: the front is mis-timed, not the frame.

// `decode_timings` corrects that constant bit — but ONLY if sum, counter and plausibility
// gate then pass. Tolerance is bounded: one bit passes, two fail.
static void pulses_from_bytes(const uint8_t *bytes, size_t n, int32_t period,
                                 std::vector<int32_t> &out) {
  static const uint8_t PRE[5] = {0xAA, 0xAA, 0xAA, 0xCA, 0x54};
  out.clear();
  int level = 1;
  int32_t current = 0;
  auto push = [&](int bit) {
    const int b = bit & 1;
    if (b == level) {
      current += period;
    } else {
      out.push_back(level ? current : -current);
      level = b;
      current = period;
    }
  };
  for (size_t i = 0; i < sizeof(PRE); i++) {
    for (int k = 7; k >= 0; k--) {
      push((PRE[i] >> k) & 1);
    }
  }
  for (size_t i = 0; i < n; i++) {
    for (int k = 7; k >= 0; k--) {
      push((bytes[i] >> k) & 1);
    }
  }
  if (current > 0) {
    out.push_back(level ? current : -current);
  }
}

static bool decode_one_frame(const uint8_t *bytes) {
  static std::vector<uint8_t> bits(vevor::MAX_BITS);
  std::vector<int32_t> pulses;
  uint8_t output[vevor::FRAME_BYTES];
  int32_t period = 0;
  bool inverted = false;
  size_t rejected = 0;
  pulses_from_bytes(bytes, vevor::FRAME_BYTES, 90, pulses);
  return vevor::decode_timings(pulses.data(), pulses.size(), vevor::PERIOD_CANDIDATES,
                               vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(), output,
                               &period, &inverted, &rejected);
}

static void test_header_tolerance() {
  printf("One-bit tolerance on the header byte\n");
  // Frame recorded from the station (ID 33995, 15.6 °C, 80 %, 289°).
  uint8_t intact[vevor::FRAME_BYTES] = {0xAA, 0x00, 0x84, 0xCB, 0x16, 0x02, 0x90,
                                         0x50, 0x01, 0x01, 0x00, 0x02, 0x22, 0x01,
                                         0xFF, 0x02, 0x31, 0xDF, 0x33, 0x5C, 0x34};
  expect(decode_one_frame(intact), "intact frame: decoded");

  uint8_t one_bit[vevor::FRAME_BYTES];
  std::memcpy(one_bit, intact, vevor::FRAME_BYTES);
  one_bit[0] = 0xAB;   // seen in the dump: one single header bit wrong
  expect(decode_one_frame(one_bit), "header with ONE wrong bit: corrected and decoded");

  uint8_t two_bits[vevor::FRAME_BYTES];
  std::memcpy(two_bits, intact, vevor::FRAME_BYTES);
  two_bits[0] = 0xA9;   // two wrong bits: out of tolerance
  expect(!decode_one_frame(two_bits), "header with TWO wrong bits: rejected (bounded tolerance)");
}

// --- 13. Bit period MEASURED on the burst, and repair by inserting a bit ---------
// A new user only flashes, on an unknown board, and the code must make the station work
// with no analysis: the decoder MEASURES the bit rate per burst (estimate_period_x10).

// Four points: (a) the estimate is right on a synthetic burst at the station rate (88.5 µs);
// (b) bursts at a DIFFERENT rate decode with no tuning (another board); (c) a MISSING bit
// in the payload is repaired; (d) an invalid frame stays rejected, repair included.

// Like pulses_from_bytes, but a TWO-bit pulse can be SHORTENED to one bit (measured on the
// dump bursts: a two-period pulse seen as one). The decoded stream then counts one bit less
// and everything after is shifted — exactly what insertion repair must recover.
static bool shorten_one_pulse(std::vector<int32_t> &pulses, int32_t period) {
  for (size_t i = pulses.size() / 2; i < pulses.size(); i++) {
    if (pulses[i] == 2 * period || pulses[i] == -2 * period) {
      pulses[i] = (pulses[i] > 0) ? period : -period;
      return true;
    }
  }
  return false;
}

static void test_period_measured() {
  printf("Period measured on the burst, and repair by bit insertion\n");
  const uint8_t frame[vevor::FRAME_BYTES] = {0xAA, 0x00, 0x84, 0xCB, 0x16, 0x02, 0x90, 0x50,
                                             0x01, 0x01, 0x00, 0x02, 0x22, 0x01, 0xFF, 0x02,
                                             0x31, 0xDF, 0x33, 0x5C, 0x34};
  std::vector<uint8_t> bits(vevor::MAX_BITS);
  std::vector<int32_t> pulses;
  uint8_t raw[vevor::FRAME_BYTES];
  int32_t period = 0;
  bool inverted = false;
  bool repare = false;
  size_t rejected = 0;

  // (a) the estimator recovers the station rate, with no station constant.
  pulses_from_bytes(frame, vevor::FRAME_BYTES, 88, pulses);
  const int32_t measured = vevor::estimate_period_x10(pulses.data(), pulses.size());
  expect(measured >= 875 && measured <= 895,
         "bit-rate estimate: " + std::to_string(measured / 10) + "," +
             std::to_string(measured % 10) + " us (expected 88.3-88.9)");

  // One-bit pulses must weigh in the estimate: here they last 90 us, the longer ones 86 us per bit.
  // Averaging the long ones alone would give 86.0.
  std::vector<int32_t> uneven;
  for (int i = 0; i < 120; i++) {
    const int32_t d = i % 4 == 3 ? 172 : 90;
    uneven.push_back(i % 2 == 0 ? d : -d);
  }
  const int32_t weighted = vevor::estimate_period_x10(uneven.data(), uneven.size());
  expect(weighted == 890, "one-bit pulses count in the estimate: " + std::to_string(weighted) +
                              " tenths of us (expected 890)");
  // Parasite edges (30 us, a third of a bit) stay out of it.
  for (int i = 0; i < 12; i++) {
    uneven.push_back(i % 2 == 0 ? 30 : -30);
  }
  expect(vevor::estimate_period_x10(uneven.data(), uneven.size()) == 890,
         "parasite edges do not move the estimate");

  // (b) DIFFERENT rates: the unknown-board case, decoded with no tuning.
  const int32_t rhythms[] = {87, 88, 89, 90, 91};
  for (int32_t p : rhythms) {
    pulses_from_bytes(frame, vevor::FRAME_BYTES, p, pulses);
    const int32_t est = vevor::estimate_period_x10(pulses.data(), pulses.size());
    repare = false;
    const bool ok = vevor::decode_timings(pulses.data(), pulses.size(), vevor::PERIOD_CANDIDATES,
                                          vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(),
                                          raw, &period, &inverted, &rejected, &repare);
    expect(ok && std::memcmp(raw, frame, vevor::FRAME_BYTES) == 0 && !repare,
           "burst emitted at " + std::to_string(p) + " us: decoded (estimated at " +
               std::to_string(est / 10) + "," + std::to_string(est % 10) + " us)");
  }

  // (c) a TWO-bit pulse measured as ONE: the demodulator shortens a two-period pulse and
  //     everything after shifts by a bit. We shorten a pulse in the payload and insertion
  //     repair must recover the exact frame.
  pulses_from_bytes(frame, vevor::FRAME_BYTES, 88, pulses);
  expect(shorten_one_pulse(pulses, 88),
         "a two-bit pulse was found in the payload to shorten it");
  repare = false;
  const bool ok_repare =
      vevor::decode_timings(pulses.data(), pulses.size(), vevor::PERIOD_CANDIDATES,
                            vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(), raw, &period,
                            &inverted, &rejected, &repare);
  expect(ok_repare && repare && std::memcmp(raw, frame, vevor::FRAME_BYTES) == 0,
         "two-bit pulse shortened to one bit: repaired, exact frame recovered");

  // One undecodable frame is ONE reject, however many periods find it again.
  uint8_t corrupt[vevor::FRAME_BYTES];
  std::memcpy(corrupt, frame, sizeof(corrupt));
  corrupt[7] ^= 0x0C;
  corrupt[15] ^= 0x30;
  pulses_from_bytes(corrupt, vevor::FRAME_BYTES, 88, pulses);
  rejected = 0;
  const bool ok_corrupt =
      vevor::decode_timings(pulses.data(), pulses.size(), vevor::PERIOD_CANDIDATES,
                            vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(), raw, &period,
                            &inverted, &rejected);
  expect(!ok_corrupt && rejected == 1,
         "undecodable frame: counted " + std::to_string(rejected) + " time(s), expected 1");

  // (d) counter-test: what does the repair FABRICATE? It widens the set of accepted frames,
  //     so its output must be bounded. 200 RANDOM payloads with correct sync and header:
  //     none may be published (measured: 0 of 200, which is what justifies keeping the repair).
  int fabricated = 0;
  for (uint32_t seed = 1; seed <= 200; seed++) {
    uint8_t random[vevor::FRAME_BYTES];
    uint32_t x = seed * 2654435761u;
    for (size_t i = 0; i < vevor::FRAME_BYTES; i++) {
      x = x * 1103515245u + 12345u;
      random[i] = (uint8_t)(x >> 16);
    }
    random[0] = 0xAA;   // correct header: sync succeeded
    random[1] = 0x00;
    pulses_from_bytes(random, vevor::FRAME_BYTES, 88, pulses);
    if (vevor::decode_timings(pulses.data(), pulses.size(), vevor::PERIOD_CANDIDATES,
                              vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(), raw,
                              &period, &inverted)) {
      fabricated++;
    }
  }
  expect(fabricated == 0,
         "200 random payloads (sync and header correct): " +
             std::to_string(fabricated) + " published — the repair does not fabricate a frame");

  // (e) noise alone: no frame published.
  std::vector<int32_t> noise;
  for (int i = 0; i < 200; i++) {
    const int32_t d = 40 + (i * 7) % 60;
    noise.push_back((i % 2 == 0) ? d : -d);
  }
  expect(!vevor::decode_timings(noise.data(), noise.size(), vevor::PERIOD_CANDIDATES,
                                vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(), raw,
                                &period, &inverted),
         "noise without preamble: no frame published");
}

// --- 14. REAL station bursts (regression vectors, acceptance criterion) ----------
// The six bursts of the dump, replayed as-is: the only test on REAL signal (synthetic
// scenarios only reproduce what was thought to describe).

// Criterion: every burst except the assumed counter-examples must decode — a capture that stops
// decoding is a regression, named here and counted below (a bare "at least N" would let one
// regression hide behind another capture's repair).
static void test_captures_reelles() {
  printf("REAL station bursts (%d captures from the 03/10 dump)\n", VEVOR_REAL_CAPTURE_COUNT);
  std::vector<uint8_t> bits(vevor::MAX_BITS);
  uint8_t raw[vevor::FRAME_BYTES];
  int32_t period_used = 0;
  bool inverted = false;
  bool repaired = false;
  size_t rejected = 0;
  int decoded = 0;
  int regressions = 0;
  for (int i = 0; i < VEVOR_REAL_CAPTURE_COUNT; i++) {
    const VevorRealCapture &c = VEVOR_REAL_CAPTURES[i];
    repaired = false;
    const bool ok = vevor::decode_timings(c.timings, c.count, vevor::PERIOD_CANDIDATES,
                                          vevor::PERIOD_CANDIDATE_COUNT, bits.data(), bits.size(),
                                          raw, &period_used, &inverted, &rejected, &repaired);
    if (ok) {
      decoded++;
      printf("    %-18s decoded (%d.%d us, %s): %s\n", c.name, (int) (period_used / 10),
             (int) (period_used % 10), repaired ? "REPAIRED" : "direct",
             vevor::hex_bytes(raw, vevor::FRAME_BYTES).c_str());
      expect(std::memcmp(raw, VEVOR_CAPTURE_PREFIX, VEVOR_CAPTURE_PREFIX_LEN) == 0,
             std::string(c.name) + " : carries the station measurement (expected prefix)");
    } else {
      bool counter_example = false;
      for (int k = 0; k < VEVOR_CAPTURE_COUNTER_EXAMPLE_COUNT; k++) {
        if (i == VEVOR_CAPTURE_COUNTER_EXAMPLES[k]) {
          counter_example = true;
        }
      }
      printf("    %-18s NOT decoded%s\n", c.name,
             counter_example ? " (assumed counter-example)" : " <-- REGRESSION");
      if (!counter_example) {
        regressions++;
      }
    }
  }
  expect(regressions == 0, "real bursts: no capture outside the counter-examples stopped "
                           "decoding (" + std::to_string(regressions) + " regression(s))");
  expect(decoded >= VEVOR_CAPTURE_ATTENDUES,
         "real bursts: " + std::to_string(decoded) + " decoded out of " +
             std::to_string(VEVOR_REAL_CAPTURE_COUNT) + " (criterion: " +
             std::to_string(VEVOR_CAPTURE_ATTENDUES) + " at least)");
}

// --- 15. Rain: a physically impossible rise is rejected ------------------------
// Two peaks at 7634.5 mm under a clear sky (PRODUCTION), the value staying at 59.2 mm, plus
// a halving (59.18 → 29.36 mm = 254 → 126 ticks, exactly one wrong bit) two minutes before.

// The protocol gate does NOT check rain. Any fall is refused too; what keeps a real reset from being
// refused for ever is RefusalStreak (test_gates).
static void test_rain_plausible() {
  printf("Rain: physically impossible rise rejected\n");
  const float stable = 59.18f;

  expect(vevor::rain_plausible(59.2f, stable, true), "normal rise (+0.02 mm): accepted");
  expect(vevor::rain_plausible(60.1f, stable, true), "rise of 1 mm: accepted");
  expect(!vevor::rain_plausible(7634.5f, stable, true),
         "peak measured at 7634.5 mm: REJECTED (impossible rise)");
  expect(!vevor::rain_plausible(65.0f, stable, true), "rise of 6 mm in one burst: rejected");
  expect(!vevor::rain_plausible(-1.0f, stable, true), "negative value: rejected");

  // Counter-test in both directions, per the protocol's reference decoder
  // (references/PROTOCOL.md): rain can only RISE, or restart at zero after a battery change.

  // A non-zero fall is a corruption even with a valid checksum — rejecting it is CORRECT (the
  // published 59.18 → 29.36 mm value was false).
  expect(!vevor::rain_plausible(29.36f, stable, true),
         "observed halving (59.18 -> 29.36 mm): REJECTED (non-zero fall = corruption)");
  expect(!vevor::rain_plausible(59.0f, stable, true), "fall of 0.2 mm: rejected");
  expect(!vevor::rain_plausible(0.0f, stable, true),
         "fall to zero: refused on a single frame (three are needed, see test_gates)");
  expect(vevor::rain_plausible(0.2f, 0.0f, true), "first toggle after reset: accepted");
  expect(vevor::rain_plausible(7634.5f, 0.0f, false),
         "first frame, no reference: accepted (it already passed the rest of the gate)");

  // FRAME-level proof: a frame passing header, sum, counter AND the whole protocol
  // plausibility gate can still carry the peak. We build it and check that the continuity
  // check is what stops it.
  uint8_t pic[vevor::FRAME_BYTES] = {0xAA, 0x00, 0x84, 0xCB, 0x16, 0x02, 0x90, 0x50, 0x01,
                                     0x01, 0x00, 0x02, 0x22, 0x80, 0xFF, 0x02, 0x31, 0xDF,
                                     0x33, 0x00, 0x00};
  uint16_t sum_bytes = 0;
  for (int i = 0; i < 19; i++) {
    sum_bytes += pic[i];
  }
  pic[19] = (uint8_t)(sum_bytes & 0xFF);
  pic[20] = (uint8_t)(pic[18] + 1);
  vevor::Frame f;
  const char *reason = "";
  expect(vevor::decode(pic, f, &reason),
         "the peak frame passes header, sum, counter and the protocol plausibility gate");
  expect(f.rain_mm > 7000.0f && f.rain_mm < 7700.0f,
         "it really carries the aberrant rain (7634.5 mm expected, " +
             std::to_string(f.rain_mm) + " got)");
  expect(!vevor::rain_plausible(f.rain_mm, stable, true),
         "it is the continuity check that stops it — the one missing that day");
}

// --- 15. Zero wind: the insertion repair must not fabricate a frame ------------------
// Production defect measured on 04/10/2026: with no wind and no gust (b[8..10] = 01 01 00) the
// published frame carried wind 46.0 km/h and gust 102.4 km/h (b[8..10] = 02 80 80) — 141 frames
// that day. Cause: the insertion repair searched a bit of ANY value at ANY position, and
// 0x01+0x01+0x00 = 0x02+0x80+0x80 (mod 256): the byte sum is preserved, so checksum, counter and
// the whole plausibility gate stayed green and the WRONG position was accepted. The fix requires
// the recovered bit to extend the preceding pulse (same level) — see repair_by_insertion.
//
// This test sweeps every pulse longer than one bit of two REAL zero-wind frames, shortens each by
// one bit (the measured mechanism: a pulse rounded down), and demands that nothing false comes
// out: a published frame must either be the true frame, or be stopped by the rain continuity
// guard — the component does not publish it then. Before the fix this test fails (02 80 80 is
// published); after it, it passes.
static void test_reparation_vent_nul() {
  printf("Zero wind: insertion repair does not fabricate a frame\n");
  const uint8_t frames[2][vevor::FRAME_BYTES] = {
      {0xAA, 0x00, 0x84, 0xCB, 0x16, 0x02, 0x90, 0x50, 0x01, 0x01, 0x00,
       0x02, 0x22, 0x01, 0xFF, 0x02, 0x31, 0xDF, 0x33, 0x5C, 0x34},
      {0xAA, 0x00, 0x84, 0xCB, 0x16, 0x02, 0x8F, 0x58, 0x01, 0x01, 0x00,
       0x02, 0x0F, 0x01, 0xFF, 0x01, 0x01, 0x01, 0x4E, 0x5C, 0x4F},
  };
  static std::vector<uint8_t> bits(vevor::MAX_BITS);
  vevor::Frame genuine;
  const char *reason = "";
  expect(vevor::decode(frames[0], genuine, &reason), "reference frame: zero wind, accepted");
  expect_near(genuine.wind_kmh, 0.0f, 0.05f, "reference: measured wind 0.0 km/h");

  int attempts = 0;
  int fabricated = 0;
  for (const auto &frame : frames) {
    std::vector<int32_t> pulses;
    pulses_from_bytes(frame, vevor::FRAME_BYTES, 88, pulses);
    for (size_t i = 0; i < pulses.size(); i++) {
      const int32_t d = pulses[i] > 0 ? pulses[i] : -pulses[i];
      const int32_t bits_impulsion = d / 88;
      if (bits_impulsion < 2) {
        continue;   // only a pulse of at least two bits can lose one
      }
      std::vector<int32_t> raccourcies = pulses;
      raccourcies[i] = (pulses[i] > 0) ? (bits_impulsion - 1) * 88 : -(bits_impulsion - 1) * 88;
      uint8_t published[vevor::FRAME_BYTES];
      int32_t period = 0;
      bool inverted = false;
      bool repare = false;
      size_t rejected = 0;
      const bool ok = vevor::decode_timings(raccourcies.data(), raccourcies.size(),
                                            vevor::PERIOD_CANDIDATES, vevor::PERIOD_CANDIDATE_COUNT,
                                            bits.data(), bits.size(), published, &period, &inverted,
                                            &rejected, &repare);
      attempts++;
      if (!ok || std::memcmp(published, frame, vevor::FRAME_BYTES) == 0) {
        continue;
      }
      // Frame differs: it must NOT pass for the wind/gust, and the component must refuse it
      // through the rain continuity guard, else it reaches Home Assistant.
      vevor::Frame f;
      const char *motif = "";
      const bool published_valid = vevor::decode(published, f, &motif);
      const bool bogus =
          published_valid && (f.wind_kmh != genuine.wind_kmh || f.gust_kmh != genuine.gust_kmh) &&
          vevor::rain_plausible(f.rain_mm, genuine.rain_mm, true);
      if (bogus) {
        fabricated++;
        printf("   FALSE pulse %zu (%d bits -> %d): wind %.1f gust %.1f rain %.1f\n", i,
               (int) bits_impulsion, (int) bits_impulsion - 1, f.wind_kmh, f.gust_kmh, f.rain_mm);
      }
    }
  }
  expect(attempts > 50,
         "sweep: " + std::to_string(attempts) + " shortened pulses tried (2 frames)");
  expect(fabricated == 0,
         "no FALSE frame published (before the fix: 02 80 80 = 46.0 km/h / 102.4 km/h)");
}

static void test_watch_policy() {
  printf("Watchdog policy: deaf vs masked\n");
  const uint32_t limit = 180;
  expect(!vevor::restart_justified(true, true, 0, limit), "a decoded frame never justifies a restart");
  expect(!vevor::restart_justified(true, false, 9999, limit), "a decoded frame wins over everything");
  expect(!vevor::restart_justified(false, true, 182, limit),
         "MASKED (healthy capture, no frame, 182 s): a restart cures nothing — measured 08/10");
  expect(!vevor::restart_justified(false, false, 179, limit), "deaf but short of the limit: wait");
  expect(vevor::restart_justified(false, false, 180, limit), "DEAF at the limit: restart");

  // First slot (1-based) at which a restart is due, 0 = never. `slot(i)` says whether slot i heard
  // a healthy capture; no frame is ever decoded.
  const auto first_restart = [&](int count, bool (*slot)(int)) {
    vevor::WatchSlots w;
    w.close_slot(true, true);
    for (int i = 1; i <= count; i++) {
      w.close_slot(false, slot(i));
      if (vevor::restart_justified(false, slot(i), w.deaf * 20, limit)) {
        return i;
      }
    }
    return 0;
  };
  expect(first_restart(90, [](int) { return false; }) == 9, "nothing heard at all: restart at 180 s");
  expect(first_restart(90, [](int) { return true; }) == 0, "busy band: no deaf restart in 30 min");
  expect(first_restart(90, [](int i) { return i != 31; }) == 0,
         "10 min of busy band then ONE empty slot: not a deaf chip");
  expect(first_restart(90, [](int i) { return i <= 30; }) == 39,
         "busy band, then really deaf: restart 180 s after the last healthy slot");

  vevor::WatchSlots w;
  for (int i = 0; i < 90; i++) {
    w.close_slot(false, i % 2 == 0);
  }
  expect(w.silent == 90, "alternating deaf/masked still counts as 30 min without a frame");
  w.close_slot(true, true);
  expect(w.silent == 0 && w.deaf == 0 && w.masked == 0, "a decoded frame clears every streak");

  expect(!vevor::restart_braked(9, 9), "tenth restart: not braked");
  expect(vevor::restart_braked(10, 9), "eleventh restart: braked");
  expect(!vevor::restart_braked(10, 45), "braked: one slot in 45 still restarts");
}

static void test_reception_loss() {
  printf("Reception loss: emissions missed since the last frame\n");
  expect(vevor::missed_emissions(0) == 0, "frame just received: nothing missed");
  expect(vevor::missed_emissions(20007) == 0, "next frame due now: not missed yet");
  expect(vevor::missed_emissions(29000) == 0, "9 s late: still not missed");
  expect(vevor::missed_emissions(31000) == 1, "11 s late: one missed");
  expect(vevor::missed_emissions(2 * 20007) == 1, "second one due now: only the first is missed");
  expect(vevor::missed_emissions(vevor::STALE_AFTER_MS) == 14, "5 min: 14 missed, the 15th due");
  expect(vevor::missed_emissions(8u * 3600u * 1000u) == 1438, "8 h: 1438 missed");
  expect(vevor::missed_emissions(0xFFFFFFFFu) == 214672, "largest duration: no overflow");
}

static void test_station_votes() {
  printf("Station votes: how an ID is confirmed\n");
  vevor::StationVotes v;
  expect(!v.hear(100, 1, false), "first direct frame: not enough");
  expect(!v.hear(100, 1, false) && !v.hear(100, 1, false), "same burst delivered again: not counted");
  expect(!v.hear(100, 40, false), "second direct frame: not enough");
  expect(v.hear(100, 79, false), "third direct frame: confirmed");
  expect(v.hear(100, 79, false), "confirmed stays confirmed, duplicate included");
  v.forget(100);
  expect(!v.hear(100, 118, false), "forgotten: starts again from zero");

  v = vevor::StationVotes{};
  int needed = 0;
  while (needed < 20 && !v.hear(200, (uint8_t) (needed * 39), true)) {
    needed++;
  }
  expect(needed + 1 == 6, "repaired frames only: six are needed");

  v = vevor::StationVotes{};
  bool early = false;
  for (uint8_t i = 0; i < 2; i++) {
    early |= v.hear(300, i, false);
    early |= v.hear(400, i, false);
  }
  expect(!early && v.hear(300, 9, false), "two stations alternating: still confirmed at three frames");

  v = vevor::StationVotes{};
  v.hear(500, 1, false);
  v.hear(500, 2, false);
  for (uint16_t id = 1; id <= 20; id++) {
    expect(!v.hear(id, 7, false), "a stray ID is never confirmed");
  }
  expect(v.hear(500, 3, false), "twenty stray IDs do not evict the station being learned");

  v = vevor::StationVotes{};
  expect(!v.hear(0, 0, false) && !v.hear(0, 39, false) && v.hear(0, 78, false),
         "ID 0 and counter 0 count like any other");
}

static void test_gates() {
  printf("Rain and temperature gates: time, streaks, held rain\n");
  const uint32_t minute = 60000;
  expect(vevor::rain_plausible(69.0f, 59.0f, true, 60 * minute), "+10 mm after 1 h: accepted");
  expect(!vevor::rain_plausible(69.0f, 59.0f, true, 20000), "+10 mm in 20 s: refused");
  expect(!vevor::rain_plausible(59.0f + 29.8f, 59.0f, true, 0xFFFFFFFFu),
         "flipped bit 7 (+29.8 mm): refused however long the outage");

  // Both gates: adopted at exactly the third refusal.
  vevor::RefusalStreak r;
  vevor::RefusalStreak t;
  for (int i = 1; i <= 3; i++) {
    const uint32_t now = i * 20000;
    const uint8_t tx = (uint8_t) (i * 39);
    expect(vevor::rain_gate(r, 20.0f, 59.0f, true, now, now, tx) == (i == 3), "rain: third refusal adopts");
    expect(vevor::temp_gate(t, 25.0f, 13.0f, true, now, tx) == (i == 3), "temperature: third refusal adopts");
  }

  r = vevor::RefusalStreak{};
  t = vevor::RefusalStreak{};
  for (int i = 0; i < 5; i++) {
    expect(!vevor::rain_gate(r, 7903.0f, 59.0f, true, 20000, i * 50, 7), "rain: one emission counts once");
    expect(!vevor::temp_gate(t, 39.1f, 13.0f, true, i * 50, 7), "temperature: one emission counts once");
  }

  r = vevor::RefusalStreak{};
  bool adopted = false;
  for (int i = 0; i < 3; i++) {
    adopted = vevor::rain_gate(r, 100.0f + i * 0.233f, 59.0f, true, 20000, i * 20000, (uint8_t) (i * 39));
  }
  expect(adopted, "rain still falling: three different but consistent values are adopted");

  r = vevor::RefusalStreak{};
  adopted = false;
  const float noise[] = {7903.0f, 300.0f, 4000.0f, 120.0f, 7000.0f, 30.0f};
  for (int i = 0; i < 6; i++) {
    adopted |= vevor::rain_gate(r, noise[i], 59.0f, true, 20000, i * 20000, (uint8_t) (i * 39));
  }
  expect(!adopted, "unrelated corrupted values never add up to an adoption");

  // set_rain: every total survives the round trip in a frame that stays valid.
  uint8_t raw[vevor::FRAME_BYTES] = {0xAA, 0x00, 0x84, 0xCB, 0x16, 0x02, 0x90, 0x50, 0x01, 0x01, 0x00,
                                     0x02, 0x22, 0x01, 0xFF, 0x02, 0x31, 0xDF, 0x33, 0x5C, 0x34};
  size_t wrong = 0;
  for (uint32_t ticks = 0; ticks <= 0xFEFE; ticks++) {
    vevor::Frame f;
    const char *reason = "";
    vevor::set_rain(raw, ticks * 0.233f);
    if (!vevor::decode(raw, f, &reason) || f.rain_mm != ticks * 0.233f || f.id != 0x84CB) {
      wrong++;
    }
  }
  expect(wrong == 0, "held rain: " + std::to_string(wrong) + " of 65279 totals altered");
}

// --- Repaired frames: direct decoding wins, and a repair needs a reference -------
static void test_repaired_frames() {
  printf("Repaired frames: direct decoding first, then a reference\n");
  std::vector<uint8_t> bits(vevor::MAX_BITS);
  uint8_t raw[vevor::FRAME_BYTES];
  int32_t period = 0;
  bool inverted = false;
  bool repaired = true;
  size_t rejected = 0;

  // Noisy synthetic burst (86.6 us). At 90 us, the first fallback, only a repair comes out, and it is
  // FALSE (direction 307 instead of 306 degrees, rain 15 210 mm); 88 us gives the exact frame.
  const uint8_t sent[vevor::FRAME_BYTES] = {0xAA, 0x00, 0x84, 0xCB, 0x16, 0x01, 0x4C, 0x21, 0x01, 0xF1, 0x2F,
                                            0x02, 0x32, 0x01, 0xFF, 0x09, 0x39, 0x99, 0x76, 0x23, 0x77};
  const int32_t burst[] = {
      78, -88, 87, -116, 86, -79, 80, -84, 82, -77, 73, -90, 74, -87, 73, -79, 72, -80,
      84, -93, 105, -66, 74, -76, 186, -179, 82, -81, 92, -185, 70, -99, 75, -83, 106, -165,
      95, -96, 96, -101, 71, -80, 79, -776, 91, -334, 73, -184, 179, -167, 78, -87, 184, -259,
      63, -85, 184, -719, 84, -102, 77, -188, 181, -343, 103, -341, 77, -598, 421, -261, 75, -165,
      78, -104, 342, -511, 68, -238, 164, -150, 97, -690, 758, -355, 93, -175, 92, -182, 242, -158,
      167, -168, 171, -166, 92, -86, 260, -75, 158, -269, 79, -249, 158, -95, 268, -76, 262};
  const size_t burst_count = sizeof(burst) / sizeof(burst[0]);
  expect(!vevor::try_period(burst, burst_count, 900, false, bits.data(), bits.size(), raw, &inverted,
                            nullptr) &&
             vevor::try_period(burst, burst_count, 900, true, bits.data(), bits.size(), raw, &inverted,
                               nullptr) &&
             std::memcmp(raw, sent, vevor::FRAME_BYTES) != 0,
         "90 us: no direct frame, and the repair is false");
  expect(vevor::decode_timings(burst, burst_count, vevor::PERIOD_CANDIDATES, vevor::PERIOD_CANDIDATE_COUNT,
                               bits.data(), bits.size(), raw, &period, &inverted, &rejected, &repaired) &&
             !repaired && std::memcmp(raw, sent, vevor::FRAME_BYTES) == 0,
         "a direct frame at another period wins over the repair");

  // A payload one bit short: what the previous burst left in the buffer must not change the result.
  std::vector<uint8_t> stream;
  for (uint8_t byte : vevor::SYNC_WORD) {
    for (int k = 7; k >= 0; k--) stream.push_back((byte >> k) & 1);
  }
  const size_t payload = stream.size();
  for (uint8_t byte : sent) {
    for (int k = 7; k >= 0; k--) stream.push_back((byte >> k) & 1);
  }
  const size_t full = stream.size();
  uint8_t after_zero[vevor::FRAME_BYTES]{};
  uint8_t after_one[vevor::FRAME_BYTES]{};
  stream[full - 1] = 0;
  const bool ok_zero = vevor::repair_by_insertion(stream.data(), full - 1, payload, after_zero);
  stream[full - 1] = 1;
  const bool ok_one = vevor::repair_by_insertion(stream.data(), full - 1, payload, after_one);
  expect(ok_zero && ok_one && std::memcmp(after_zero, sent, vevor::FRAME_BYTES) == 0 &&
             std::memcmp(after_one, sent, vevor::FRAME_BYTES) == 0,
         "last bit missing: repaired, whatever lies past the stream");

  vevor::Frame ref;
  ref.id = 1;
  ref.temp_c = 15.0f;
  ref.humidity = 60;
  ref.wind_kmh = 5.0f;
  ref.gust_kmh = 8.0f;
  ref.uv_index = 2;
  ref.lux = 30000;
  const auto ok_with = [&](void (*change)(vevor::Frame &)) {
    vevor::Frame f = ref;
    change(f);
    return vevor::continuity_ok(f, ref);
  };
  expect(ok_with([](vevor::Frame &f) {
           f.temp_c += 0.2f; f.humidity += 3; f.wind_kmh += 7.4f; f.gust_kmh += 8.0f; f.uv_index++; f.lux -= 2880;
         }), "largest steps of a clean hour: accepted");
  expect(!ok_with([](vevor::Frame &f) { f.id = 2; }), "other station: refused");
  expect(!ok_with([](vevor::Frame &f) { f.temp_c += 1.2f; }), "temperature +1.2 C: refused");
  expect(!ok_with([](vevor::Frame &f) { f.humidity -= 6; }), "humidity -6: refused");
  expect(!ok_with([](vevor::Frame &f) { f.wind_kmh = 46.0f; }), "wind 46.0 km/h (production defect): refused");
  expect(!ok_with([](vevor::Frame &f) { f.gust_kmh = 102.4f; }), "gust 102.4 km/h (production defect): refused");
  expect(!ok_with([](vevor::Frame &f) { f.uv_index += 7; }), "UV +7: refused");
  expect(!ok_with([](vevor::Frame &f) { f.lux = 79674; }), "+49 674 lx: refused");
  expect(!ok_with([](vevor::Frame &f) { f.lux = 0; }), "full sun to darkness: refused");

  // repair_gate: `tx` makes each call a new emission.
  const uint32_t slot = 20000;
  const uint32_t old = vevor::RepairStreak::MAX_AGE_MS + 1;
  vevor::RepairStreak r;
  vevor::Frame f = ref;
  expect(vevor::repair_gate(r, f, ref, true, slot, slot), "recent reference, consistent: accepted at once");
  f.wind_kmh = 46.0f;
  bool accepted = false;
  for (int i = 1; i <= 10; i++) {
    f.tx_counter = (uint8_t) (i * 39);
    accepted |= vevor::repair_gate(r, f, ref, true, i * slot, i * slot);
  }
  expect(!accepted, "recent reference, same false wind ten times: never accepted");

  for (const bool known : {false, true}) {
    r = vevor::RepairStreak{};
    f = ref;
    f.temp_c = 25.0f;
    for (int i = 1; i <= 3; i++) {
      f.tx_counter = (uint8_t) (i * 39);
      expect(vevor::repair_gate(r, f, ref, known, old, i * slot) == (i == 3),
             "no reference, or too old: third consistent repaired frame accepted");
    }
  }
  r = vevor::RepairStreak{};
  accepted = false;
  for (int i = 0; i < 5; i++) {
    accepted |= vevor::repair_gate(r, f, ref, false, 0, i * 50);
  }
  expect(!accepted, "one emission delivered five times counts once");
  r = vevor::RepairStreak{};
  for (int i = 1; i <= 6; i++) {
    f.tx_counter = (uint8_t) (i * 39);
    f.rain_mm = (i % 2) != 0 ? 59.2f : 7634.5f;
    accepted |= vevor::repair_gate(r, f, ref, false, 0, i * slot);
  }
  expect(!accepted, "rain that jumps between repaired frames: never accepted");
  r = vevor::RepairStreak{};
  f.rain_mm = 59.2f;
  for (int i = 1; i <= 4; i++) {
    f.tx_counter = (uint8_t) (i * 39);
    accepted |= vevor::repair_gate(r, f, ref, false, 0, i * old);
  }
  expect(!accepted, "repaired frames more than 10 min apart do not confirm each other");
}

int main() {
  printf("=== Vevor 7-in-1 decoder tests (no hardware) ===\n\n");
  test_vectors();
  test_rtl433_reference();
  test_lux_x10_anchor();
  test_plausibility();
  test_robustness();
  test_reasons();
  test_pulse_chain();
  test_stitching();
  test_period_selection();
  test_hole_skip();
  test_fragment_policy();
  test_header_tolerance();
  test_period_measured();
  test_captures_reelles();
  test_rain_plausible();
  test_reparation_vent_nul();
  test_watch_policy();
  test_reception_loss();
  test_station_votes();
  test_gates();
  test_repaired_frames();

  printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  if (g_failures == 0) {
    printf("%s ALL TESTS PASS\n", CHECK);
    return 0;
  }
  printf("%s %d FAILURE(S)\n", FAIL, g_failures);
  return 1;
}
