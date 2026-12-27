#pragma once

#include "esphome/components/fan/fan.h"
#include "esphome/components/miot/miot.h"
#include "esphome/core/component.h"
#include "esphome/core/log.h"
#include <cstring>

namespace esphome::mb3_fan {

// Only the ESPHome gateway changes. The appliance's MCU owns the motor, mode,
// safety interlocks and last settings. A report must never trigger a write.
class MB3Fan final : public Component, public fan::Fan {
 public:
  explicit MB3Fan(miot::Miot *bus) : bus_(bus) {
    // ESPHome injects 100% into a plain ON call if both speed and preset
    // are empty. Keep a nonzero speed even while off, like ESPHome SpeedFan.
    this->speed = 1;
  }

  fan::FanTraits get_traits() override {
    fan::FanTraits traits(false, true, false, 100);
    this->wire_preset_modes_(traits);
    return traits;
  }

  static int rpm_for(int pct) {
    if (pct <= 0) return 0;
    if (pct >= 100) return 2150;
    // Nearest 10 RPM to a linear interpolation from 390 to 2150.
    return 390 + 10 * (((pct - 1) * 176 + 49) / 99);
  }

  static int percent_for(int rpm) {
    if (rpm <= 0) return 0;
    if (rpm <= 390) return 1;
    if (rpm >= 2150) return 100;
    return 1 + ((rpm - 390) * 99 + 880) / 1760;
  }

  void setup() override {
    using miot::MiotValue;
    // Each property can have just one listener. The existing Motor Speed
    // sensor retains 10/8. The fan reads the saved request and applied target.
    bus_->register_listener(2, 2, true, miot::mvtString, [this](const MiotValue &v) {
      if (v.as_string == "true" || v.as_string == "1")
        this->update_setting_(power_, 1);
      else if (v.as_string == "false" || v.as_string == "0") {
        if (power_ == 1) this->cancel_drag_();
        this->update_setting_(power_, 0);
      }
    });
    bus_->register_listener(2, 5, true, miot::mvtString, [this](const MiotValue &v) {
      if (v.as_string.size() != 1 || v.as_string[0] < '0' || v.as_string[0] > '3') return;
      const int mode = v.as_string[0] - '0';
      if (mode_ >= 0 && mode != mode_ && mode != 2) this->cancel_drag_();
      this->update_setting_(mode_, mode);
    });
    bus_->register_listener(2, 4, true, miot::mvtUInt, [this](const MiotValue &v) {
      if (v.as_uint < 1 || v.as_uint > 3) return;
      const int level = static_cast<int>(v.as_uint);
      if (mode_ == 3 && level_ >= 1 && level != level_) this->cancel_drag_();
      this->update_setting_(level_, level);
    });
    bus_->register_listener(10, 7, true, miot::mvtUInt, [this](const MiotValue &v) {
      if (v.as_uint < 300 || v.as_uint > 2300) return;
      favorite_ = static_cast<int>(v.as_uint);
      ++favorite_reports_;
      if (queried_after_write_) writes_pending_ = false;
      this->publish_soon_();
    });
    bus_->register_listener(10, 9, true, miot::mvtUInt, [this](const MiotValue &v) {
      if (v.as_uint > 3000) return;
      target_ = static_cast<int>(v.as_uint);
      if (check_target_ && power_ == 1 && mode_ == 2 && favorite_ > 0) {
        // The motor clock can round the requested speed down a few RPM.
        if (target_ + 10 < favorite_ || target_ > favorite_ + 10) {
          ESP_LOGW(TAG, "Saved %d RPM but MCU target is %d RPM. Check Motor Speed and Device Fault.",
                   favorite_, target_);
        } else {
          ESP_LOGD(TAG, "Settled check: saved %d RPM, MCU target %d RPM", favorite_, target_);
        }
      }
      check_target_ = false;
      this->publish_soon_();
    });
    // Some stock snapshots include these two redundant fields. 10/10 can
    // even be 15 for a custom RPM. Never map it back to a numbered speed.
    for (auto item : {std::pair<int, int>{10, 10}, {15, 10}})
      bus_->register_listener(item.first, item.second, false, miot::mvtUInt, [](const MiotValue &) {});

    this->set_timeout("first", 1200, [this] { this->query_(); });
    this->set_interval("sync", 10000, [this] {
      // Stop extra requests on a silent bus. MIoT's normal poll allows recovery.
      if (heard_) this->query_();
    });
  }

  void dump_config() override {
    LOG_FAN("", "Mi Air Purifier 3H", this);
    ESP_LOGCONFIG(TAG, "Manual speed: 1-100%%, 390-2150 RPM via 10/7");
  }

 protected:
  static constexpr const char *TAG = "mb3_fan";
  miot::Miot *bus_;
  int power_{-1}, mode_{-1}, level_{-1};
  int favorite_{0}, target_{0};
  unsigned favorite_reports_{0};
  bool heard_{false};
  bool first_report_{true};
  bool check_target_{false};
  bool writes_pending_{false}, queried_after_write_{false};

  void cancel_drag_() {
    this->cancel_timeout("slider");
    this->cancel_timeout("verify");
  }

  void mark_write_() {
    writes_pending_ = true;
    queried_after_write_ = false;
  }

  void query_() {
    heard_ = false;
    queried_after_write_ = writes_pending_;
    bus_->queue_command("get_properties 2 2 2 5 2 4 10 7 10 9");
  }

  void update_setting_(int &field, int value) {
    heard_ = true;
    if (field == value) return;
    field = value;
    target_ = 0;  // A target from the old mode would give a stale percentage.
    this->publish_soon_();
    this->refresh_after_change_();
  }

  void refresh_after_change_() {
    check_target_ = false;
    this->set_timeout("readback", 500, [this] { this->query_(); });
    // Take one extra sample after the fan has had time to settle. No new
    // sensor is created and the global MIoT polling interval stays unchanged.
    this->set_timeout("settled", 15000, [this] {
      check_target_ = true;
      bus_->queue_command("get_properties 10 8 10 9");
    });
  }

  void publish_soon_() {
    // Collect all fields of the same MCU reply before exposing it to HA.
    this->set_timeout("report", 45, [this] { this->publish_from_mcu_(); });
  }

  void publish_from_mcu_() {
    if (power_ < 0) return;
    const char *preset = nullptr;
    int rpm = target_;
    if (mode_ == 0) {
      preset = "Auto";
    } else if (mode_ == 1) {
      preset = "Night";
      if (!rpm) rpm = 390;
    } else if (mode_ == 2) {
      // Manual speed is a setpoint. Motor feedback during spin-up must not
      // move the slider or feed back into another command.
      if (favorite_) rpm = favorite_;
    } else if (mode_ == 3 && level_ >= 1 && level_ <= 3) {
      static constexpr const char *NAMES[] = {"Low", "Medium", "High"};
      static constexpr int NOMINAL[] = {770, 1600, 1900};
      preset = NAMES[level_ - 1];
      if (!rpm) rpm = NOMINAL[level_ - 1];
    }

    const int pct = rpm > 0 ? percent_for(rpm) : this->speed;
    const bool preset_changed = this->set_preset_mode_(preset);
    if (!first_report_ && !preset_changed && this->state == (power_ == 1) && this->speed == pct) return;
    first_report_ = false;
    this->state = power_ == 1;
    this->speed = pct;
    ESP_LOGD(TAG, "MCU: %s, %s, speed %d%%, saved %d, target %d RPM",
             power_ ? "on" : "off", preset ? preset : "manual", pct, favorite_, target_);
    this->publish_state();
  }

  void set_power_(bool on) {
    bus_->set_property(2, 2, miot::MiotValue(on ? "true" : "false"));
  }

  void set_manual_(int pct) {
    const int rpm = rpm_for(pct);
    ESP_LOGD(TAG, "Request %d%% -> %d RPM", pct, rpm);
    // Only write missing settings, in power, mode, speed order. Do not
    // trust the cache when an earlier command is still awaiting readback.
    const bool turn_on = writes_pending_ || power_ != 1;
    const bool select_manual = turn_on || mode_ != 2;
    const bool set_rpm = writes_pending_ || favorite_ != rpm;
    if (turn_on) this->set_power_(true);
    if (select_manual) bus_->set_property(2, 5, miot::MiotValue(2));
    if (set_rpm) bus_->set_property(10, 7, miot::MiotValue(rpm));
    if (select_manual || set_rpm) this->mark_write_();
    const unsigned before = favorite_reports_;
    this->refresh_after_change_();
    this->set_timeout("verify", 5000, [this, before, rpm] {
      if (before == favorite_reports_) {
        ESP_LOGW(TAG, "No Favorite RPM readback after requesting %d", rpm);
      } else if (power_ != 1 || mode_ != 2 || favorite_ != rpm) {
        ESP_LOGW(TAG, "Requested %d RPM. MCU reports power=%d mode=%d Favorite=%d. Leaving MCU in control.",
                 rpm, power_, mode_, favorite_);
      } else {
        ESP_LOGD(TAG, "MCU confirmed Favorite %d RPM, applied target %d RPM", favorite_, target_);
      }
    });
  }

  void control(const fan::FanCall &call) override {
    const auto on = call.get_state();
    this->cancel_drag_();
    if (on.has_value() && !*on) {
      // HA sends a power-off call for 0%. Cancel any unfinished slider drag.
      this->set_power_(false);
    } else if (call.get_speed().has_value()) {
      const int pct = *call.get_speed();
      if (pct <= 0) {
        this->set_power_(false);
      } else {
        // The Favorite value is persistent. Coalesce rapid drag events.
        this->set_timeout("slider", 220, [this, pct] { this->set_manual_(pct); });
        return;
      }
    } else {
      if (on.has_value()) this->set_power_(true);  // Plain ON resumes the appliance.
      if (call.has_preset_mode()) {
        const char *name = call.get_preset_mode();
        if (std::strcmp(name, "Auto") == 0 || std::strcmp(name, "Night") == 0) {
          bus_->set_property(2, 5, miot::MiotValue(std::strcmp(name, "Auto") == 0 ? 0 : 1));
        } else {
          const int level = std::strcmp(name, "Low") == 0 ? 1 :
                            std::strcmp(name, "Medium") == 0 ? 2 :
                            std::strcmp(name, "High") == 0 ? 3 : 0;
          if (level) {
            bus_->set_property(2, 5, miot::MiotValue(3));
            bus_->set_property(2, 4, miot::MiotValue(level));
          }
        }
      }
    }
    this->mark_write_();
    this->refresh_after_change_();
  }
};

}  // namespace esphome::mb3_fan
