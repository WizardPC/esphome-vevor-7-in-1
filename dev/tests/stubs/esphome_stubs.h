// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The few ESPHome types vevor_7in1.cpp needs, faked so that the REAL component runs on a PC
// (test_component.cpp). The files under esphome/ only forward here, under ESPHome's own paths.
//
// The clock is `stub::now_ms`, moved by the test. Preferences have the two levels of ESPHome: save()
// stays in RAM, sync() reaches the flash, and a power cut loses the difference.

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace stub {
using Blob = std::vector<uint8_t>;
inline uint32_t now_ms = 1000;
inline int warnings = 0;
inline int reboots = 0;
inline std::map<uint32_t, Blob> ram, flash;
inline bool save_fails = false;
inline int saves = 0;
}  // namespace stub

// The arguments are still compiled against the format, so a wrong log line stays a warning.
#define STUB_LOG(tag, ...) \
  do { \
    (void) (tag); \
    if (false) \
      printf(__VA_ARGS__); \
  } while (0)
#define ESP_LOGE STUB_LOG
#define ESP_LOGI STUB_LOG
#define ESP_LOGD STUB_LOG
#define ESP_LOGCONFIG STUB_LOG
#define ESP_LOGW(tag, ...) \
  do { \
    stub::warnings++; \
    STUB_LOG(tag, __VA_ARGS__); \
  } while (0)

namespace esphome {

inline uint32_t millis() { return stub::now_ms; }

class Component {
 public:
  virtual ~Component() = default;
  virtual void setup() {}
  virtual void loop() {}
  virtual void dump_config() {}
  virtual void on_safe_shutdown() {}
  void mark_failed() { this->failed_ = true; }
  bool is_failed() const { return this->failed_; }
  void set_interval(const char *, uint32_t period_ms, std::function<void()> f) {
    this->stub_period_ms = period_ms;
    this->stub_interval = std::move(f);
  }
  uint32_t stub_period_ms{0};
  std::function<void()> stub_interval;

 protected:
  bool failed_{false};
};

template<typename T> class Parented {
 public:
  void set_parent(T *parent) { this->parent_ = parent; }

 protected:
  T *parent_{nullptr};
};

template<typename... Ts> class Trigger {
 public:
  void trigger(const Ts &...x) {
    if (this->stub_action)
      this->stub_action(x...);
  }
  std::function<void(Ts...)> stub_action;
};

template<typename T> class CallbackManager;
template<typename... Ts> class CallbackManager<void(Ts...)> {
 public:
  template<typename F> void add(F &&f) { this->callbacks_.push_back(std::forward<F>(f)); }
  void call(Ts... x) {
    for (auto &f : this->callbacks_)
      f(x...);
  }

 protected:
  std::vector<std::function<void(Ts...)>> callbacks_;
};

struct ESPPreferenceObject {
  uint32_t key{0};
  template<typename T> bool save(const T *value) {
    if (stub::save_fails)
      return false;
    const auto *bytes = reinterpret_cast<const uint8_t *>(value);
    stub::ram[this->key] = stub::Blob(bytes, bytes + sizeof(T));
    stub::saves++;
    return true;
  }
  template<typename T> bool load(T *value) {
    const auto &from = stub::ram.count(this->key) != 0 ? stub::ram : stub::flash;
    const auto it = from.find(this->key);
    if (it == from.end() || it->second.size() != sizeof(T))
      return false;
    memcpy(value, it->second.data(), sizeof(T));
    return true;
  }
};

struct ESPPreferences {
  template<typename T> ESPPreferenceObject make_preference(uint32_t key, bool) { return {key}; }
  bool sync() {
    for (const auto &entry : stub::ram)
      stub::flash[entry.first] = entry.second;
    stub::ram.clear();
    return true;
  }
};
inline ESPPreferences stub_preferences;
inline ESPPreferences *global_preferences = &stub_preferences;

struct Application {
  void safe_reboot() { stub::reboots++; }
};
inline Application App;

namespace cc1101 {
class CC1101Component : public Component {
 public:
  void reset() { this->stub_resets++; }
  int stub_resets{0};
};
}  // namespace cc1101

namespace remote_base {
class RemoteReceiveData {
 public:
  explicit RemoteReceiveData(const std::vector<int32_t> &data) : data_(data) {}
  const std::vector<int32_t> &get_raw_data() const { return this->data_; }

 protected:
  const std::vector<int32_t> &data_;
};
class RemoteReceiverDumperBase {
 public:
  virtual ~RemoteReceiverDumperBase() = default;
  virtual bool dump(RemoteReceiveData src) = 0;
  virtual bool is_secondary() { return false; }
};
}  // namespace remote_base

namespace remote_receiver {
class RemoteReceiverComponent : public Component {
 public:
  void register_dumper(remote_base::RemoteReceiverDumperBase *) {}
};
}  // namespace remote_receiver

namespace number {
class Number {
 public:
  virtual ~Number() = default;
  void publish_state(float value) {
    this->state = value;
    this->has_state_ = true;
  }
  bool has_state() const { return this->has_state_; }
  void stub_type(float value) { this->control(value); }  // a value typed in Home Assistant
  float state{0.0f};

 protected:
  virtual void control(float value) = 0;
  bool has_state_{false};
};
}  // namespace number

}  // namespace esphome
