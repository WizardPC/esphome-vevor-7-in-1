// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Vevor 7-in-1 868/915 MHz frame decoder — port of vevor_7in1.c (rtl_433).
// Frame spec: references/PROTOCOL.md
//
// No hardware access here: this header describes the frame and validates it; the YAML lambda (on_packet) publishes the values.
// Do NOT rename this file to vevor_7in1.h — it would collide with the ESPHome component header of the same name and the `vevor` namespace would vanish.
//
// Log lines parsed by dev/tools/eval_frames.py: V7IN1 RAW <21 hex bytes> | V7IN1 OK {json} | V7IN1 REJ <reason>.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace vevor {

static constexpr size_t FRAME_BYTES = 21;
// Sync pattern when decoding a raw (non-packet) stream: AA AA CA CA 54 then 21 payload bytes.
static constexpr uint8_t PREAMBLE[5] = {0xAA, 0xAA, 0xCA, 0xCA, 0x54};

struct Frame {
  uint16_t id = 0;
  uint8_t channel = 0;
  bool battery_low = false;
  float temp_c = 0.0f;
  uint8_t humidity = 0;
  float wind_kmh = 0.0f;
  float gust_kmh = 0.0f;
  uint16_t wind_dir_deg = 0;
  float rain_mm = 0.0f;
  int uv_index = 0;
  uint32_t lux = 0;
  uint8_t tx_counter = 0;
  bool valid = false;
};

inline std::string hex_bytes(const uint8_t *d, size_t n) {
  static const char *H = "0123456789abcdef";
  std::string s;
  s.reserve(n * 3);
  for (size_t i = 0; i < n; i++) {
    if (i) s += ' ';
    s += H[(d[i] >> 4) & 0x0F];
    s += H[d[i] & 0x0F];
  }
  return s;
}

// Checksum and counter are computed on the RAW bytes, before any -1.
inline bool checksum_ok(const uint8_t *b) {
  uint16_t sum = 0;
  for (int i = 0; i < 19; i++) sum += b[i];
  return (sum & 0xFF) == b[19];
}

inline bool counter_ok(const uint8_t *b) { return b[20] == (uint8_t)(b[18] + 1); }

// Continuity guard for REPAIRED frames: same station, and no measurement jumps further than it does
// between two emissions. Limits about twice the largest step of a clean hour of 180 real frames (wind
// 7.4 km/h, gust 8.0, UV 1, 2 880 lx); a corrupted hour steps by 36.6 km/h, 7 UV and 49 674 lx
// (dev/evidence/). Strict on purpose: a wrong refusal costs one 20 s update, and direct frames are
// exempt. The wind direction is left out (it really swings from burst to burst); rain has its gate.
static constexpr float REPAIR_WIND_STEP_KMH = 15.0f;
static constexpr float REPAIR_GUST_STEP_KMH = 20.0f;
static constexpr int REPAIR_UV_STEP = 2;
inline bool continuity_ok(const Frame &f, const Frame &previous) {
  const uint32_t lux_high = f.lux > previous.lux ? f.lux : previous.lux;
  const uint32_t lux_low = f.lux > previous.lux ? previous.lux : f.lux;
  return f.id == previous.id && std::fabs(f.temp_c - previous.temp_c) <= 1.0f &&
         std::abs((int) f.humidity - (int) previous.humidity) <= 5 &&
         std::fabs(f.wind_kmh - previous.wind_kmh) <= REPAIR_WIND_STEP_KMH &&
         std::fabs(f.gust_kmh - previous.gust_kmh) <= REPAIR_GUST_STEP_KMH &&
         std::abs(f.uv_index - previous.uv_index) <= REPAIR_UV_STEP &&
         lux_high - lux_low <= 2000 + lux_high / 4;   // relative: a step is larger in full sun
}

// Plausibility-gate limit (km/h) plus a margin: the encoder writes 1500 ticks for 180 km/h, and
// 1500 / 8.333f = 180.007 is strictly above 180.0f — without the margin a legitimate 180 km/h gust
// is refused. A bit-shifted frame (≈360 km/h) still far exceeds it.
static constexpr float WIND_LIMIT_KMH = 180.0f;
static constexpr float WIND_LIMIT_MARGIN_KMH = 0.01f;

// Rain gate: rain only rises. ANY decrease is refused, zero included: a real counter reset repeats
// itself and goes through RefusalStreak, as the reference decoder asks (three frames for a zero).
//
// The rise bound is physical: the gauge tips 0.233 mm, so +5 mm between two 20 s bursts = 21 tips =
// 15 mm/min — beyond any real rain. After an outage it grows by 1 mm/min (60 mm/h), capped at 25 mm:
// below the 29.8 mm of a flipped bit 7, so the large corruptions stay out however long the outage.
static constexpr float RAIN_MAX_RISE_MM = 5.0f;
static constexpr float RAIN_RISE_MM_PER_MIN = 1.0f;
static constexpr float RAIN_MAX_RISE_CAP_MM = 25.0f;
inline float rain_max_rise(uint32_t elapsed_ms) {
  const float rise = RAIN_MAX_RISE_MM + RAIN_RISE_MM_PER_MIN * ((float) elapsed_ms / 60000.0f);
  return rise < RAIN_MAX_RISE_CAP_MM ? rise : RAIN_MAX_RISE_CAP_MM;
}

// `known` = a previous accepted value to compare against, `elapsed_ms` old. Without a reference,
// accept: the frame already passed the header, checksum, counter and the plausibility gate.
inline bool rain_plausible(float value, float previous, bool known, uint32_t elapsed_ms = 0) {
  if (value < 0.0f) {
    return false;
  }
  if (!known) {
    return true;
  }
  return value >= previous - 0.01f && value - previous <= rain_max_rise(elapsed_ms);
}

// A 20 s frame cannot carry a temperature step larger than this: the sensor and the air have
// thermal mass. Measured failure, 07/10/2026: a raw frame with EVERY other field plausible carried
// 39.1 C (bytes 03 7b = 891) while the station read 13 C — a repaired frame whose checksum still
// held.
static constexpr float TEMP_JUMP_MAX_C = 5.0f;
static constexpr float TEMP_SAME_C = 0.5f;  // two refused readings this close tell the same story
inline bool temp_plausible(float value, float previous, bool known) {
  return !known || std::fabs(value - previous) <= TEMP_JUMP_MAX_C;
}

// Escape hatch shared by both gates: the reference itself may be wrong (stale after an outage, or
// corrupted), so the third refused value in a row that AGREES with the one before it is adopted.
// Agrees, not equals: while it rains the total moves between frames, and asking for equality refused
// the rain for as long as the shower lasted. One emission counts once, however often the RMT
// delivers it, hence the TX counter.
struct RefusalStreak {
  static constexpr uint8_t NEEDED = 3;
  float value{0.0f};
  uint32_t at_ms{0};
  uint8_t count{0};  // 0 = the last value was accepted
  uint8_t tx_counter{0};

  // Records a refused value; true = adopt it. `agrees` compares it with `value` (see the gates).
  bool refuse(float v, uint32_t now_ms, uint8_t tx, bool agrees) {
    if (this->count == 0 || !agrees) {
      this->count = 1;
    } else if (tx != this->tx_counter && this->count < NEEDED) {
      this->count++;
    }
    this->value = v;
    this->at_ms = now_ms;
    this->tx_counter = tx;
    return this->count >= NEEDED;
  }
};

// The gates: true = the value may be published. They never clear the streak: the caller does, once
// the frame is accepted for good (another guard may still drop it).
inline bool rain_gate(RefusalStreak &streak, float value, float previous, bool known,
                      uint32_t elapsed_ms, uint32_t now_ms, uint8_t tx) {
  return rain_plausible(value, previous, known, elapsed_ms) ||
         streak.refuse(value, now_ms, tx,
                       rain_plausible(value, streak.value, true, now_ms - streak.at_ms));
}

inline bool temp_gate(RefusalStreak &streak, float value, float previous, bool known,
                      uint32_t now_ms, uint8_t tx) {
  return temp_plausible(value, previous, known) ||
         streak.refuse(value, now_ms, tx, std::fabs(value - streak.value) < TEMP_SAME_C);
}

// A repaired frame needs something to be compared with: the last accepted frame, or, when there is none
// recent enough (boot, long outage), the repaired frames before it: the third in a row that agrees with
// its predecessor is accepted. Without that way out, a link yielding only repaired frames would stay
// mute for ever.
struct RepairStreak {
  static constexpr uint8_t NEEDED = 3;
  static constexpr uint32_t MAX_AGE_MS = 600000;  // older than 10 min, a frame proves nothing
  Frame last{};
  uint32_t at_ms{0};
  uint8_t count{0};

  bool confirm(const Frame &f, uint32_t now_ms) {
    const uint32_t age_ms = now_ms - this->at_ms;
    if (this->count > 0 && age_ms <= MAX_AGE_MS && continuity_ok(f, this->last) &&
        rain_plausible(f.rain_mm, this->last.rain_mm, true, age_ms)) {
      // One emission counts once, however often the RMT delivers it.
      if (f.tx_counter != this->last.tx_counter && this->count < NEEDED) {
        this->count++;
      }
    } else {
      this->count = 1;
    }
    this->last = f;
    this->at_ms = now_ms;
    return this->count >= NEEDED;
  }
};

// True = the repaired frame may be published. `known` = `previous` was accepted `elapsed_ms` ago.
inline bool repair_gate(RepairStreak &streak, const Frame &f, const Frame &previous, bool known,
                        uint32_t elapsed_ms, uint32_t now_ms) {
  if (known && elapsed_ms <= RepairStreak::MAX_AGE_MS) {
    return continuity_ok(f, previous);
  }
  return streak.confirm(f, now_ms);
}

// Replaces the rain of a valid frame and keeps the frame valid (checksum redone).
inline void set_rain(uint8_t *frame, float rain_mm) {
  const uint16_t ticks = (uint16_t) (rain_mm / 0.233f + 0.5f);
  frame[13] = (uint8_t) ((ticks >> 8) + 1);  // +1 per byte: see decode()
  frame[14] = (uint8_t) ((ticks & 0xFF) + 1);
  uint8_t sum = 0;
  for (size_t i = 0; i < 19; i++) {
    sum = (uint8_t) (sum + frame[i]);
  }
  frame[19] = sum;
}

// `in`: 21 payload bytes (sync already done by the CC1101 in packet mode).
inline bool decode(const uint8_t *in, Frame &out, const char **reason) {
  // `valid` describes THIS frame, not the previous one: cleared on entry so a REFUSED frame can
  // never come out marked valid (it used to be set before the plausibility gate).
  out.valid = false;
  if (in[0] != 0xAA || in[1] != 0x00) {
    *reason = "header";
    return false;
  }
  if (!checksum_ok(in)) {
    *reason = "checksum";
    return false;
  }
  if (!counter_ok(in)) {
    *reason = "tx_counter";
    return false;
  }

  uint8_t b[FRAME_BYTES];
  for (size_t i = 0; i < FRAME_BYTES; i++) b[i] = in[i];
  // Multi-byte values are transmitted with a -1 offset on each byte.
  const int shift[] = {8, 9, 11, 12, 13, 14, 16, 17};
  for (int i : shift) b[i] = (uint8_t)(b[i] - 1);

  out.id = (uint16_t)((in[2] << 8) | in[3]);
  out.channel = in[1] & 0x0F;
  out.battery_low = (in[4] & 0x80) != 0;
  out.tx_counter = in[18];

  int temp_raw = (in[5] << 8) | in[6];
  out.temp_c = (temp_raw - 500) * 0.1f;
  out.humidity = in[7];

  int wind_raw = (b[8] << 8) | b[9];
  out.wind_kmh = wind_raw / 8.333f;
  out.gust_kmh = in[10] / 1.25f;
  out.wind_dir_deg = (uint16_t)(((b[11] & 0x0F) << 8) | b[12]);
  int rain_raw = (b[13] << 8) | b[14];
  out.rain_mm = rain_raw * 0.233f;
  out.uv_index = (in[15] & 0x1F) - 1;
  uint16_t lux_raw = (uint16_t)((b[16] << 8) | b[17]);
  out.lux = (lux_raw & 0x8000) ? (uint32_t)((lux_raw & 0x7FFF) * 10) : lux_raw;

  // Plausibility gate: a frame can pass header + checksum + counter and still be false. Measured
  // over 1 h: 2 of 181 published frames (1.6 %) carried a one-bit shift, which doubles the value
  // bytes — e.g. direction 779° and 835°, rain 178.2 mm instead of 59.2. Physically impossible.
  if (out.wind_dir_deg > 359) {
    *reason = "direction";
    return false;
  }
  if (out.humidity > 100) {
    *reason = "humidity";
    return false;
  }
  if (out.temp_c < -40.0f || out.temp_c > 60.0f) {
    *reason = "temperature";
    return false;
  }
  // Wide but finite upper bounds: a domestic anemometer does not exceed them, while a bit shift
  // doubles them. Compared at the limit plus the rounding margin (WIND_LIMIT_MARGIN_KMH) so a
  // legitimate 180 km/h frame is not refused; see the WIND_LIMIT_KMH comment.
  if (out.wind_kmh > WIND_LIMIT_KMH + WIND_LIMIT_MARGIN_KMH ||
      out.gust_kmh > WIND_LIMIT_KMH + WIND_LIMIT_MARGIN_KMH) {
    *reason = "wind";
    return false;
  }
  if (out.uv_index < 0 || out.uv_index > 16) {
    *reason = "uv";
    return false;
  }

  // The frame passed the WHOLE gate: valid, and only now. Setting `valid` before the checks let a
  // REFUSED frame come out with `valid == true`.
  out.valid = true;
  return true;
}

inline std::string to_json(const Frame &f) {
  char buf[320];
  snprintf(buf, sizeof(buf),
           "{\"id\":%u,\"channel\":%u,\"battery_low\":%s,\"temp_c\":%.1f,\"humidity\":%u,"
           "\"wind_kmh\":%.1f,\"gust_kmh\":%.1f,\"wind_dir_deg\":%u,\"rain_mm\":%.1f,"
           "\"uv_index\":%d,\"lux\":%u,\"tx_counter\":%u}",
           (unsigned) f.id, (unsigned) f.channel, f.battery_low ? "true" : "false", f.temp_c,
           (unsigned) f.humidity, f.wind_kmh, f.gust_kmh, (unsigned) f.wind_dir_deg, f.rain_mm,
           f.uv_index, (unsigned) f.lux, (unsigned) f.tx_counter);
  return std::string(buf);
}

// ---------------------------------------------------------------------------------------
// Pulses → frame chain (asynchronous path: CC1101 async serial + remote_receiver)
// ---------------------------------------------------------------------------------------
// The CC1101 outputs the demodulated signal on GDO0; `remote_receiver` turns it into signed pulse
// durations (sign = level: positive = mark = 1, negative = space = 0). This block does the rest —
// durations → NRZ bits then sync-word search — with no hardware access (off-board testable).

// End of the sync word: the frame is preceded by AA AA AA then CA CA 54, and the 21 payload bytes
// start right after. Search THIS pattern (not the whole preamble): a capture may start mid-preamble.
static const uint8_t SYNC_WORD[2] = {0xCA, 0x54};
static constexpr size_t SYNC_BYTES = 2;

// A level held longer than this (in bit periods) is not data but a gap between bursts: skip it
// instead of dropping the capture — the useful frame may follow.
static constexpr int32_t MAX_RUN_BITS = 64;

// Capacity of the durations → bits conversion (an RMT capture holds ~200 bits).
static constexpr size_t MAX_BITS = 4096;

// Below this pulse count, no Vevor burst can fit.
static constexpr size_t MIN_TIMINGS = 40;

// Above this length the capture holds a WHOLE burst — measured here: 176-184 pulses (the C3 RMT
// sometimes splits it: 96+82, 94+70…). Only shorter captures are FRAGMENTS to stitch; stitching a
// longer one re-reads the previous burst (measured: 60 frames for 31 distinct measurements).
static constexpr size_t MAX_FRAGMENT_TIMINGS = 160;

// True ONLY for a capture too short to hold a WHOLE burst — the only case where stitching makes
// sense. A complete burst (176-184 pulses) is never stored as a fragment, so never stitched in
// front of the next (the component calls this; the test exercises it at the bounds).
inline bool is_fragment(size_t count) {
  return count >= MIN_TIMINGS && count <= MAX_FRAGMENT_TIMINGS;
}

// ---------------------------------------------------------------------------------------
// WATCHDOG POLICY (pure, so it is testable off-board)
// ---------------------------------------------------------------------------------------
// Does a silence justify a restart? ONLY a chip that is not hearing anything does. A receiver whose
// captures are healthy (well above the pulse threshold) yet carry no frame is MASKED: another
// station's telegram is on the air and rebooting fixes nothing. Measured 08/10/2026 — 2445 real
// captures replayed off-board, the 1854 of 400-599 pulses hold ZERO frames and the sync word is
// simply absent; on the card `RMT captures` kept stepping every 20 s while `Valid frames` stood
// still for 182 s, and the restart that followed cured nothing. Hence:
//   frame decoded             -> no restart, the reception works;
//   healthy capture, no frame -> MASKED: never a restart (busy band, live chip);
//   nothing but short captures-> DEAF: a restart is the last resort, after 180 s.
inline bool restart_justified(bool frame_decoded, bool healthy_capture, uint32_t silent_s,
                              uint32_t max_restart_delay_s) {
  return !frame_decoded && !healthy_capture && silent_s >= max_restart_delay_s;
}

// The watchdog's slot counters, all in consecutive slots. `healthy` must describe the captures of
// THAT slot only: judged on the last capture ever received, a chip that stops delivering right after
// a good burst looks healthy for ever. A slot without any capture is therefore a deaf slot.
struct WatchSlots {
  uint32_t silent{0};  // no decoded frame, whatever was heard: drives the sparse backup restart
  uint32_t deaf{0};    // nothing usable heard: drives the re-arm and the restart
  uint32_t masked{0};  // heard, but undecodable

  void close_slot(bool frame_decoded, bool healthy) {
    if (frame_decoded) {
      *this = WatchSlots{};
      return;
    }
    this->silent++;
    // Separate streaks: after a long busy band, ONE empty slot must not count as minutes of deafness.
    this->deaf = healthy ? 0 : this->deaf + 1;
    this->masked = healthy ? this->masked + 1 : 0;
  }
};

// Past ten restarts in a row, only one slot in 45 (15 min) may restart, so a genuinely mute board
// cannot loop for ever. `reboots` = restarts already done.
inline bool restart_braked(uint32_t reboots, uint32_t deaf_slots) {
  return reboots >= 10 && (deaf_slots % 45u) != 0u;
}

// ---------------------------------------------------------------------------------------
// RECEPTION LOSS (pure, so it is testable off-board)
// ---------------------------------------------------------------------------------------
// The station transmits every 39 counter units of 0.513 s.
static constexpr uint32_t EMISSION_PERIOD_MS = 20007;

// Emissions missed since the last accepted frame. One is missed only once it is half a period late,
// so a healthy link never loses a point between two frames.
inline uint32_t missed_emissions(uint32_t since_last_ms) {
  return since_last_ms < EMISSION_PERIOD_MS / 2
             ? 0u
             : (since_last_ms - EMISSION_PERIOD_MS / 2) / EMISSION_PERIOD_MS;
}

// Without a new frame for this long (15 emissions), the published measurements no longer describe the
// weather. Beyond the 182 s a busy band was measured to last, and the 180 s of the deaf restart.
static constexpr uint32_t STALE_AFTER_MS = 300000;

// ---------------------------------------------------------------------------------------
// STATION VOTES (pure, so it is testable off-board)
// ---------------------------------------------------------------------------------------
// One valid frame is not enough to name a station: it can be a neighbour heard once, or a repaired
// frame. An ID is confirmed by three direct frames, or six repaired ones (a link that only yields
// repaired frames must still be able to learn). One slot per ID rather than "N in a row": two
// stations heard alternately would never give N in a row.
struct StationVotes {
  static constexpr uint8_t DIRECT = 2;
  static constexpr uint8_t REPAIRED = 1;
  static constexpr uint8_t NEEDED = 6;
  struct Slot {
    uint16_t id;
    uint8_t score;       // 0 = free slot
    uint8_t tx_counter;  // of the last frame counted: the RMT can deliver one burst twice
  };
  Slot slots[4]{};

  // Counts one valid frame; true once this ID is confirmed.
  bool hear(uint16_t id, uint8_t tx_counter, bool repaired) {
    Slot *slot = nullptr;
    Slot *weakest = &this->slots[0];
    for (Slot &s : this->slots) {
      if (s.score > 0 && s.id == id) {
        slot = &s;
      }
      if (s.score < weakest->score) {
        weakest = &s;
      }
    }
    if (slot == nullptr) {
      slot = weakest;
      *slot = Slot{id, 0, 0};
    } else if (slot->tx_counter == tx_counter) {
      return slot->score >= NEEDED;
    }
    slot->tx_counter = tx_counter;
    const uint8_t score = (uint8_t) (slot->score + (repaired ? REPAIRED : DIRECT));
    slot->score = score < NEEDED ? score : NEEDED;
    return slot->score >= NEEDED;
  }

  void forget(uint16_t id) {
    for (Slot &s : this->slots) {
      if (s.id == id) {
        s = Slot{};
      }
    }
  }
};

// Bit periods tried at each capture, in order. The values bracket what is known: 90 µs (published,
// and the witness build's period), 88.3 µs (user measurement → 11 325 baud), 87 µs (rtl_433). The
// period is not assumed: the winner is found at the decoded frame and logged.
static const int32_t PERIOD_CANDIDATES[] = {90, 88, 89, 87};
// Measured: widening this grid (86-90, then 85.0-91.0 µs in 0.1 steps) decodes not one more of the
// six dump captures (1/6 without the net, whatever the grid). The exact bit rate is not the lock;
// do not touch it without a measurement that proves it (dev/docs/bit-jitter-analysis.md).
static constexpr size_t PERIOD_CANDIDATE_COUNT =
    sizeof(PERIOD_CANDIDATES) / sizeof(PERIOD_CANDIDATES[0]);

// Pulse durations → NRZ bits (round to the nearest period multiple). `invert` swaps levels: the
// GDO0 output polarity depends on the module and must not be assumed.
inline size_t timings_to_bits(const int32_t *timings, size_t count, int32_t period_us, bool invert,
                              uint8_t *bits, size_t max_bits) {
  const int32_t half = period_us / 2;
  size_t n = 0;
  for (size_t i = 0; i < count; i++) {
    const int32_t v = timings[i];
    const uint8_t level = (v > 0) ? 1 : 0;
    const int32_t duration = (v > 0) ? v : -v;
    int32_t run = (duration + half) / period_us;
    if (run < 1) {
      run = 1;
    }
    if (run > MAX_RUN_BITS) {
      continue;
    }
    for (int32_t k = 0; k < run; k++) {
      if (n >= max_bits) {
        return n;
      }
      bits[n++] = invert ? (uint8_t)(1 - level) : level;
    }
  }
  return n;
}

// Same conversion, but the period is in TENTHS of a microsecond: the period measured on a burst is
// 88.5 µs, which an integer cannot represent. Rounding is strictly the same (nearest multiple).
inline size_t timings_to_bits_fin(const int32_t *timings, size_t count, int32_t period_x10,
                                  bool invert, uint8_t *bits, size_t max_bits) {
  const int32_t half = period_x10 / 2;
  size_t n = 0;
  for (size_t i = 0; i < count; i++) {
    const int32_t v = timings[i];
    const uint8_t level = (v > 0) ? 1 : 0;
    const int32_t duration = (v > 0) ? v : -v;
    int32_t run = (duration * 10 + half) / period_x10;
    if (run < 1) {
      run = 1;
    }
    if (run > MAX_RUN_BITS) {
      continue;
    }
    for (int32_t k = 0; k < run; k++) {
      if (n >= max_bits) {
        return n;
      }
      bits[n++] = invert ? (uint8_t)(1 - level) : level;
    }
  }
  return n;
}

// ---------------------------------------------------------------------------------------
// BIT PERIOD MEASURED ON THE BURST (tenths of µs; 0 = estimation refused)
// ---------------------------------------------------------------------------------------
// Measured: this station transmits at 88.5-88.9 µs (the reference project measures 88.3 µs); the
// 90 µs constant inherited from rtl_433 was wrong by 2 %. The rate depends on the transmitter, the
// crystal and the demodulator, so it is MEASURED on each burst — no station constant: flash and go.
//
// Method (validated offline on six real bursts: 88.5-88.9 µs): the starting estimate is the median
// of the 45-115 µs window — a PROTOCOL window (a bit is ~90 µs), not station-specific; widening it
// would let in the 45-50 µs parasite edges and two-bit pulses.
//
// Consolidation, three passes: mean of d / round(d / T) over durations >= 0.55·T. Shorter ones are
// parasites (a bit cannot be shorter than half a period); the division rescales 2-, 3-bit pulses.
// No allocation: the histogram is static (one task, single-threaded host test).
static constexpr int32_t PERIOD_MIN_X10 = 500;    // 50 µs: shorter is not a plausible bit
static constexpr int32_t PERIOD_MAX_X10 = 1500;   // 150 µs: neither is longer
// ACCEPTANCE band, much tighter than the plausibility window above: what a real transmitter uses.
// This station measures 88.5-88.9 µs, the reference project 88.3, and the fallback grid covers
// 87-90. Measured 08/10/2026: on a burst polluted by another station's long telegrams the estimate
// drifts to 66.3 µs (intruder alone) and 75.5 µs (frame + intruder) — both INSIDE 50-150 µs, so
// they used to be tried first and only the grid saved the frame. Outside ±5 % of the centre the
// estimate is worse than the grid: refuse it.
static constexpr int32_t PERIOD_BAND_MIN_X10 = 840;   // 84 µs
static constexpr int32_t PERIOD_BAND_MAX_X10 = 940;   // 94 µs
static constexpr int32_t WINDOW_LOW_US = 45;      // low bound of the protocol window
static constexpr int32_t WINDOW_HIGH_US = 115;    // high bound
static constexpr int HIST_MAX_US = 400;

inline int32_t estimate_period_x10(const int32_t *timings, size_t count) {
  static uint16_t histo[HIST_MAX_US];
  for (int i = 0; i < HIST_MAX_US; i++) {
    histo[i] = 0;
  }
  size_t utiles = 0;
  for (size_t i = 0; i < count; i++) {
    int32_t d = timings[i] > 0 ? timings[i] : -timings[i];
    if (d > 0 && d < HIST_MAX_US) {
      histo[d]++;
      utiles++;
    }
  }
  if (utiles < 20) {
    return 0;
  }
  // Median of the protocol window (fallback: median of everything if the window is empty).
  int64_t base = 0;
  for (int band = 0; band < 2 && base == 0; band++) {
    const int low = band == 0 ? WINDOW_LOW_US : 1;
    const int high = band == 0 ? WINDOW_HIGH_US : HIST_MAX_US - 1;
    size_t total = 0;
    for (int b = low; b <= high; b++) {
      total += histo[b];
    }
    if (total < 10) {
      continue;
    }
    const size_t milieu = total / 2;
    size_t cumul = 0;
    for (int b = low; b <= high; b++) {
      cumul += histo[b];
      if (cumul > milieu) {
        base = b * 10;
        break;
      }
    }
  }
  if (base <= 0) {
    return 0;
  }
  // Consolidation: rescale each pulse to one bit and average.
  int32_t T = (int32_t) base;
  for (int passe = 0; passe < 3; passe++) {
    const int32_t threshold = (T * 55) / 100;   // tenths of µs, like T
    int64_t sum_bytes = 0;
    size_t n = 0;
    for (size_t i = 0; i < count; i++) {
      const int32_t d = timings[i] > 0 ? timings[i] : -timings[i];
      if (d * 10 < threshold) {
        continue;
      }
      int32_t k = (d * 10 + T / 2) / T;   // number of bits in this pulse
      if (k < 1) {
        k = 1;
      }
      sum_bytes += (int64_t)(d * 10) / k;     // duration rescaled to one bit
      n++;
    }
    if (n < 5) {
      return 0;
    }
    const int32_t nouveau = (int32_t)(sum_bytes / (int64_t) n);
    if (nouveau == T) {
      break;
    }
    T = nouveau;
  }
  if (T < PERIOD_BAND_MIN_X10 || T > PERIOD_BAND_MAX_X10) {
    return 0;   // outside the transmitters' band: the fallback grid is better
  }
  return T;
}

// Search the NEXT sync word from *from_bit, then rebuild the 21 following bytes. *from_bit is
// advanced past the found candidate so the caller can enumerate them all: decode() decides, a wrong
// alignment must not hide the right one.
inline bool find_frame_candidate(const uint8_t *bits, size_t bit_count, uint8_t *out,
                                 size_t *from_bit, size_t *payload_bit = nullptr,
                                 size_t margin = 0) {
  const size_t sync_bits = SYNC_BYTES * 8;
  const size_t frame_bits = FRAME_BYTES * 8;
  // `margin` = 1 allows a payload ONE BIT SHORT: a pulse that lost a bit makes the stream shorter,
  // and without this margin the frame no longer fits the window, so no candidate is produced and
  // the insertion repair is never reached. Missing bits beyond the stream count as 0 (deterministic).
  for (size_t start = *from_bit; start + sync_bits + frame_bits >= margin &&
                               start + sync_bits + frame_bits - margin <= bit_count;
       start++) {
    bool match = true;
    for (size_t i = 0; i < sync_bits; i++) {
      const uint8_t expected = (uint8_t)((SYNC_WORD[i / 8] >> (7 - (i % 8))) & 0x01);
      if (bits[start + i] != expected) {
        match = false;
        break;
      }
    }
    if (!match) {
      continue;
    }
    const size_t payload = start + sync_bits;
    if (payload_bit != nullptr) {
      *payload_bit = payload;
    }
    for (size_t b = 0; b < FRAME_BYTES; b++) {
      uint8_t byte = 0;
      for (size_t k = 0; k < 8; k++) {
        const size_t i = payload + b * 8 + k;
        byte = (uint8_t)((byte << 1) | (i < bit_count ? bits[i] : 0));
      }
      out[b] = byte;
    }
    *from_bit = start + 1;
    return true;
  }
  return false;
}

// REPAIR BY INSERTING ONE BIT (measured mechanism): a pulse counted as one bit was worth two, so
// everything after shifts by one bit and values double (02 22 → 04 44). Inserting one bit at the
// right position repairs two of six dump bursts; deleting one repaired none.
//
// PHYSICAL CONSTRAINT (added 04/10/2026 after a production defect — dev/docs/zero-wind-fabrication.md):
// a lost bit comes from a pulse whose duration was rounded DOWN, so the recovered bit can only
// EXTEND the run of the preceding bit: same level. The first version searched an insertion of ANY
// value at ANY position, and `decode()` cannot tell a wrong position from the right one when the
// byte sum happens to be preserved — the checksum is a plain sum (professionally: "a frame can
// pass header + checksum + counter and still be WRONG"). Measured on a zero-wind frame
// (b[8..10] = 01 01 00): 14 of the ~168 loss positions produced a checksum-valid, plausible frame
// with wind 46.0 km/h and gust 102.4 km/h (b[8..10] = 02 80 80) — because
// 0x01+0x01+0x00 = 0x02+0x80+0x80 (mod 256), so checksum, counter and the whole plausibility gate
// stay green; the repair published them (141 such frames in production on 04/10). With the
// constraint none of them is published any more (the recovered frame is the true one, or no frame
// at all). The repair still recovers the same share of real bursts.
//
// Bounded: a single insertion, then header + checksum + counter + plausibility must all pass.
inline bool repair_by_insertion(const uint8_t *bits, size_t bit_count, size_t payload_bit,
                                uint8_t *candidate) {
  const size_t frame_bits = FRAME_BYTES * 8;
  // A payload one bit short: the last insertion point is its end. Further, the loop would read a bit
  // left over from the previous conversion.
  const size_t available = bit_count - payload_bit;
  const size_t last_q = available < frame_bits ? available : frame_bits;
  for (size_t q = 0; q <= last_q; q++) {
    // The recovered bit continues the preceding pulse: same level as the bit that precedes the
    // insertion point (for q = 0, the last bit transmitted before the payload, i.e. the sync word).
    const size_t precedent = payload_bit + q;
    const uint8_t insere = precedent > 0 ? (uint8_t)(bits[precedent - 1] & 1) : 0;
    uint8_t attempt[FRAME_BYTES];
    for (size_t b = 0; b < FRAME_BYTES; b++) {
      uint8_t octet = 0;
      for (size_t k = 0; k < 8; k++) {
        const size_t i = b * 8 + k;
        const uint8_t bit = (i < q) ? bits[payload_bit + i]
                                     : ((i == q) ? insere : bits[payload_bit + i - 1]);
        octet = (uint8_t)((octet << 1) | bit);
      }
      attempt[b] = octet;
    }
    Frame f;
    const char *reason = "";
    if (decode(attempt, f, &reason)) {
      for (size_t i = 0; i < FRAME_BYTES; i++) {
        candidate[i] = attempt[i];
      }
      return true;
    }
  }
  return false;
}

// Try ONE period (tenths of µs) and both polarities: direct decoding only, or (`repair`) the two
// bounded repairs. `rejected_out` counts the candidates that even the repairs could not save.
inline bool try_period(const int32_t *timings, size_t count, int32_t period_x10,
                            bool repair, uint8_t *bits, size_t max_bits, uint8_t *raw_out,
                            bool *inverted_used, size_t *rejected_out) {
  const size_t needed = SYNC_BYTES * 8 + FRAME_BYTES * 8;
  for (int polarity = 0; polarity < 2; polarity++) {
    const bool invert = (polarity == 1);
    const size_t n = timings_to_bits_fin(timings, count, period_x10, invert, bits, max_bits);
    // SATURATED conversion (buffer full): the stream is truncated, no longer interpretable. One bit
    // SHORT of a full frame is accepted: exactly the shortened-pulse case that the insertion repair
    // can restore.
    if (n >= max_bits || n + 1 < needed) {
      continue;
    }
    // Two passes: the full payload first; if no frame comes out, search again tolerating one missing
    // bit. Rejects are counted only on the first pass, or the same candidate would be counted twice.
    for (size_t margin = 0; margin < 2; margin++) {
      size_t from = 0;
      size_t payload_bit = 0;
      uint8_t candidate[FRAME_BYTES];
      Frame frame;
      const char *reason = "";
      while (find_frame_candidate(bits, n, candidate, &from, &payload_bit, margin)) {
        bool ok = decode(candidate, frame, &reason);
        if (!ok && repair) {
          // ONE-BIT TOLERANCE ON THE HEADER BYTE (measured): byte 0 arrives with one wrong bit
          // (0xAB, 0xAE or 0xEA instead of 0xAA) while the next bytes are exact — a mis-timed edge,
          // not the frame. Safe only because checksum + counter + plausibility must then all pass.
          uint8_t corrige[FRAME_BYTES];
          for (uint8_t k = 0; k < 8 && !ok; k++) {
            for (size_t i = 0; i < FRAME_BYTES; i++) {
              corrige[i] = candidate[i];
            }
            corrige[0] = (uint8_t)(corrige[0] ^ (uint8_t)(1u << k));
            if (decode(corrige, frame, &reason)) {
              for (size_t i = 0; i < FRAME_BYTES; i++) {
                candidate[i] = corrige[i];
              }
              ok = true;
            }
          }
        }
        if (!ok && repair) {
          // Then the one-bit insertion repair (see repair_by_insertion). Measured cost: 168
          // positions × 21 bytes ≈ 28 000 operations, under 1 ms at 160 MHz, and only when a sync
          // was found but no frame decoded.
          ok = repair_by_insertion(bits, n, payload_bit, candidate);
        }
        if (ok) {
          for (size_t i = 0; i < FRAME_BYTES; i++) {
            raw_out[i] = candidate[i];
          }
          if (inverted_used != nullptr) {
            *inverted_used = invert;
          }
          return true;
        }
        // Sync word found but frame REFUSED: the real decoding-noise counter, distinct from
        // "nothing reaches the chip".
        if (rejected_out != nullptr && repair && margin == 0) {
          (*rejected_out)++;
        }
      }
    }
  }
  return false;
}

// Full chain: the bit period MEASURED on the burst first (no station constant), then the fixed
// fallback grid for when the estimate is refused (noise) or off, each with both polarities.
// Two passes over ALL the periods: the repairs run only if no period decodes directly, or a repair at
// the first period would win over an exact frame at the next one. `period_used` is in TENTHS of µs.
// `rejected_out` grows by ONE at most: every period finds the same undecodable frame again.
inline bool decode_timings(const int32_t *timings, size_t count, const int32_t *periods,
                           size_t period_count, uint8_t *bits, size_t max_bits, uint8_t *raw_out,
                           int32_t *period_used, bool *inverted_used,
                           size_t *rejected_out = nullptr, bool *repaired_out = nullptr) {
  if (repaired_out != nullptr) {
    *repaired_out = false;
  }
  if (count < MIN_TIMINGS) {
    return false;
  }
  const int32_t measured = estimate_period_x10(timings, count);
  size_t refused = 0;
  for (const bool repair : {false, true}) {
    for (size_t p = 0; p <= period_count; p++) {
      const int32_t period = p == 0 ? measured : periods[p - 1] * 10;
      if (period == 0 || !try_period(timings, count, period, repair, bits, max_bits, raw_out,
                                     inverted_used, &refused)) {
        continue;
      }
      if (period_used != nullptr) {
        *period_used = period;
      }
      if (repaired_out != nullptr) {
        *repaired_out = repair;
      }
      return true;
    }
  }
  if (rejected_out != nullptr && refused > 0) {
    (*rejected_out)++;
  }
  return false;
}

// Stitch two burst FRAGMENTS (see MAX_FRAGMENT_TIMINGS). The RMT cut can fall MID-PULSE: two
// half-pulses then share the same sign and must be added to recover the original pulse, or each
// splice invents an edge and shifts every following bit. `out` holds prev_count + cur_count.
inline size_t stitch_fragments(const int32_t *prev, size_t prev_count, const int32_t *cur,
                               size_t cur_count, int32_t *out, size_t max_out) {
  size_t n = 0;
  for (size_t i = 0; i < prev_count && n < max_out; i++) {
    out[n++] = prev[i];
  }
  size_t first = 0;
  if (n > 0 && cur_count > 0 && ((out[n - 1] >= 0) == (cur[0] >= 0))) {
    out[n - 1] += cur[0];
    first = 1;
  }
  for (size_t i = first; i < cur_count && n < max_out; i++) {
    out[n++] = cur[i];
  }
  return n;
}

}  // namespace vevor