// SPDX-License-Identifier: GPL-3.0-or-later
// Tests of the component itself (vevor_7in1.cpp) — run WITHOUT hardware.
//
// test_decoder.cpp covers the pure functions of vevor_protocol.h. This file covers what holds them
// together: the ORDER of the guards in dump(), the state kept between frames, the watchdog, and what
// is written to NVS. The real source is compiled against the fakes in stubs/, and a simulated station
// transmits every 20 s through the whole chain, pulses included.
//
// Built and run by dev/tools/run_tests.sh (exit code 0 = all passed).

#include <cmath>
#include <cstdio>
#include <string>
#include <vector>

#include "number/vevor_parameter.h"
#include "vevor_7in1.h"

using esphome::vevor_7in1::Vevor7in1;
using esphome::vevor_7in1::VevorParameter;

static int g_failures = 0;
static int g_checks = 0;

static void expect(bool condition, const std::string &label) {
  g_checks++;
  if (!condition) {
    g_failures++;
    printf("  [\033[31mFAIL\033[0m] %s\n", label.c_str());
  }
}

static void expect_eq(long got, long want, const std::string &label) {
  expect(got == want, label + " : got " + std::to_string(got) + ", wanted " + std::to_string(want));
}

static constexpr uint16_t OURS = 0x84CB;
static constexpr uint16_t NEIGHBOUR = 0x1A2B;
static constexpr uint8_t PARAM_STATION_ID = 2;  // vevor_7in1.cpp

// What a station measures. The defaults are an ordinary dry day.
struct Weather {
  int rain_ticks = 254;
  float temp_c = 15.0f;
  int wind_raw = 0;  // 8.333 units per km/h
};

struct Station {
  uint16_t id;
  uint8_t counter = 5;

  // Next emission: 21 valid bytes, checksum and counter included.
  std::vector<uint8_t> frame(const Weather &w) {
    this->counter += 39;
    const int temp = (int) lroundf(w.temp_c * 10.0f) + 500;
    std::vector<uint8_t> b = {0xAA, 0x00, (uint8_t) (this->id >> 8), (uint8_t) this->id, 0x16,
                              (uint8_t) (temp >> 8), (uint8_t) temp, 0x50,
                              (uint8_t) ((w.wind_raw >> 8) + 1), (uint8_t) ((w.wind_raw & 0xFF) + 1),
                              0x05, 0x02, 0x22,
                              (uint8_t) ((w.rain_ticks >> 8) + 1),
                              (uint8_t) ((w.rain_ticks & 0xFF) + 1), 0x02, 0x31, 0xDF,
                              this->counter, 0, (uint8_t) (this->counter + 1)};
    uint8_t sum = 0;
    for (size_t i = 0; i < 19; i++)
      sum = (uint8_t) (sum + b[i]);
    b[19] = sum;
    return b;
  }
};

// One header bit lost on the air: the decoder has to REPAIR the frame.
static std::vector<uint8_t> damaged(std::vector<uint8_t> frame) {
  frame[0] = 0xEA;
  return frame;
}

// 11 preamble bytes give the length of the real bursts (162 to 184 pulses): the component treats a
// shorter capture as a fragment.
static std::vector<int32_t> pulses(const std::vector<uint8_t> &frame, size_t preamble = 11) {
  std::vector<uint8_t> bytes(preamble, 0xAA);
  bytes.push_back(0xCA);
  bytes.push_back(0x54);
  bytes.insert(bytes.end(), frame.begin(), frame.end());
  std::vector<int32_t> out;
  int level = 1;
  int32_t run = 0;
  for (uint8_t byte : bytes) {
    for (int k = 7; k >= 0; k--) {
      const int bit = (byte >> k) & 1;
      if (bit != level) {
        out.push_back(level != 0 ? run : -run);
        level = bit;
        run = 0;
      }
      run += 90;
    }
  }
  out.push_back(level != 0 ? run : -run);
  return out;
}

// Same length as a real burst, but no sync word in it: a busy band.
static std::vector<int32_t> foreign_burst() {
  std::vector<int32_t> out;
  for (int i = 0; i < 180; i++)
    out.push_back((i % 2) == 0 ? 180 : -180);
  return out;
}

static void power_cut() {
  stub::ram.clear();
  stub::now_ms = 1000;
}

static void factory_reset() {
  stub::flash.clear();
  stub::save_fails = false;
  stub::reboots = 0;
  power_cut();
}

// The board, wired and set up like the YAML does.
struct Board {
  esphome::remote_receiver::RemoteReceiverComponent receiver;
  esphome::cc1101::CC1101Component radio;
  Vevor7in1 rx;
  VevorParameter id_number;
  std::vector<vevor::Frame> published;
  int stale = 0;

  explicit Board(uint16_t yaml_id = OURS) {
    this->rx.set_receiver(&this->receiver);
    this->rx.set_radio(&this->radio);
    this->rx.set_station_id(yaml_id);
    this->rx.get_frame_trigger()->stub_action = [this](std::vector<uint8_t> x) {
      vevor::Frame f;
      const char *reason = "";
      expect(x.size() == vevor::FRAME_BYTES && vevor::decode(x.data(), f, &reason),
             std::string("the frame handed to the YAML is valid ") + reason);
      this->published.push_back(f);
    };
    this->rx.get_stale_trigger()->stub_action = [this]() { this->stale++; };
    this->id_number.set_parent(&this->rx);
    this->id_number.set_parameter(PARAM_STATION_ID);
    this->rx.setup();
    this->id_number.setup();
  }

  void run(uint32_t seconds) {
    for (uint32_t i = 0; i < seconds; i++) {
      stub::now_ms += 1000;
      this->rx.loop();
      if (stub::now_ms % this->rx.stub_period_ms == 0)
        this->rx.stub_interval();
      if (stub::now_ms % 60000 == 0)
        esphome::global_preferences->sync();
    }
  }

  void capture(const std::vector<int32_t> &timings) {
    this->rx.dump(esphome::remote_base::RemoteReceiveData(timings));
  }

  // One 20 s slot with this frame at its start; `copies` = times the RMT delivers it.
  // Returns how many frames were published.
  int hear(const std::vector<uint8_t> &frame, int copies = 1) {
    const size_t before = this->published.size();
    for (int i = 0; i < copies; i++)
      this->capture(pulses(frame));
    this->run(20);
    return (int) (this->published.size() - before);
  }

  int rain_ticks() const {
    return this->published.empty() ? -1 : (int) lroundf(this->published.back().rain_mm / 0.233f);
  }
  float temp() const { return this->published.empty() ? NAN : this->published.back().temp_c; }
};

static void test_healthy_day() {
  printf("A healthy day\n");
  factory_reset();
  Board b;
  Station s{OURS};
  for (int i = 0; i < 4320; i++)
    b.hear(s.frame({}));
  expect_eq((long) b.published.size(), 4320, "24 h: every frame published once");
  expect_eq(stub::reboots, 0, "24 h: no restart");
  expect_eq(b.radio.stub_resets, 0, "24 h: no re-arm");
  expect_eq(b.stale, 0, "24 h: never out of date");
  expect(b.rx.get_reception_rate() == 100.0f, "24 h: reception rate 100 %");
}

static void test_delivery() {
  printf("Double deliveries, fragments, rejects\n");
  factory_reset();
  Board b;
  Station s{OURS};
  expect_eq(b.hear(s.frame({}), 2), 1, "a burst delivered twice is published once");
  expect_eq(b.rx.get_duplicates(), 1, "... and counted as a duplicate");

  const std::vector<int32_t> whole = pulses(s.frame({}));
  expect(!vevor::is_fragment(whole.size()), "the simulated burst is as long as a real one");
  const std::vector<int32_t> head(whole.begin(), whole.begin() + 110);
  const std::vector<int32_t> tail(whole.begin() + 110, whole.end());
  size_t before = b.published.size();
  b.capture(head);
  const uint32_t rejected = b.rx.get_rejected();
  b.capture(tail);
  expect_eq((long) (b.published.size() - before), 1, "a burst cut in two is stitched");
  expect_eq(b.rx.get_rejected(), rejected, "... and saving it costs no reject");
  b.run(20);

  // A whole burst short enough to look like a fragment, then an unreadable piece of the next one.
  const std::vector<int32_t> short_burst = pulses(s.frame({}), 3);
  expect(vevor::is_fragment(short_burst.size()), "the short burst looks like a fragment");
  before = b.published.size();
  b.capture(short_burst);
  b.run(20);
  const std::vector<int32_t> next = pulses(s.frame({}));
  b.capture(std::vector<int32_t>(next.begin(), next.begin() + 60));
  b.run(20);
  expect_eq((long) (b.published.size() - before), 1, "a decoded burst is not published again 20 s later");

  std::vector<uint8_t> broken = s.frame({});
  broken[7] ^= 0x3C;
  broken[10] ^= 0x18;
  before = b.rx.get_rejected();
  expect_eq(b.hear(broken), 0, "a corrupted frame is not published");
  expect_eq((long) (b.rx.get_rejected() - before), 1, "... and counts one reject");
}

static void test_neighbour() {
  printf("A neighbour's station\n");
  // 260 ticks: close enough to our 254 to pass the rain gate and become the reference.
  for (int neighbour_ticks : {260, 2000}) {
    factory_reset();
    Board b;
    Station ours{OURS}, other{NEIGHBOUR};
    int published = 0;
    for (int i = 0; i < 30; i++) {
      Weather w;
      w.rain_ticks = neighbour_ticks;
      b.capture(pulses(other.frame(w)));
      published += b.hear(ours.frame({}));
    }
    expect_eq(published, 30, "alternating with a neighbour at " + std::to_string(neighbour_ticks) +
                                 " ticks: all our frames published");
    expect_eq((long) b.published.back().id, OURS, "... and only ours");
    expect_eq(b.rx.get_other_station_id(), NEIGHBOUR, "... the neighbour is reported");
  }
  // Our own frames gone, the neighbour still heard: the reception works, nothing to restart.
  factory_reset();
  Board b;
  Station ours{OURS}, other{NEIGHBOUR};
  b.hear(ours.frame({}));
  for (int i = 0; i < 120; i++)
    b.hear(other.frame({}));
  expect_eq(stub::reboots, 0, "only a neighbour heard for 40 min: no restart");
  expect_eq(b.radio.stub_resets, 0, "... and no re-arm");
}

static void test_learning() {
  printf("Station ID: learning, saving, relearning\n");
  factory_reset();
  Station ours{OURS}, other{NEIGHBOUR};
  {
    Board b(0);
    b.hear(other.frame({}));
    expect_eq(b.hear(ours.frame({}), 2) + b.hear(ours.frame({}), 2), 0,
              "learning: two bursts delivered twice publish nothing");
    expect_eq(b.hear(ours.frame({}), 2), 1, "learning: the third burst is published");
    expect_eq((long) b.id_number.state, OURS, "the number entity shows the learned ID");
  }
  power_cut();
  {
    Board b(0);
    expect_eq((long) b.id_number.state, OURS, "power cut right after learning: the ID is kept");
    b.hear(ours.frame({}));
    b.id_number.stub_type(NEIGHBOUR);
    Weather w;
    w.rain_ticks = 9000;
    w.temp_c = 30.0f;
    expect_eq(b.hear(other.frame(w)), 1, "a typed ID: its first frame is not judged against ours");
    expect_eq(b.rain_ticks(), 9000, "... rain included");
  }
  power_cut();
  {
    Board b(0);
    expect_eq((long) b.id_number.state, NEIGHBOUR, "a typed ID survives a power cut");
    b.rx.relearn_station_id();
  }
  power_cut();
  {
    Board b(0);
    expect_eq((long) b.id_number.state, 0, "relearning survives a power cut");
  }
}

static void test_rain() {
  printf("Rain gate\n");
  factory_reset();
  Station s{OURS};
  Weather w;
  {
    Board b;
    b.hear(s.frame(w));
    w.rain_ticks = 254 + 32768;  // bit 15 flipped
    w.temp_c = 16.5f;
    expect_eq(b.hear(s.frame(w)), 1, "corrupted rain: the rest of the frame is published");
    expect_eq(b.rain_ticks(), 254, "... with the last good total");
    expect(std::fabs(b.temp() - 16.5f) < 0.01f, "... and the new temperature");
    expect_eq(b.hear(s.frame(w), 2), 1, "second refusal, delivered twice");
    expect_eq(b.rain_ticks(), 254, "a double delivery is not a third refusal");
    b.hear(s.frame(w));
    expect_eq(b.rain_ticks(), 254 + 32768, "the third consistent refusal is adopted");
  }
  factory_reset();
  {
    Board b;
    w = Weather{};
    b.hear(s.frame(w));
    b.run(3600);
    int published = 0;
    for (int i = 0; i < 100; i++) {
      w.rain_ticks = 254 + 43 + i;  // +10 mm during the outage, and still raining
      published += b.hear(s.frame(w));
    }
    expect_eq(published, 100, "1 h outage under the rain: every frame published afterwards");
    expect_eq(b.rain_ticks(), w.rain_ticks, "... with the right total");
  }
}

static void test_temperature() {
  printf("Temperature gate\n");
  factory_reset();
  Board b;
  Station s{OURS};
  Weather hot;
  hot.temp_c = 39.1f;
  b.hear(s.frame({}));
  for (int i = 0; i < 4; i++) {
    expect_eq(b.hear(s.frame(hot)), 0, "isolated jump refused");
    expect_eq(b.hear(s.frame({})), 1, "the normal frame after it is published");
  }
  expect_eq(b.hear(s.frame(hot), 2) + b.hear(s.frame(hot), 2), 0, "two refusals, delivered twice");
  expect_eq(b.hear(s.frame(hot), 2), 1, "the third in a row is adopted");
}

static void test_repaired() {
  printf("Repaired frames\n");
  factory_reset();
  Station s{OURS};
  Weather gale;
  gale.wind_raw = 383;  // 46 km/h: the fabricated wind of dev/docs/zero-wind-fabrication.md
  {
    Board b;
    b.hear(s.frame({}));
    expect_eq(b.hear(damaged(s.frame({}))), 1, "consistent with the last frame: published");
    expect_eq(b.rx.get_repairs(), 1, "... and counted as repaired");
    int published = 0;
    for (int i = 0; i < 10; i++)
      published += b.hear(damaged(s.frame(gale)));
    expect_eq(published, 0, "a false wind repeated ten times is never published");
    expect_eq(b.hear(s.frame(gale)), 1, "the same wind in a direct frame is");
    Weather wet;
    wet.wind_raw = gale.wind_raw;
    wet.rain_ticks = 254 + 32768;
    expect_eq(b.hear(damaged(s.frame(wet))), 0, "an absurd rain drops the whole repaired frame");
  }
  factory_reset();
  {
    Board b;
    expect_eq(b.hear(damaged(s.frame({}))) + b.hear(damaged(s.frame({}))), 0,
              "after a boot, two repaired frames prove nothing");
    expect_eq(b.hear(damaged(s.frame({}))), 1, "... the third consistent one is published");
  }
}

static void test_outage() {
  printf("Outage\n");
  factory_reset();
  Board b;
  Station s{OURS};
  expect(std::isnan(b.rx.get_last_frame_age()), "no frame yet: no age");
  for (int i = 0; i < 40; i++)
    b.hear(s.frame({}));
  b.run(270);
  expect_eq(b.stale, 0, "under 5 min: measurements kept");
  b.run(330);
  expect_eq(b.stale, 1, "on_stale fires once");
  expect(b.rx.get_reception_rate() < 60.0f, "the reception rate falls during the outage");
  expect_eq((long) b.rx.get_last_frame_age(), 620, "age of the last frame");
  for (int i = 0; i < 30; i++)
    s.counter += 39;
  b.hear(s.frame({}));
  b.run(600);
  expect_eq(b.stale, 2, "and again at the next outage");
}

static void test_watchdog() {
  printf("Watchdog\n");
  Station s{OURS};
  // Seconds of `scene` (called at the start of each 20 s slot) before the first restart.
  const auto first_restart = [&s](Board &b, uint32_t limit_s, const std::function<void()> &scene) {
    b.hear(s.frame({}));
    const int before = stub::reboots;
    for (uint32_t t = 20; t <= limit_s; t += 20) {
      scene();
      b.run(20);
      if (stub::reboots != before)
        return (long) t;
    }
    return -1L;
  };
  factory_reset();
  {
    Board b;
    expect_eq(first_restart(b, 3600, []() {}), 180, "total silence: restart");
    expect(b.radio.stub_resets > 0, "... after trying to re-arm the radio");
  }
  factory_reset();
  {
    Board b;
    expect_eq(first_restart(b, 3600, [&b]() { b.capture({90, -90, 90}); }), 180,
              "scraps only: restart");
  }
  factory_reset();
  {
    Board b;
    expect_eq(first_restart(b, 3600, [&b]() {
                b.capture(foreign_burst());
                b.capture({90, -90, 90});  // a short parasite does not make the chip deaf
              }), 1800, "busy band: sparse backup restart only");
    expect_eq(b.radio.stub_resets, 0, "... and no re-arm of a chip that hears");
  }
  // A mute board restarts for ever: ten times quickly, then every 15 min, one write per restart.
  factory_reset();
  int restarts = 0;
  for (; restarts < 10; restarts++) {
    Board b;
    b.run(180);
    esphome::global_preferences->sync();
    if (stub::reboots != restarts + 1)
      break;
    stub::now_ms = 1000;
  }
  expect_eq(restarts, 10, "mute board: ten restarts, one every 180 s");
  Board b;
  const int saves = stub::saves;
  b.run(880);
  expect_eq(stub::reboots, 10, "then the brake holds");
  expect_eq(stub::saves, saves, "... without writing to NVS");
  b.run(40);
  expect_eq(stub::reboots, 11, "... until 15 min");
}

static void test_saved_rain() {
  printf("Rain reference in NVS\n");
  factory_reset();
  Station s{OURS};
  Weather w, corrupted;
  corrupted.rain_ticks = 254 + 32768;
  {
    Board b;
    b.hear(s.frame(w));
    b.run(400);
    w.rain_ticks = 256;
    stub::save_fails = true;
    b.hear(s.frame(w));
    b.run(400);
    stub::save_fails = false;
    b.run(400);  // the failed write is retried
  }
  power_cut();
  {
    Board b;
    b.hear(s.frame(corrupted));
    expect_eq(b.rain_ticks(), 256, "corrupted first frame after a power cut: last total kept");
    const int saves = stub::saves;
    for (int i = 0; i < 180; i++)
      b.hear(s.frame(w));
    expect_eq(stub::saves, saves, "1 h without rain: nothing written");
    w.rain_ticks = 260;
    b.hear(s.frame(w));
    b.rx.on_safe_shutdown();
    esphome::global_preferences->sync();  // ESPHome does it too on a clean restart
  }
  power_cut();
  Board b;
  b.hear(s.frame(corrupted));
  expect_eq(b.rain_ticks(), 260, "clean restart: exact total kept");
}

int main() {
  printf("=== Vevor 7-in-1 component tests (no hardware) ===\n\n");
  test_healthy_day();
  test_delivery();
  test_neighbour();
  test_learning();
  test_rain();
  test_temperature();
  test_repaired();
  test_outage();
  test_watchdog();
  test_saved_rain();
  printf("\n%d checks, %d failure(s)\n", g_checks, g_failures);
  return g_failures == 0 ? 0 : 1;
}
