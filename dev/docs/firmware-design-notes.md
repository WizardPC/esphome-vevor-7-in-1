# Firmware design notes — why the YAML says what it says

The production configuration lives in `esphome/vevor-7in1.yaml` and is deliberately kept short: it
carries one-line comments and pointers, this document carries the reasoning and the measurements
behind them. Every value below was measured on this board, not copied from an example.

## 1. Wiring

| ESP32-C3 | CC1101 module |
|---|---|
| 3V3 | VCC (the module is a 3.3 V part — 3.6 V absolute maximum) |
| GND | GND (common ground with the ESP32) |
| GPIO6 | MOSI |
| GPIO4 | SCLK |
| GPIO5 | MISO |
| GPIO7 | CSN — plus a **10 kΩ pull-up to 3V3, soldered at the pin** |
| GPIO3 | GDO0 (single data wire); GDO2 not connected |

Decoupling: a **10 µF between the module's GND and VCC**, soldered on the pins. No transistor is
fitted to power-cycle the module — the idea was weighed and dropped.

## 2. Radio parameters

868.35 MHz, 2-FSK, 11 111 baud, 70 kHz deviation, **162 kHz filter bandwidth**.

These are the values of the reference build that decodes this station on this board (frequency read
back from its driver at boot: 868 349 824 Hz). A compiled test at 868.30 MHz produced **zero frames**
while the write check confirmed FREQ2/1/0 were correctly applied — so the station is not at 868.30.
Deviation and bandwidth are not suspects: the reference decodes with exactly these values, and a
100 kHz filter was measured to lose one of the two tones (see "Configuration traps").

## 3. Framework

`esp-idf`. The reference build uses it, and ESPHome has made it the default for ESP32 since 2026.1.
An earlier attempt to stay on `arduino` came only from a Python environment problem (`ensurepip`
missing on Debian's Python), solved by building from the standalone CPython in `.venv`.

## 4. One SPI device per bus — a hard rule

The CC1101 must be the **only** device on its SPI bus. Measured on 01/10: our own register-reading
diagnostic component (`cs_pin` on a free GPIO10, nothing wired to it) made the chip mute — 0 RMT
captures and 0 frames on windows where the reference firmware decoded 6 frames/60 s; the same YAML
without that component decoded 5 frames/60 s, then 60 frames in 10 minutes. The symptom says nothing
about the chip: the bus is the problem.

Consequence for the current file: `allow_other_uses` is gone everywhere, and the pulse-receiving
component `vevor_7in1` has **no SPI access at all**. To instrument the radio, read the counters it
publishes and use the dump button — never a second SPI device.

## 5. The local `cc1101` driver copy

`external_components` loads a local copy of ESPHome's `cc1101` component
(`esphome/components/cc1101/`, see its `README-LOCAL.md`). What it adds:

* **identity re-reads** — up to 60 non-blocking attempts, one every 250 ms (~15 s), from `loop()`
  instead of one attempt in `setup()`. Blocking re-reads in `setup()` were measured to provoke
  `*** CRASH DETECTED ON PREVIOUS BOOT *** Reason: Task wdt`, after which the ESP32 silently keeps
  running the **previous** image;
* **verified writes** — each configuration register is read back and rewritten until it takes
  (4 attempts). Registers whose read-back *cannot* match are written once and left alone:
  `TEST0/1/2`, and the synthesiser calibration registers `FSCAL3/2/1/0` (0x23-0x26), which the
  **chip itself** rewrites during its VCO calibration. Missing that distinction produced 21 of the
  30 write alarms of one day — a false positive that also rewrote FSCAL2 four times per configure;
* **VCO calibration diagnostics** — logs `FSCAL1` (0x3F means "not locked"; TI errata SWRZ020E says
  the PLL lock detector itself is not fully reliable) together with `MARCSTATE`;
* **SPI at 1 MHz**. Measured: at **200 kHz** the same driver makes the demodulator output a continuum
  of noise (437-510 pulses per capture, durations spread from 45 to 520 µs, zero frames); at 1 MHz it
  decodes every burst (166-182 pulses, a clean 2:1 rhythm).

**The `loop()` method is interrupt-driven.** It calls `disable_loop()` on entry, and only the GDO0
edge interrupt (`gpio_intr` → `enable_loop_soon_any_context`) wakes it again. A branch that returned
from `setup()` before attaching that interrupt therefore left the board configured, with a healthy
radio flag, writes verified — and permanently deaf, its FIFO filling with nobody reading it. That was
a real defect of this copy (fixed 03/10, and `reset()` re-attaches the interrupt too).

## 6. The chip's state across an ESP32 restart

The CC1101 is a separate chip: it stays powered and **keeps its registers** while the ESP32 restarts.
During that restart its bus lines (CSN, SCLK, MOSI) are floating, and a glitch on CSN is read by the
chip as the beginning of an SPI transaction, which can corrupt its registers. Two mitigations, one
hardware and one firmware, address the same window:

* the **10 kΩ pull-up on CSN** keeps the chip deselected while nobody drives the line. On ESP32-C3
  the GPIOs are high-impedance at reset (Espressif datasheet Table 2-1: input enable, no pull-up), so
  the YAML's `mode: {output: true, pullup: true}` only takes effect after `setup()` — it is kept for
  completeness, it is not what protects the boot window;
* **`on_shutdown` (priority 600) and `ota: on_begin` send `cc1101.set_idle`**, so the chip is parked
  in a known state before any restart. Both blocks come from the reference build, where they "ensure a
  correct start after an OTA"; they had been disabled here for a test and were restored on 03/10.
  `ota: on_error` and `on_abort` send `cc1101.begin_rx`: a failed update does not restart the board,
  and the radio would otherwise stay in IDLE.

## 7. The asynchronous reception path

There is deliberately **no `gdo0_pin` in the `cc1101` block**: declaring it makes the component
schedule a deferred `pin_mode(FLAG_INPUT)` that runs after `remote_receiver` has configured its RMT
channel, and the RMT then captures nothing (probe seeing the pin toggle, `captures=0`).

There is deliberately **no `packet_mode`** either: the component then leaves the chip in asynchronous
serial mode (`PKT_FORMAT = 3`) and puts the demodulated signal on GDO0. That path is the one that
works on this build; the packet mode has never produced a single coherent frame here.

`remote_receiver` settings, taken from the reference build's boot log and verified on captures:

* `filter: 45us` — about half a bit period. Filtering too little is worse than nothing: at `10us` the
  26-50 µs glitches each add a spurious edge, shifting every following bit, and no frame ever decodes
  while captures look full;
* `idle: 1100us` — one burst becomes one capture (~170 pulses);
* `receive_symbols: 512` — a software buffer, independent of the C3's 96-symbol hardware block;
* `tolerance: 25%`.

## 8. The watchdog

The station transmits a burst every 20 s, day and night (confirmed by the owner). A silence of several
minutes therefore always means the receiver is at fault, which allows the watchdog to act
unconditionally.

**The policy lives in the component** (`vevor_7in1.cpp`, `watch_radio_()`), with its two settings
exposed as Home Assistant `number` entities declared by the component itself. The YAML declares those
entities and nothing else — see §10.

* each 20 s slot is judged on the **longest capture received during that slot**: at or above
  `pulse_threshold` it is *masked* (hears, cannot decode), below it — **or with no capture at all** —
  it is *deaf*. Only consecutive deaf slots lead to a re-arm or to the 180 s restart; 30 min without a
  frame, whatever the mix, trigger the backup restart. Judging on the last capture ever received made
  a totally silent chip look healthy, hence 30 min of outage instead of 3 (simulated, 19/12/2026);
* the criterion is **decoded frames** (before the station filter), never captures: in the deaf state
  a few parasitic captures still arrive (3 to 5 per window) and would keep a capture-based counter alive. Measured on a 9-minute
  window: 7 "radio EN ECHEC" lines and **zero reboots** with a capture-based criterion;
* **re-arms are spaced**, never one per 20 s slot. Measured on 05/10/2026: the old single-slot trigger
  reset the chip every ~20 s, because the station's period and the slot period are identical — one
  jittered emission was enough. And each re-arm is a lottery on a marginal SPI link: **2 register writes
  failed in a 4-minute run** (measured), and a lost write leaves the chip misconfigured (`registre 0x1D
  NON PRIS`, wanted 0xB1) — the watchdog then *maintains* the fault instead of curing it;
* defaults: a re-arm after **3 deaf slots (60 s)**, then one every 3 slots, and a **reboot at 180 s**
  (the only remedy measured so far). Both are runtime-tunable entities:
  `Watchdog silent slots before re-arm` and `Watchdog max silence before restart`;
* the reboot rate is bounded (past ten consecutive reboots, one slot in 45) and the counter is
  persisted, so a genuinely dead board cannot loop forever;
* the re-arm is **one single `cc1101.reset`**. Never a chain of `cc1101.set_*`: inside the component
  each setter does `if (initialized_) { enter_idle_(); …; enter_rx_(); }`, so a chain of seven means
  seven full reconfiguration cycles — the chip spends its time in IDLE and recalibrating instead of
  listening. Measured: a watchdog replaying that chain every 20 s made the board durably deaf, and it
  stayed invisible because it only fires when no frame is arriving.

## 9. Logging

Every periodic diagnostic is at **DEBUG**, and `logger: level` is **INFO** in production: a normal
build stays quiet, and a debugging session raises the level (or adds `logs: {v7in1: DEBUG}`) to see the
health line, the re-arm attempts and the raw frames.

One line stays at INFO: `V7IN1 OK {...}` on each frame. It is the product of this board, and the host
tools (`dev/tools/capture_logs.py`, `dev/tools/eval_frames.py`, the A/B harness) parse it.

## 10. What is kept in the YAML, and why

**Rule: the YAML carries no business logic — only logs and declarations.** The owner's words:
"The YAML must NEVER contain business logic, only logs." Anything that *decides* lives
in the component (`esphome/components/vevor_7in1/`), and every runtime setting is an entity the
component itself owns (`number/`, `button/`).

* `button: Dump pulses` / `button: Re-apply radio config` — now `platform: vevor_7in1`, declared by
  the component: the YAML only names them. The re-apply button and the watchdog literally share the
  same method (`reapply_radio()`), so they can no longer drift apart;
* `button: Restart board` — a reboot is the only remedy measured against a mute chip, and
  without this button it takes a reflash, i.e. a new state lottery. Declarative platform, no logic;
* `number: Watchdog silent slots before re-arm`, `number: Watchdog max silence before
  restart` — the watchdog's two settings, exposed by the component (defaults: 3 slots, 180 s).
  The policy itself is `watch_radio_()`, see §8;
* `number: CC1101 frequency` — lets a frequency sweep be driven over the API in 25 s steps instead of
  a compile-and-flash per point. `restore_value: false` on purpose: a restored value used to override
  the compiled frequency at boot and made two frequency tests ambiguous;
* the diagnostic sensors (`Valid frames`, `Rejected frames`, `RMT captures`, `Duplicates ignored`,
  `Station ID`, `TX counter`, `Last raw frame`, `Last verdict`) and the 10 s publishing interval are
  **the last piece of logic still in the YAML** (flagged TODO in the file): moving it means handing
  the component the sensor ids;
* the `wifi:` block states the two hardware facts the owner requires in every delivered YAML. The
  transmission power is fixed at its lowest value (`output_power: 8.5dB` — 8.5 dB is the low bound,
  range 8.5-20.5): on boards whose Wi-Fi antenna is a ceramic chip antenna, the default power couples
  into the CC1101 sitting next to it and the receiver goes deaf; raise it only if the access point
  refuses that level. A **fallback access point** (`ap:` + `captive_portal:`) is kept so a Wi-Fi typo
  costs a rejoin on the board's own SSID instead of a USB re-flash; `use_address` stays commented out,
  to be enabled only where mDNS does not cross the network.

## Configuration traps — measured, kept here so the YAML stays readable

* **RX filter 162 kHz, not 100.** At 100 kHz (±50 kHz) one of the two FSK tones falls out of band:
  the deviation is ±70 kHz and a quartz drifts by tens of kHz over a few degrees. The demodulator
  then returns fragments (47-74 pulses instead of ~176) and the captures hold only noise.
  Sweep, 150 s per value, six filters on the same air: 58 → 1 frame, 81 → 0, 100 → 0,
  **162 → 5** (exactly the station's 20 s cadence), 203 → 0, 232 → 3. Confirmed live at 100 s per
  value: 100 → 3 frames/14 rejects, 135 → 5/0, 162 → 5/1.
* **`idle: 1100us` — do not raise it.** 1100 is the only value proven in service: a whole day,
  507 frames decoded, ~30 of them stitched back from two fragments by the component. 8000us was a
  regression — the interferer's 77 ms bursts then arrive as ONE capture, which overflows the C3's
  RMT buffer (512 symbols) and KILLS the receiver: 8 h without a single frame, counters frozen,
  cured only by a restart (last frame 21:37, the 8000us build flashed 22:17, nothing since).
  2000us froze it again within minutes: the interferer's burst has no internal gap above that.
* **A 523-543-pulse capture carries NO frame — measured, and no decoder can change that.** Replayed
  off-board over 2445 real captures recorded off-board on 05/10 (dump kept in the project archive,
  outside the repository): the 1854 captures of 400-599 pulses hold **zero** frames, by OUR rule and
  by the external project's rule ported faithfully (both sync words are 16 bits, both scan every
  offset in both polarities). The sync word `CA 54` is simply ABSENT — the burst is the interferer's,
  and it MASKS the station instead of merging with it. A synthetic capture that does contain a frame
  beside an intruder burst is decoded by both decoders (ours through the 90 µs fallback, the measured
  period having drifted to 75.5 µs). "Several bursts in one capture" is therefore not a decoding gap:
  there is nothing to find inside them.
* **The watchdog misread that state, and that is what rebooted the board (fixed, see §8).**
  `silent_s` counted time without a DECODED frame, so a chip hearing plenty — captures well above
  `pulse_threshold`, no sync — looked exactly like a deaf chip, and after 180 s it restarted. Measured 08/10: a 182 s window in
  which `RMT captures` kept stepping every 20 s while `Valid frames` stood still, then the restart.
  "Healthy but undecodable" is now a state of its own, distinct from silence; the sparse backup
  restart covers the 05/10 measurement, where saturated captures were ALSO a chip state that a
  restart cured.
* **Live radio settings write their initial value at boot.** The `RX filter bandwidth` entity
  overrode the compiled `bw_khz` when its `initial_value` was stale — caught before a flash on
  05/10/2026 (a board stuck at 100 kHz while the YAML said 162). The four `initial_value` now read the
  substitutions (`${bw_khz}`…), so the two cannot diverge: never put a literal back there.
* **Station ID pinning.** 0 learns the first station CONFIRMED; any other value pins it and drops
  every other ID, which is how a neighbour's station on the same protocol stays out. The filter runs
  BEFORE the rain and temperature gates, so a neighbour never becomes their reference. The ID
  changes with the batteries, hence the `Other station ID` sensor plus the re-learn button.
  Re-learning is manual on purpose: adopting another ID when ours goes quiet would hand the entities
  to a neighbour the day our batteries die. Confirmed = three direct frames or six repaired ones
  (`StationVotes`); nothing is published before that, so a neighbour heard once leaves no trace in
  Home Assistant. It does not say WHICH station is ours: with two in range, the first confirmed
  wins. Adopting a different ID also drops the rain, temperature and counter references, which
  belong to the previous station.
* **Watchdog defaults.** 3 silent slots (60 s) before a re-arm, 180 s of silence before a restart
  (`rearm_after_slots_`, `max_restart_delay_s_` in vevor_7in1.h). The FAST
  criterion (`pulse_threshold`: re-arm on a capture too short to hold a burst) is measured but NOT
  shipped — the paired on-board test showed a periodic re-arm does not end the deaf episodes.
* **Frequency compensation limit is BW/2** in this repo's copy of the driver
  (`esphome/components/cc1101/cc1101.cpp`): the driver exposes no action for it, so it is not
  swappable at runtime. Campaign log, 05/10/2026 (project archive).
* **The rain reference now survives a reboot (NVS) — added 18/12/2026.** Before, `has_last_frame_`
  was RAM-only: after a watchdog restart the first frame had no reference at all (`rain_plausible()`
  returns true when `known` is false), and on 16/12/2026 a bit-15 flip (7 903 mm instead of 268 mm,
  checksum consistent) was accepted and became the reference for 30 min — every real frame then
  looked like a non-zero decrease and was refused until the MASKED backup restart. Now a small NVS
  entry `{rain_ticks, station_id}` is written in `on_safe_shutdown()` (called by
  `App.safe_reboot()`: every software reboot passes there — watchdog, Restart board, OTA), from
  `loop()` at most once per 5 min when the rain moved (so the end of a shower is written too), and
  immediately, flash sync included, when the station ID changes. It is loaded in `setup()`. A stale
  NVS reference cannot mute the rain: see the next point. Cost: one write per reboot (58 measured in 10 days) or
  at most 288/day while raining — ~126 entries per flash page, 100 000 rated erase cycles.
* **Rain and temperature gates — reworked 19/12/2026.** Both share `RefusalStreak`: the third refused
  value in a row that AGREES with the one before it is adopted. Agrees, not equals: asking for
  equality refused every frame after an outage for as long as it kept raining (simulated: 0 frame
  accepted in 500). One emission counts once, so the deduplication runs before the gates and covers
  refused frames too. The allowed rise grows with the time since the last accepted rain, capped at
  25 mm so that a flipped bit 7 (+29.8 mm) never fits. A refused rain no longer drops a direct frame:
  it goes on with the last good total, written by the component (`set_rain`) so that older YAML files
  are protected as well. A repaired frame is still dropped whole, because the rain is what betrays a
  misplaced repair (zero-wind-fabrication.md). Known limit: the temperature has no reference after a
  reboot, so the first frame is taken as it comes.
* **A reception loss must show — added 20/12/2026.** The entities used to keep their last value for
  ever and the rate, computed between received frames only, stayed at 100 % (simulated: 8 h of
  outage). Now `on_stale` fires once after 5 min without an accepted frame (`STALE_AFTER_MS`, beyond
  the 180 s deaf restart and the 182 s busy band measured on 08/10) and the YAML publishes NaN, which
  Home Assistant shows as `unknown`: only a lost connection makes an ESPHome entity `unavailable`. The
  rate also counts the emissions missed since the last frame. The criterion is the ACCEPTED frame,
  not the decoded one: a wrong station ID freezes the measurements just as a deaf chip does. The TX
  counter is left alone, the dashboard card dates the last frame from it.
* **Repaired frames — reworked 20/12/2026.** The repairs run only once NO period decodes directly:
  before, a repair at the first period tried won over an exact frame at the next one (240 000
  noisy synthetic bursts: 6 555 moved from repaired to direct; of those, 366 went from false to exact
  and 8 from exact to false). A repaired frame is then compared with the last accepted one on every
  measurement except the wind direction, which really swings, and rain, which has its gate
  (`continuity_ok`: limits about twice the largest step of a clean hour). Without an accepted frame in
  the last 10 min (boot, long outage), the third consistent repaired frame in a row is accepted
  (`RepairStreak`), so a link yielding only repaired frames still publishes. While the reference is
  recent there is no such way out, on purpose: the false 46.0 / 102.4 km/h repeated for up to 41 min.
* **ESPHome >= 2026.11: the dumper table is sized at code generation.** `register_dumper()` is no
  longer a template accepting any type; `remote_base.add_dumper(receiver, dumper)` in `__init__.py`
  reserves the slot and `set_dumpers()` installs the table, so `setup()` only keeps
  `register_dumper(this)` under `#ifndef REMOTE_BASE_DUMPER_COUNT` (older ESPHome) — calling it on
  the new API would register the component twice. `RemoteReceiveData::get_raw_data()` also returns a
  span now, not a `std::vector` reference (`build_stitched_()` takes pointer + count). Without these
  changes compilation fails exactly as in GitHub issue #1 (`No dumper slot: register it from
  to_code()`).
