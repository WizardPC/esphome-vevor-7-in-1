// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// Vevor 7-in-1 frame extractor from the CC1101 demodulated stream.
//
// The packet mode never produced a coherent frame here; the working path is ASYNCHRONOUS. With
// `packet_mode` absent the `cc1101` component uses async serial mode (PKT_FORMAT = 3), outputs the
// demodulated signal on GDO0, and `remote_receiver` turns it into pulse durations (bits -> frames).
//
// This file holds NO protocol logic: pulses -> bytes live in `vevor_protocol.h` (pure C++, testable
// off-hardware) with validation (header, checksum, counter). Here: wire the receiver, stitch burst
// fragments, count, trigger.
//
// HARD RULE — NEVER INSTRUMENT THE CHIP FROM THIS FIRMWARE
//
// A second SPI device on the `cc1101` bus makes the chip mute: 0 RMT captures and 0 frames with it,
// 5 frames/60 s without it. Removed, not disabled (dev/docs/firmware-design-notes.md) — the chip
// must stay the only device on its bus.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "esphome/core/component.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/application.h"
#include "esphome/core/preferences.h"
#include "esphome/components/cc1101/cc1101.h"
#include "esphome/components/remote_base/remote_base.h"
#include "esphome/components/remote_receiver/remote_receiver.h"

// The pulses -> frame chain lives next to this file (`vevor_protocol.h`): ESPHome copies the WHOLE
// component folder into the build and a quoted include first searches the including file's folder,
// so no `-I` or `esphome: includes:` is needed and the component stays self-contained:
//
//   external_components:
//     - source: github://WizardPC/esphome-vevor-7-in-1@main
//       components: [vevor_7in1, cc1101]
//
// Testable off-hardware: dev/tools/run_tests.sh.
#include "vevor_protocol.h"

namespace esphome {
namespace vevor_7in1 {

static const char *const TAG = "vevor_7in1";

// Dedup window: the RMT can deliver the same burst twice (the C3 hardware buffer holds 96 symbols
// and the driver re-splits chunks). Two frames identical BYTE FOR BYTE within 5 s are a duplicate
// delivery, not a new measurement; beyond 5 s we republish.
static const uint32_t DUP_WINDOW_MS = 5000;

// Heartbeat. Without it, "no frame" cannot say whether the chip emits nothing on GDO0 or whether we
// fail to understand it — two opposite diagnoses.
static const uint32_t HEARTBEAT_MS = 5000;

class Vevor7in1 : public Component, public remote_base::RemoteReceiverDumperBase {
 public:
  void set_receiver(remote_receiver::RemoteReceiverComponent *r) { this->receiver_ = r; }
  // The radio, so the watchdog can re-arm it (a full reset, see the design notes). Declared here,
  // never driven from the YAML: the policy is code.
  void set_radio(cc1101::CC1101Component *r) { this->radio_ = r; }

  // Reception watchdog settings, changeable from Home Assistant (the `number` entities of the
  // number/ sub-platform). The component owns them; the YAML only names and bounds them.
  float get_parameter(uint8_t p) const;
  void set_parameter(uint8_t p, float value);
  // Called whenever a setting changes, whoever changed it: a learned ID must show in the number
  // entity just like a typed one.
  template<typename F> void add_on_parameter_callback(F &&callback) {
    this->parameter_callback_.add(std::forward<F>(callback));
  }
  // Put the station filter back in learning mode: the station's ID changes at every battery change,
  // so re-learning must never require a reflash.
  void relearn_station_id();
  // Initial pin, straight from the YAML (0 = learn). Runs before setup(): NVS is not open yet, so
  // this only stores the value.
  void set_station_id(uint16_t id) { this->station_id_ = id; }
  // Last OTHER station confirmed on the air, 0 = none: the neighbour's, or ours under its new ID
  // after a battery change.
  uint16_t get_other_station_id() const { return this->other_station_id_; }

  // On-demand re-arm (the "Re-apply radio config" button): EXACTLY the same gesture as the
  // watchdog, so the two cannot drift apart. It also clears the silence counter: a manual re-arm
  // gives the radio its full delay back.
  void reapply_radio() {
    this->slots_ = vevor::WatchSlots{};
    this->rearms_ = 0;
    if (this->radio_ != nullptr) {
      ESP_LOGW(TAG, "radio re-arm requested from Home Assistant");
      this->radio_->reset();
    }
  }

  void setup() override {
    if (this->receiver_ == nullptr) {
      ESP_LOGE(TAG, "no remote_receiver attached: the component cannot receive anything");
      this->mark_failed();
      return;
    }
#ifdef REMOTE_BASE_DUMPER_COUNT
    // ESPHome >= 2026.11: the dumper slot is reserved at code generation by
    // remote_base.add_dumper() in __init__.py, and the receiver installs the table itself. Calling
    // register_dumper(this) here would register the component a second time (dump() runs twice).
#else
    this->receiver_->register_dumper(this);
#endif
    this->bits_.resize(vevor::MAX_BITS);
    // Reception watchdog: the policy lives here (see watch_radio_()), never in the YAML.
    // The 20 s slot is the station's transmission period.
    this->pref_reboots_ = global_preferences->make_preference<uint32_t>(0x7A1B5747u, true);
    this->pref_reboots_.load(&this->watchdog_reboots_);
    // State that must survive a reboot: rain reference + station ID, one NVS entry (see
    // save_state_() for when it is written).
    this->pref_state_ = global_preferences->make_preference<SavedState>(0x7A1B5748u, true);
    if (this->pref_state_.load(&this->saved_)) {
      this->state_restored_ = true;
      // A YAML pin (set_station_id, non-zero) still wins; 0 = learn restores the last learned ID
      // instead of adopting whichever station speaks first — before, every reboot lost the pin.
      if (this->station_id_ == 0 && this->saved_.station_id != 0) {
        this->station_id_ = this->saved_.station_id;
      }
      // The rain total belongs to the station that sent it: never judge another one against it.
      if (this->station_id_ != 0 && this->saved_.station_id == this->station_id_ &&
          this->saved_.rain_ticks != NO_RAIN_REF) {
        this->rain_ref_mm_ = static_cast<float>(this->saved_.rain_ticks) * 0.233f;
        this->has_rain_ref_ = true;
        this->reference_station_ = this->station_id_;
      }
      ESP_LOGI(TAG, "state restored: rain reference %.3f mm (%s), station ID %u", this->rain_ref_mm_,
               this->has_rain_ref_ ? "known" : "none", (unsigned) this->station_id_);
    }
    this->parameter_callback_.call();   // the restored ID, for entities set up before this component
    this->set_interval("watchdog", 20000, [this]() { this->watch_radio_(); });
    // The bit period is no longer assumed: it is MEASURED on each burst (estimate_period_x10), so
    // the decoder is independent of station and board. PERIOD_CANDIDATES is only a fallback if the
    // estimate is refused.
    ESP_LOGI(TAG,
             "registered as PRIMARY dumper (bit period MEASURED on the burst; fallback: %u "
             "values from %d to %d us; both polarities tried on every capture)",
             (unsigned) vevor::PERIOD_CANDIDATE_COUNT,
             (int) vevor::PERIOD_CANDIDATES[vevor::PERIOD_CANDIDATE_COUNT - 1],
             (int) vevor::PERIOD_CANDIDATES[0]);
  }

  void loop() override;

  // Clean shutdown hook: App.safe_reboot() calls it on EVERY component before the chip resets
  // (esphome/core/application.cpp), so every software reboot — watchdog restart, "Restart board"
  // button, OTA — passes here. That is the exact moment to persist the rain reference and the
  // station ID: a hardware reset (power cut, panic) does not call it, and the throttled save in
  // loop() covers that case with at most STATE_SAVE_INTERVAL_MS of staleness.
  void on_safe_shutdown() override;

  void dump_config() override {
    ESP_LOGCONFIG(TAG, "Vevor 7-in-1 frame extractor:");
    ESP_LOGCONFIG(TAG, "  bit period: MEASURED on every burst (fallback: %u values from %d to %d us)",
                  (unsigned) vevor::PERIOD_CANDIDATE_COUNT,
                  (int) vevor::PERIOD_CANDIDATES[vevor::PERIOD_CANDIDATE_COUNT - 1],
                  (int) vevor::PERIOD_CANDIDATES[0]);
    ESP_LOGCONFIG(TAG, "  polarity: both tried on every capture");
    ESP_LOGCONFIG(TAG, "  bounded repairs: 1 header bit, then 1 bit inserted in the payload "
                       "(validated by checksum + counter + plausibility gate)");
    ESP_LOGCONFIG(TAG, "  stitching: only if the capture is a PIECE of a burst "
                       "(< %d pulses)", (int) vevor::MAX_FRAGMENT_TIMINGS);
    ESP_LOGCONFIG(TAG, "  captures received: %u, frames extracted: %u, candidates rejected: %u, "
                       "duplicates ignored: %u, repaired frames: %u (%u refused by the "
                       "continuity guard)",
                  (unsigned) this->captures_, (unsigned) this->frames_,
                  (unsigned) this->rejected_, (unsigned) this->duplicates_,
                  (unsigned) this->repairs_, (unsigned) this->repairs_rejetees_);
  }

  // Deliberately PRIMARY: in `remote_base`, secondary dumpers are called only if NO primary dumper
  // "succeeded" (RemoteReceiverBase::call_dumpers_), so as a secondary our extractor could never
  // run depending on config; as primary it is called on every capture, unconditionally.
  bool is_secondary() override { return false; }
  bool dump(remote_base::RemoteReceiveData src) override;

  // Triggers logging of the pulses of the NEXT capture (its first 64 durations), 24 captures in a
  // row. Essential to analyse the real flow from outside: the API only delivers logs, and captures
  // #1-#3 are already past when the API becomes reachable.
  void request_raw_dump() {
    this->dump_requested_ = true;
    this->dump_restants_ = 24;
  }
  // Re-logs the effective `remote_receiver` configuration (filter, idle, RMT symbols, tolerance),
  // once the API is reachable: we cannot verify from outside what the RMT really holds, since its
  // `dump_config()` runs at boot, BEFORE the API accepts a connection.
  void dump_receiver_config_();

  Trigger<std::vector<uint8_t>> *get_frame_trigger() { return &this->frame_trigger_; }
  // Fires ONCE when no frame was accepted for STALE_AFTER_MS: the moment to withdraw the measurements.
  Trigger<> *get_stale_trigger() { return &this->stale_trigger_; }
  // Seconds since the last ACCEPTED frame, NaN when there was none since boot.
  float get_last_frame_age() const;
  uint32_t get_frames() const { return this->frames_; }
  uint32_t get_captures() const { return this->captures_; }
  uint32_t get_duplicates() const { return this->duplicates_; }
  // Candidates seen in the stream (sync word found) but REFUSED by validation: checksum, counter,
  // header. The real decoding-noise counter — distinct from "no capture", which means nothing
  // reaches the chip.
  uint32_t get_rejected() const { return this->rejected_; }
  // Frames emitted after a bounded REPAIR (see vevor_protocol.h). Separate counter: a repaired
  // frame is not worth a directly decoded one, and this number must be visible.
  uint32_t get_repairs() const { return this->repairs_; }
  uint32_t get_repairs_rejetees() const { return this->repairs_rejetees_; }
  // Frames refused by the RAIN continuity check (physically impossible rise): the counter to watch
  // for recurrence of the reception fault.
  uint32_t get_rain_rejected() const { return this->rain_rejected_; }
  // Re-arms triggered by the FAST criterion (captures too short to hold anything), as opposed to
  // those triggered by a whole silent slot: telling them apart is what makes the fix measurable.
  uint32_t get_rearms_surdite() const { return this->deaf_rearms_; }

  // Conform reception rate, in percent: the share of the station's EMISSIONS actually decoded
  // over the last RATE_WINDOW frames, plus those missed SINCE the last one: otherwise the rate would
  // freeze at its last value during an outage (NaN while there is not enough to measure). It relies on the
  // station's counter: it advances 39 units every 20 s (measured: 1 unit = 0.513 s) and NEVER
  // skips a value — verified on 589 frames, including eight hours of reception outage. It is
  // therefore the counter that says how many emissions were missed, not elapsed time, which
  // assumes a perfect cadence.
  float get_reception_rate() const;
  // The TWO TERMS of that ratio, exposed separately so a dashboard can VERIFY it
  // rather than only display it: `decoded` = frames decoded in the window (the ones that
  // updated the measurements), `emitted` = frames the station produced over the SAME window,
  // according to its own counter. The percentage is only their ratio.
  uint32_t get_window_decoded() const;
  uint32_t get_window_emitted() const;

 protected:
  // Stitches the end of the previous capture to the start of the current one, merging the two
  // same-sign pulses at the seam (a cut in the middle of a pulse gives two half-pulses of the same
  // sign: the "extra = -180 us" the reference firmware logs). Returns the usable length.
  // Raw timings go by pointer + count: since ESPHome 2026.11 RemoteReceiveData::get_raw_data()
  // returns a span (RawTimingsView), not a std::vector reference.
  size_t build_stitched_(const int32_t *timings, size_t count);

  remote_receiver::RemoteReceiverComponent *receiver_{nullptr};
  Trigger<std::vector<uint8_t>> frame_trigger_;
  Trigger<> stale_trigger_;
  // The entities hold measurements younger than STALE_AFTER_MS. Apart from has_last_frame_, which a
  // station change clears while the old station's measurements are still displayed.
  bool measurements_live_{false};
  // No bit-period setting here on purpose: the period is MEASURED on every burst
  // (estimate_period_x10 in vevor_protocol.h), so a configured constant would be a knob nothing
  // reads — and the value actually used is already logged for every frame.
  uint32_t frames_{0};
  // Sliding window of the reception rate: the station's counter and the arrival time of every
  // decoded frame. 30 frames = 10 minutes: enough to smooth, short enough to react.
  static constexpr size_t RATE_WINDOW = 30;
  uint8_t window_counters_[RATE_WINDOW]{};
  uint32_t window_times_[RATE_WINDOW]{};
  size_t window_count_{0};
  size_t window_head_{0};
  void update_rate_window_(uint8_t counter);
  // One single place computes the ratio; the three public accessors lean on it.
  void compute_rate_window_(uint32_t &decoded, uint32_t &emitted) const;
  uint32_t captures_{0};
  uint32_t rejected_{0};
  uint32_t duplicates_{0};
  // Frames emitted after a bounded repair, and those the continuity guard refused (see dump()).
  // Deliberately separate: numbers of different quality.
  uint32_t repairs_{0};
  uint32_t repairs_rejetees_{0};
  // Frames whose rain was refused (see rain_gate). Separate counter: a reception fault, not a
  // protocol rejection.
  uint32_t rain_rejected_{0};
  // Frames refused because the temperature jumped further than the air can (see temp_gate).
  uint32_t temp_rejected_{0};
  // Refusals in a row of each gate: the way out when the reference itself is wrong.
  vevor::RefusalStreak rain_streak_{};
  vevor::RefusalStreak temp_streak_{};
  // Repaired frames waiting for a reference (see repair_gate).
  vevor::RepairStreak repair_streak_{};
  // --- Silent captures: the FAST symptom of a chip that stopped delivering --------------------
  // Measured on this hardware: a burst is 176-184 pulses, a FRAGMENT (the C3's RMT cuts a burst in
  // two) is ~70-96, and a DEAF chip delivers 2-7. The threshold therefore separates a fragment
  // (perfectly normal) from silence (nothing decodable is arriving). Counted in dump(), acted on by
  // watch_radio_(), which re-arms the radio AT ONCE instead of waiting for a whole 20 s slot
  // (two emissions at the station's real rate of one frame every 20 s).
  uint32_t silent_captures_{0};
  uint32_t pulse_threshold_{40};
  uint32_t deaf_rearms_{0};
  // A re-arm is a coin flip on the chip's ANALOG state (VCO/PLL calibration): measured 05/10/2026,
  // five presses gave three cures, one two-minute deafness and one persistent degradation — with
  // every register read back conforming. So every re-arm is VERIFIED: `rearm_attempts_` counts
  // the outstanding attempt (0 = none), and it is cleared only by a capture carrying a full burst.
  // Bounded at three tries, then the slow criterion and the restart take over.
  uint8_t rearm_attempts_{0};
  uint32_t slots_since_rearm_{0};
  // Tracking for the heartbeat (see loop()).
  uint32_t last_report_ms_{0};
  uint32_t reported_captures_{0};
  size_t last_pulse_count_{0};
  // Longest capture of the CURRENT watchdog slot, cleared by watch_radio_() at every slot: no capture
  // at all leaves it at 0, i.e. deaf.
  size_t slot_best_pulses_{0};
  size_t longest_capture_{0};
  // Deduplication of double deliveries (see DUP_WINDOW_MS): last frame of our station, refused or not.
  uint8_t last_received_[vevor::FRAME_BYTES]{};
  uint32_t last_received_ms_{0};
  bool has_last_received_{false};
  // Last ACCEPTED frame, as handed to the YAML: the reference of the continuity guards.
  uint8_t last_frame_[vevor::FRAME_BYTES]{};
  uint32_t last_frame_ms_{0};
  bool has_last_frame_{false};

  // --- State that must survive a reboot (NVS, see pref_state_ in setup()) ---------------------
  // Written on clean shutdown and throttled otherwise: one write per reboot (58 measured in 10
  // days) or one per 5 min while raining — a few dozen page erases a year against a flash rated
  // for 100 000. Without it, the first frame after a reboot had no rain reference at all: on
  // 16/12/2026 a bit-15 flip (7 903 mm) passed the gate and stuck for 30 min.
  // Do not change the layout: an entry of another size is not loaded, and the learned ID is lost.
  struct SavedState {
    uint16_t rain_ticks;  // rain reference in gauge ticks (0.233 mm each), or NO_RAIN_REF
    uint16_t station_id;
  };
  static constexpr uint16_t NO_RAIN_REF = 0xFFFF;  // the station saturates at 0xFEFE
  static constexpr uint32_t STATE_SAVE_INTERVAL_MS = 300000;
  SavedState saved_{};
  bool state_restored_{false};   // true when setup() actually loaded the NVS entry
  ESPPreferenceObject pref_state_{};
  // The RAM state differs from the saved one: loop() writes it as soon as the throttle allows, so the
  // last change of a shower is not lost for want of a later one.
  bool state_dirty_{false};
  uint32_t last_state_save_ms_{0};
  uint32_t nvs_saves_{0};
  float rain_ref_mm_{0.0f};
  uint32_t rain_ref_ms_{0};  // when it was last confirmed; 0 = boot, for a value restored from NVS
  bool has_rain_ref_{false};
  // Station that sent last_frame_ / rain_ref_mm_: they mean nothing for another one.
  uint16_t reference_station_{0};
  void save_state_(bool force);
  // True = log the pulses of the next capture (see request_raw_dump()).
  bool dump_requested_{false};
  // Number of captures left to log after the "Dump pulses" button.
  uint16_t dump_restants_{0};
  // True = the receiver configuration has already been re-logged (see dump_receiver_config_).
  bool receiver_dumped_{false};
  uint32_t heartbeats_{0};

  // --- Reception watchdog (policy in code, never in the YAML; the design notes) ---
  // One single copy of this logic: if you change it here, that is the change.
  cc1101::CC1101Component *radio_{nullptr};
  // Silent slots before a re-arm, and total silence before a restart: the only two settings
  // exposed (`number` entities, number/ sub-platform).
  uint32_t rearm_after_slots_{3};
  // Backup restart for a receiver that keeps HEARING without decoding. Deliberately far from the
  // 180 s of the deaf path: a masking burst lasts seconds to minutes, a broken chip lasts for ever.
  // Compile-time on purpose — a safety net, not a tuning knob.
  static constexpr uint32_t MASKED_BACKUP_RESTART_S = 1800;
  uint32_t max_restart_delay_s_{180};
  // Silent / deaf / masked slot streaks. Masked (hears, but the band covers the station) is endured,
  // not rebooted — see restart_justified() and WatchSlots in vevor_protocol.h.
  vevor::WatchSlots slots_{};
  uint32_t masked_restarts_{0};
  uint32_t watchdog_frames_{0};
  uint32_t rearms_{0};
  uint32_t watchdog_reboots_{0};
  ESPPreferenceObject pref_reboots_{};
  void watch_radio_();

  // --- Station identity filter -----------------------------------------------------------------
  // 0 = learn: the first ID CONFIRMED by several frames (see StationVotes) is adopted and saved, and
  // nothing is published until then; any OTHER ID is dropped (a neighbour's station on the same
  // protocol). decoded_ and frames_ keep the two cases apart: a dropped frame
  // still proves the RECEPTION works, so the watchdog must not fight it. Settable from Home
  // Assistant (number entity) and re-learnable (button) without reflashing — the station's ID
  // changes at every battery change.
  uint16_t station_id_{0};
  uint32_t decoded_{0};          // valid frames DECODED, before the filter: the watchdog criterion
  uint32_t foreign_id_{0};     // valid frames dropped because they are not the adopted station
  bool foreign_id_warned_{false};
  vevor::StationVotes votes_{};
  uint16_t other_station_id_{0};
  CallbackManager<void()> parameter_callback_{};
  // The ONLY way to change the ID after setup(): learning, number entity and button all end here.
  void change_station_(uint16_t id);
  // Last capture received: stored ONLY if it was a fragment (see dump()), so we only stitch a
  // fragment to a fragment.
  std::vector<int32_t> prev_fragment_;
  std::vector<int32_t> stitched_;
  // Working buffer for durations -> bits conversion (reused on every capture).
  std::vector<uint8_t> bits_;
};

}  // namespace vevor_7in1
}  // namespace esphome
