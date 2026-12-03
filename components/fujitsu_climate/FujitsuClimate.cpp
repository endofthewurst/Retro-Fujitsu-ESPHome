#include "FujitsuClimate.h"
#include "esphome/core/log.h"
#include <cmath>
#include <cstdio>
#include <cstring>

// ---------------------------------------------------------------------------
// Phase 4 rebuild (19 Aug 2026) -- see FujitsuClimate.h and
// tx-architecture-review-and-adoption-plan.md for the full reasoning.
//
// Diagnostics retired in this rebuild (all were built to reverse-engineer/validate
// this project's OLD hand-rolled decode, byte by byte, before the field layout was
// known to already match upstream): corrected_mode/corrected_fan_raw/
// corrected_economy text sensors (redundant now -- the climate entity's own mode/
// fan_mode/preset are the vendored engine's decode directly, nothing left to
// cross-check against), message_dest/message_type (existed to confirm upstream's
// addressing/writeBit model live -- confirmed, 3B.29-3B.38, no longer needed as a
// running diagnostic), boot_probe/frame_timing (one-shot exploratory captures from
// before the addressing model was understood -- superseded). Kept: bus_alive/
// bus_status (still the project's real safety-monitoring signal), corrected_setpoint/
// corrected_room_temp (numeric, already used elsewhere in HA history/automations per
// state-of-play.md).
//
// 20 Aug 2026: re-added a diagnostic for the old "Mystery Bit" (frame[6] bit0 /
// controllerPresent), labelled "Thermo Sensor (unconfirmed)" rather than as a solved
// Local/Remote readout -- see FujiHeatPump.h's Deviation #3 and
// test-and-dev-workflow.md's "Thermo Sensor / Mystery Bit investigation" for why the
// mapping is still not settled. Also fixed a real bug in update_climate_state_()'s
// target-temperature handling: it was clearing target_temperature to NAN whenever the
// raw byte happened to read exactly 0 in ANY mode, when the intent (per its own
// comment) was only ever to suppress a setpoint in FAN_ONLY mode, which genuinely
// carries none. Scoped the clamp to FAN_ONLY specifically.
//
// 2 Sep 2026: added the requested-vs-actual state sync feature
// (plan-to-completion.md's "Requested vs. actual state sync" design, dated 2 Sep
// 2026) -- see FujitsuClimate.h's file-header comment for the summary, and
// update_sync_status_() below for the full logic. control() now snapshots the
// complete requested_* target on every real HA command; update_climate_state_()
// calls update_sync_status_() every tick with the same decoded frame it just used.
//
// 17 Oct 2026 (4A.10): retired the thermo_sensor / unknown_bit / raw_frame "unconfirmed"
// text sensors (refuted/noisy; superseded by the Thermo Sensor Icon binary_sensor and the
// split raw_frame_to_us / raw_frame_other sensors). Swing kept at James's request. Added
// the Defrost Active binary_sensor -- see update_bus_status_() below.
// ---------------------------------------------------------------------------

namespace esphome {
namespace fujitsu_climate {

static const char *const TAG = "fujitsu.climate";

namespace {
// Small human-readable name helpers for the sync_mismatch diff string -- kept as
// free functions rather than class methods since they don't touch any instance
// state, unlike fuji_mode_to_climate_mode_()/etc. below which translate to/from
// ESPHome's own ClimateMode/ClimateFanMode enums instead of plain strings.
std::string fuji_mode_name(FujiMode mode) {
  switch (mode) {
    case FujiMode::AUTO: return "Auto";
    case FujiMode::COOL: return "Cool";
    case FujiMode::DRY: return "Dry";
    case FujiMode::FAN: return "Fan";
    case FujiMode::HEAT: return "Heat";
    default: return "Unknown";
  }
}

std::string fuji_fan_name(FujiFanMode fan) {
  switch (fan) {
    case FujiFanMode::FAN_AUTO: return "Auto";
    case FujiFanMode::FAN_QUIET: return "Quiet";
    case FujiFanMode::FAN_LOW: return "Low";
    case FujiFanMode::FAN_MEDIUM: return "Medium";
    case FujiFanMode::FAN_HIGH: return "High";
    default: return "Unknown";
  }
}
}  // namespace

#ifdef ESP32
// Dedicated bus-I/O task -- see FujitsuClimate.h's top-of-file comment. Modelled on
// the reference esphome-fujitsu wrapper's serialTask(), adapted for this project's
// own measured timing (no delay(60) -- FujiHeatPump::sendPendingFrame()'s reply gate
// is already 0 here, see FujiHeatPump.h's Deviation #1) and to yield explicitly when
// idle rather than busy-spinning, since this bus does have real idle stretches
// between UNIT+CTRL cycles (this project's own 3B.23 measurement).
static void fujitsu_bus_task(void *pv) {
  auto *climate = static_cast<FujitsuClimate *>(pv);
  ESP_LOGD(TAG, "fujitsu_bus_task started on core %d", xPortGetCoreID());

  for (;;) {
    if (climate->heat_pump.waitForFrame()) {
      // Reply immediately -- see FujiHeatPump.h's Deviation #1 comment for why this
      // project doesn't reproduce upstream's delay(60) here.
      climate->heat_pump.sendPendingFrame();
      climate->pending_update = false;

      if (xSemaphoreTake(climate->lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        memcpy(&(climate->shared_state), climate->heat_pump.getCurrentState(), sizeof(FujiFrame));
        xSemaphoreGive(climate->lock);
      }
    } else {
      // Nothing was available to read this pass -- yield rather than busy-spinning.
      // This bus has real idle stretches between UNIT+CTRL cycles (3B.23 measured up
      // to ~11ms in Dual DIP mode, and there's always some gap between full 16-byte
      // cycles even in Normal mode), so a 1-tick yield here doesn't risk missing a
      // reply window the way it would if inserted after a real receive.
      vTaskDelay(pdMS_TO_TICKS(1));
    }
  }
}
#endif

void FujitsuClimate::setup() {
  target_temperature = NAN;
  current_temperature = NAN;
  mode = climate::CLIMATE_MODE_OFF;
  fan_mode = climate::CLIMATE_FAN_AUTO;
  action = climate::CLIMATE_ACTION_IDLE;

#ifdef ESP32
  this->lock = xSemaphoreCreateBinary();
  xSemaphoreGive(this->lock);
  memcpy(&this->shared_state, this->heat_pump.getCurrentState(), sizeof(FujiFrame));

  // Pull-up on the RX pin -- carried forward unchanged from the previous version's
  // uart: block (hardware-and-protocol.md: "Without it the floating pin crashes the
  // ESP32 when powered but not wired to the bus"). Set explicitly here since the
  // vendored engine owns the pin directly now rather than through ESPHome's uart:
  // component, which used to apply this via its own `mode: {pullup: true}` option.
  pinMode(this->rx_pin_, INPUT_PULLUP);

  this->heat_pump.connect(&Serial2, /*secondary=*/true, this->rx_pin_, this->tx_pin_);
  // Upstream's own debugPrint field (not a setDebug() method -- vendored verbatim,
  // see FujiHeatPump.h) defaults to false already; set explicitly here for clarity.
  this->heat_pump.debugPrint = false;

  ESP_LOGI(TAG, "Fujitsu Climate (Phase 4): connecting as SECONDARY on Serial2, rx=%d tx=%d",
           this->rx_pin_, this->tx_pin_);

  xTaskCreatePinnedToCore(fujitsu_bus_task, "FujiTask", 10000, (void *) this, configMAX_PRIORITIES - 1,
                          &(this->task_handle), 1);
#else
  ESP_LOGE(TAG, "fujitsu_climate requires ESP32 (FreeRTOS task + Serial2)");
#endif
}

void FujitsuClimate::loop() {
  this->update_climate_state_();
  this->update_bus_status_();
}

void FujitsuClimate::update_bus_status_() {
  // Deliberately reading heat_pump's raw timestamp directly rather than through the
  // semaphore-guarded shared_state -- same simplification the pre-rewrite code made
  // for this exact value (getLastFrameTime()), across many live sessions with no
  // observed ill effect. It's a single machine word; worst case a status display is
  // one tick stale, which doesn't matter for a health indicator on a ~1s cadence.
  unsigned long last_frame = this->heat_pump.getLastFrameReceived();
  uint32_t now = millis();
  bool alive = last_frame != 0 && (now - static_cast<uint32_t>(last_frame)) < BUS_TIMEOUT_MS;

  if (!this->hardware_present_ && last_frame != 0) {
    this->hardware_present_ = true;
    ESP_LOGI(TAG, "First frame received -- hardware confirmed present");
  }

  uint8_t state = alive ? 1 : (last_frame != 0 ? 2 : 3);

  // loop() runs far faster than this actually changes -- only publish_state() on a
  // real transition, not on every tick (see the header comment next to
  // bus_status_initialized_ for why this gate exists).
  if (!this->bus_status_initialized_ || alive != this->last_bus_alive_) {
    this->bus_status_initialized_ = true;
    this->last_bus_alive_ = alive;
    if (this->bus_alive_binary_sensor_ != nullptr) {
      this->bus_alive_binary_sensor_->publish_state(alive);
    }
  }

  if (state != this->last_bus_state_) {
    this->last_bus_state_ = state;
    if (this->bus_status_text_sensor_ != nullptr) {
      this->bus_status_text_sensor_->publish_state(alive ? "Bus OK" : (last_frame != 0 ? "No Signal" : "Never Seen"));
    }
  }

  // 10 Sep 2026 -- Swing Icon (FujiHeatPump::getSwingMode(), byte 5 bit 2). Added as a
  // passive "(unconfirmed)" diagnostic; live-tested 28 Oct 2026 against the wired remote's
  // swing icon (matches while the unit is running; while off/standby the remote hides the
  // icon but this still reads On). Published as plain On/Off. 250ms throttle as elsewhere.
  if (this->hardware_present_ && this->swing_text_sensor_ != nullptr) {
    int bit = this->heat_pump.getSwingMode();
    uint32_t now = millis();
    bool changed = !this->swing_initialized_ || bit != this->last_swing_bit_;
    bool due = (now - this->last_swing_publish_ms_) > 250;
    if (changed && (due || !this->swing_initialized_)) {
      this->swing_initialized_ = true;
      this->last_swing_bit_ = bit;
      this->last_swing_publish_ms_ = now;
      this->swing_text_sensor_->publish_state(bit ? "On" : "Off");
    }
  }

  // 4 Oct 2026 (4A.9) -- Thermo Sensor icon + the two frame types published separately.
  // Same change-gate + 250ms throttle pattern as every diagnostic above. Unlike the
  // old mixed raw_frame these only change on real changes (room-temp bit churn aside),
  // so HA's own history of them doubles as the bit-change journal for defrost hunting.
  if (this->hardware_present_ && this->thermo_icon_binary_sensor_ != nullptr && this->heat_pump.hasToUsFrame()) {
    int bit = this->heat_pump.getToUsThermoBit() ? 1 : 0;
    uint32_t now = millis();
    bool changed = !this->thermo_icon_initialized_ || bit != this->last_thermo_icon_;
    bool due = (now - this->last_thermo_icon_publish_ms_) > 250;
    if (changed && (due || !this->thermo_icon_initialized_)) {
      this->thermo_icon_initialized_ = true;
      this->last_thermo_icon_ = bit;
      this->last_thermo_icon_publish_ms_ = now;
      this->thermo_icon_binary_sensor_->publish_state(bit == 1);
    }
  }

  if (this->hardware_present_ && this->raw_frame_to_us_text_sensor_ != nullptr && this->heat_pump.hasToUsFrame()) {
    byte *frame = this->heat_pump.getLastToUsFrame();
    uint32_t now = millis();
    bool changed = !this->raw_to_us_initialized_ || memcmp(frame, this->last_raw_to_us_, 8) != 0;
    bool due = (now - this->last_raw_to_us_publish_ms_) > 250;
    if (changed && (due || !this->raw_to_us_initialized_)) {
      this->raw_to_us_initialized_ = true;
      memcpy(this->last_raw_to_us_, frame, 8);
      this->last_raw_to_us_publish_ms_ = now;
      char buf[24];
      snprintf(buf, sizeof(buf), "%02X %02X %02X %02X %02X %02X %02X %02X", frame[0], frame[1], frame[2], frame[3],
               frame[4], frame[5], frame[6], frame[7]);
      this->raw_frame_to_us_text_sensor_->publish_state(buf);
    }
  }

  if (this->hardware_present_ && this->raw_frame_other_text_sensor_ != nullptr && this->heat_pump.hasOtherFrame()) {
    byte *frame = this->heat_pump.getLastOtherFrame();
    uint32_t now = millis();
    bool changed = !this->raw_other_initialized_ || memcmp(frame, this->last_raw_other_, 8) != 0;
    bool due = (now - this->last_raw_other_publish_ms_) > 250;
    if (changed && (due || !this->raw_other_initialized_)) {
      this->raw_other_initialized_ = true;
      memcpy(this->last_raw_other_, frame, 8);
      this->last_raw_other_publish_ms_ = now;
      char buf[24];
      snprintf(buf, sizeof(buf), "%02X %02X %02X %02X %02X %02X %02X %02X", frame[0], frame[1], frame[2], frame[3],
               frame[4], frame[5], frame[6], frame[7]);
      this->raw_frame_other_text_sensor_->publish_state(buf);
    }
  }

  // 17 Oct 2026 (4A.10) -- Defrost / Oil Recovery active. Byte 2 bit 3 of the frame NOT
  // addressed to us (unit -> primary, "other" frame) tracks the wired controller's
  // Defrost/Oil Recovery icon: set for the whole cycle, clear when it ends (live test,
  // 17 Oct 2026: 08 at 19:22:22 UTC, back to 00 at 19:28:53 UTC, ~6.5 min, matching the
  // icon). One cycle observed so far; defrost and oil recovery share the icon so this
  // flags both. The same bit blips briefly at power transitions, so the state only flips
  // once the raw bit has been stable for DEFROST_DEBOUNCE_MS. If the bus is not alive
  // the sensor is forced off (ESPHome 2025.4.2 has no invalidate_state()) so a stale
  // "on" can't outlive the bus. Single-byte read, atomic against the bus task.
  if (this->hardware_present_ && this->defrost_binary_sensor_ != nullptr) {
    uint32_t dnow = millis();
    bool raw = alive && this->heat_pump.hasOtherFrame() && (this->heat_pump.getLastOtherFrame()[2] & 0x08) != 0;
    if (!this->defrost_initialized_) {
      this->defrost_initialized_ = true;
      this->defrost_candidate_ = raw;
      this->defrost_candidate_since_ms_ = dnow;
      this->defrost_state_ = false;
      this->defrost_binary_sensor_->publish_state(false);
    }
    if (raw != this->defrost_candidate_) {
      this->defrost_candidate_ = raw;
      this->defrost_candidate_since_ms_ = dnow;
    } else if (this->defrost_candidate_ != this->defrost_state_ &&
               (dnow - this->defrost_candidate_since_ms_) >= DEFROST_DEBOUNCE_MS) {
      this->defrost_state_ = this->defrost_candidate_;
      this->defrost_binary_sensor_->publish_state(this->defrost_state_);
      ESP_LOGI(TAG, "Defrost/oil-recovery %s", this->defrost_state_ ? "ACTIVE" : "ended");
    }
  }
}

void FujitsuClimate::update_climate_state_() {
  if (!this->hardware_present_) {
    return;  // keep the NAN/OFF defaults until the first real frame arrives
  }

  FujiFrame local{};
#ifdef ESP32
  if (xSemaphoreTake(this->lock, pdMS_TO_TICKS(50)) != pdTRUE) {
    return;  // didn't get the lock this tick -- try again next loop() call, cheap either way
  }
  local = this->shared_state;
  xSemaphoreGive(this->lock);
#else
  return;
#endif

  bool updated = false;

  bool on = local.onOff == 1;
  climate::ClimateMode new_mode = on ? this->fuji_mode_to_climate_mode_(static_cast<FujiMode>(local.acMode))
                                      : climate::CLIMATE_MODE_OFF;
  if (new_mode != this->mode) {
    this->mode = new_mode;
    updated = true;
  }

  // Fixed 20 Aug 2026: this used to clear the setpoint to NAN whenever the raw byte
  // read exactly 0, in ANY mode -- but per hardware-and-protocol.md/state-of-play.md,
  // only FAN_ONLY genuinely carries no setpoint; every other mode (including AUTO)
  // has been live-confirmed to report a real setpoint. Scoping this to FAN_ONLY
  // specifically stops a real setpoint from being hidden in other modes.
  float new_target = static_cast<float>(local.temperature);
  if (new_mode == climate::CLIMATE_MODE_FAN_ONLY) {
    new_target = NAN;  // FAN mode carries no setpoint -- see hardware-and-protocol.md
  }
  if (!(new_target == this->target_temperature) && !(std::isnan(new_target) && std::isnan(this->target_temperature))) {
    this->target_temperature = new_target;
    updated = true;
  }

  float new_current = static_cast<float>(local.controllerTemp);
  if (new_current != this->current_temperature) {
    this->current_temperature = new_current;
    updated = true;
  }

  climate::ClimateFanMode new_fan = this->fuji_fan_to_climate_fan_(static_cast<FujiFanMode>(local.fanMode));
  if (new_fan != this->fan_mode) {
    this->fan_mode = new_fan;
    updated = true;
  }

  climate::ClimatePreset new_preset =
      local.economyMode ? climate::CLIMATE_PRESET_ECO : climate::CLIMATE_PRESET_NONE;
  if (new_preset != this->preset) {
    this->preset = new_preset;
    updated = true;
  }

  climate::ClimateAction new_action = climate::CLIMATE_ACTION_IDLE;
  if (!on) {
    new_action = climate::CLIMATE_ACTION_OFF;
  } else {
    switch (static_cast<FujiMode>(local.acMode)) {
      case FujiMode::HEAT: new_action = climate::CLIMATE_ACTION_HEATING; break;
      case FujiMode::COOL: new_action = climate::CLIMATE_ACTION_COOLING; break;
      case FujiMode::DRY: new_action = climate::CLIMATE_ACTION_DRYING; break;
      case FujiMode::FAN: new_action = climate::CLIMATE_ACTION_FAN; break;
      default: new_action = climate::CLIMATE_ACTION_IDLE; break;
    }
  }
  if (new_action != this->action) {
    this->action = new_action;
    updated = true;
  }

  if (updated) {
    uint32_t now_ms = millis();
    if (now_ms - this->state_log_last_ms_ >= 1000) {
      this->state_log_last_ms_ = now_ms;
      // fan_mode/preset are std::optional enums; value_or(-1) no longer compiles on ESPHome 2026.x
      // (an int is not implicitly convertible to the enum), so convert to int explicitly for the log.
      const int fan_dbg = this->fan_mode.has_value() ? static_cast<int>(*this->fan_mode) : -1;
      const int preset_dbg = this->preset.has_value() ? static_cast<int>(*this->preset) : -1;
      ESP_LOGD(TAG, "State updated - mode=%d target=%.0f current=%.0f fan=%d preset=%d", this->mode,
               this->target_temperature, this->current_temperature, fan_dbg, preset_dbg);
    }
    this->publish_state();
  }

  // Same publish-flood problem as update_bus_status_() above: these two run every
  // loop() tick, so they need their own change-detection rather than publishing
  // unconditionally every time (NaN-safe -- local.temperature == 0 in FAN mode is a
  // real, recurring value, not a one-off).
  float new_setpoint = new_mode == climate::CLIMATE_MODE_FAN_ONLY ? NAN : static_cast<float>(local.temperature);
  bool setpoint_changed = !this->corrected_sensors_initialized_ ||
                           !(new_setpoint == this->last_corrected_setpoint_ ||
                             (std::isnan(new_setpoint) && std::isnan(this->last_corrected_setpoint_)));
  if (setpoint_changed) {
    this->last_corrected_setpoint_ = new_setpoint;
    if (this->corrected_setpoint_sensor_ != nullptr) {
      this->corrected_setpoint_sensor_->publish_state(new_setpoint);
    }
  }

  float new_room_temp = static_cast<float>(local.controllerTemp);
  if (!this->corrected_sensors_initialized_ || new_room_temp != this->last_corrected_room_temp_) {
    this->last_corrected_room_temp_ = new_room_temp;
    if (this->corrected_room_temp_sensor_ != nullptr) {
      this->corrected_room_temp_sensor_->publish_state(new_room_temp);
    }
  }

  this->corrected_sensors_initialized_ = true;

  // 2 Sep 2026 -- requested-vs-actual state sync (plan-to-completion.md). Uses the
  // same decoded frame this function just processed, so it stays exactly in step
  // with the climate entity's own state -- see update_sync_status_() below.
  this->update_sync_status_(local);

  // 4A.12 -- control-authority attribution, same decoded frame again.
  this->update_attribution_(local);
}

void FujitsuClimate::update_sync_status_(const FujiFrame &local) {
  bool actual_on = local.onOff == 1;
  auto actual_mode = static_cast<FujiMode>(local.acMode);
  auto actual_fan = static_cast<FujiFanMode>(local.fanMode);
  byte actual_setpoint = local.temperature;

  uint32_t last_frame_ms = static_cast<uint32_t>(this->heat_pump.getLastFrameReceived());

  if (!this->requested_seeded_) {
    // Seed from the first real decoded frame rather than defaulting to zero, so a
    // freshly booted device doesn't report "out of sync" before any HA command has
    // ever been issued -- see plan-to-completion.md's design note.
    this->requested_seeded_ = true;
    this->requested_on_ = actual_on;
    this->requested_mode_ = actual_mode;
    this->requested_setpoint_ = actual_setpoint;
    this->requested_fan_ = actual_fan;
    this->requested_at_ms_ = last_frame_ms;
    ESP_LOGD(TAG, "Sync tracking seeded from first real frame: on=%d mode=%d setpoint=%d fan=%d", actual_on,
              static_cast<int>(actual_mode), actual_setpoint, static_cast<int>(actual_fan));
  }

  // Settle window: don't judge sync until at least one real decoded frame has
  // arrived since the request was armed (or the seed above) -- otherwise every HA
  // command would flag a momentary false mismatch during normal adoption lag, per
  // plan-to-completion.md's design note. control() sets requested_at_ms_ from
  // millis() on the main/API thread; getLastFrameReceived() is set from millis() on
  // the bus task -- same clock, so a subtraction-based (overflow-safe) comparison is
  // valid here, matching this file's existing millis()-arithmetic convention.
  if (static_cast<int32_t>(last_frame_ms - this->requested_at_ms_) <= 0) {
    return;
  }

  std::string mismatch;
  if (actual_on != this->requested_on_) {
    mismatch += "power: requested=";
    mismatch += (this->requested_on_ ? "on" : "off");
    mismatch += ", actual=";
    mismatch += (actual_on ? "on" : "off");
  }

  // Mode/setpoint/fan only mean something when both sides agree the unit should be
  // on -- comparing them while either side is off would just be noise on top of the
  // power mismatch already captured above.
  if (this->requested_on_ && actual_on) {
    if (actual_mode != this->requested_mode_) {
      if (!mismatch.empty()) mismatch += "; ";
      mismatch += "mode: requested=" + fuji_mode_name(this->requested_mode_) + ", actual=" + fuji_mode_name(actual_mode);
    }
    if (actual_setpoint != this->requested_setpoint_) {
      if (!mismatch.empty()) mismatch += "; ";
      mismatch += "setpoint: requested=" + std::to_string(static_cast<int>(this->requested_setpoint_)) +
                  ", actual=" + std::to_string(static_cast<int>(actual_setpoint));
    }
    if (actual_fan != this->requested_fan_) {
      if (!mismatch.empty()) mismatch += "; ";
      mismatch += "fan: requested=" + fuji_fan_name(this->requested_fan_) + ", actual=" + fuji_fan_name(actual_fan);
    }
  }

  bool in_sync = mismatch.empty();
  bool first_run = !this->sync_initialized_;
  this->sync_initialized_ = true;

  if (!in_sync && !this->currently_out_of_sync_) {
    // First tick of a new divergence -- stamp it.
    this->currently_out_of_sync_ = true;
    if (this->time_id_ != nullptr && this->time_id_->now().is_valid()) {
      this->out_of_sync_since_str_ = this->time_id_->now().strftime("%Y-%m-%dT%H:%M:%S%z");
    } else {
      this->out_of_sync_since_str_ = "unknown (no time source)";
    }
    ESP_LOGW(TAG, "Out of sync: %s (since %s)", mismatch.c_str(), this->out_of_sync_since_str_.c_str());
    if (this->out_of_sync_since_text_sensor_ != nullptr) {
      this->out_of_sync_since_text_sensor_->publish_state(this->out_of_sync_since_str_);
    }
  } else if (in_sync && this->currently_out_of_sync_) {
    // Back in sync -- clear the divergence timestamp.
    this->currently_out_of_sync_ = false;
    this->out_of_sync_since_str_.clear();
    ESP_LOGI(TAG, "Back in sync");
    if (this->out_of_sync_since_text_sensor_ != nullptr) {
      this->out_of_sync_since_text_sensor_->publish_state("");
    }
  } else if (first_run && !this->currently_out_of_sync_ && this->out_of_sync_since_text_sensor_ != nullptr) {
    // Nothing to report on the very first comparison (seeded in sync) -- still give
    // the entity a real, empty state rather than leaving it at ESPHome's default
    // "unknown" indefinitely.
    this->out_of_sync_since_text_sensor_->publish_state("");
  }

  if (first_run || in_sync != this->last_in_sync_) {
    this->last_in_sync_ = in_sync;
    if (this->in_sync_binary_sensor_ != nullptr) {
      this->in_sync_binary_sensor_->publish_state(in_sync);
    }
  }

  if (first_run || mismatch != this->last_sync_mismatch_) {
    this->last_sync_mismatch_ = mismatch;
    if (this->sync_mismatch_text_sensor_ != nullptr) {
      this->sync_mismatch_text_sensor_->publish_state(mismatch);
    }
  }
}

// ---------------------------------------------------------------------------
// 4A.12 -- control-authority attribution (control-authority-attribution.md).
//
// Every decoded-state change is judged FIELD BY FIELD against what HA's last
// control() call actually set (attr_pending_mask_), so a multi-field HA command that
// the unit adopts over several frames is credited to HA field by field, and a change
// to a field HA never touched is, by construction, a human (or unit-initiated) one.
//   - A pending field reaching its requested value inside the adoption window -> "ha".
//   - Any other change -> "human" (clears that field's pending bit).
// Side effects are re-baselined silently rather than attributed: while the unit is off
// its mode/setpoint/fan readings are unreliable (observed: setpoint reads 16 when off),
// and a power or mode change makes the unit republish other fields (per-mode setpoint
// memory), so a short quiet window follows each. A setpoint of 0 / FAN mode carries no
// setpoint and is never tracked.
// KNOWN LIMITATION: unit-initiated changes (defrost, thermostat-off, wired-remote timer)
// are indistinguishable from a human and read as "human"; a human change to a field
// inside a quiet window is not reported.
// ---------------------------------------------------------------------------
void FujitsuClimate::emit_change_(bool human, const std::string &detail) {
  const char *src = human ? "Human" : "HA";
  ESP_LOGI(TAG, "Change attributed to %s: %s", src, detail.c_str());
  // Publish the sensors BEFORE firing the event so an automation triggered by the event
  // reads the matching source/detail rather than the previous change's.
  if (this->last_change_source_text_sensor_ != nullptr) {
    this->last_change_source_text_sensor_->publish_state(src);
  }
  if (this->last_change_detail_text_sensor_ != nullptr) {
    this->last_change_detail_text_sensor_->publish_state(detail);
  }
}

void FujitsuClimate::update_attribution_(const FujiFrame &local) {
  const bool cur_on = local.onOff == 1;
  const auto cur_mode = static_cast<FujiMode>(local.acMode);
  const auto cur_fan = static_cast<FujiFanMode>(local.fanMode);
  const byte cur_sp = local.temperature;
  const uint32_t now = millis();

  if (!this->attr_seeded_) {
    // First real frame after boot: baseline silently, report "Boot" -- never "Human".
    this->attr_seeded_ = true;
    this->attr_last_on_ = cur_on;
    this->attr_last_mode_ = cur_mode;
    this->attr_last_setpoint_ = cur_sp;
    this->attr_last_fan_ = cur_fan;
    if (this->last_change_source_text_sensor_ != nullptr) {
      this->last_change_source_text_sensor_->publish_state("Boot");
    }
    if (this->last_change_detail_text_sensor_ != nullptr) {
      this->last_change_detail_text_sensor_->publish_state("");
    }
    return;
  }

  if (this->attr_pending_mask_ != 0 && (now - this->requested_at_ms_) > ATTR_ADOPTION_WINDOW_MS) {
    ESP_LOGD(TAG, "Attribution: adoption window expired with fields still pending (mask=0x%02X)",
             this->attr_pending_mask_);
    this->attr_pending_mask_ = 0;
  }

  bool quiet_all = this->attr_quiet_all_active_ && (now - this->attr_quiet_all_start_ms_) < ATTR_POWER_QUIET_MS;
  bool quiet_spfan = this->attr_quiet_spfan_active_ && (now - this->attr_quiet_spfan_start_ms_) < ATTR_MODE_QUIET_MS;

  // matches = the changed field now holds the value HA asked for; quiet = side-effect
  // window in which a non-matching change is re-baselined instead of attributed.
  auto judge = [this](uint8_t bit, bool matches, const std::string &detail, bool quiet) {
    const bool pending = (this->attr_pending_mask_ & bit) != 0;
    if (pending && matches) {
      this->attr_pending_mask_ &= ~bit;
      this->emit_change_(false, detail);
      return;
    }
    if (quiet) {
      ESP_LOGD(TAG, "Attribution: %s inside quiet window -- re-baselined, not attributed", detail.c_str());
      return;
    }
    this->attr_pending_mask_ &= ~bit;
    this->emit_change_(true, detail);
  };

  if (cur_on != this->attr_last_on_) {
    const bool ha = (this->attr_pending_mask_ & ATTR_POWER) && cur_on == this->requested_on_;
    this->attr_pending_mask_ &= ~ATTR_POWER;
    this->emit_change_(!ha, std::string("power ") + (this->attr_last_on_ ? "on" : "off") + " -> " + (cur_on ? "on" : "off"));
    this->attr_quiet_all_active_ = true;
    this->attr_quiet_all_start_ms_ = now;
    // Mode/setpoint/fan readings jump across a power transition -- re-baseline all.
    this->attr_last_on_ = cur_on;
    this->attr_last_mode_ = cur_mode;
    this->attr_last_setpoint_ = cur_sp;
    this->attr_last_fan_ = cur_fan;
    return;
  }

  if (!cur_on) {
    // Unit off: other fields are not meaningful. Track them silently.
    this->attr_last_mode_ = cur_mode;
    this->attr_last_setpoint_ = cur_sp;
    this->attr_last_fan_ = cur_fan;
    return;
  }

  if (cur_mode != this->attr_last_mode_) {
    judge(ATTR_MODE, cur_mode == this->requested_mode_,
          "mode " + fuji_mode_name(this->attr_last_mode_) + " -> " + fuji_mode_name(cur_mode), quiet_all);
    // The unit republishes its remembered per-mode setpoint/fan after a mode change.
    this->attr_quiet_spfan_active_ = true;
    this->attr_quiet_spfan_start_ms_ = now;
    quiet_spfan = true;
  }

  const bool sp_trackable = cur_sp != 0 && this->attr_last_setpoint_ != 0 && cur_mode != FujiMode::FAN &&
                            this->attr_last_mode_ != FujiMode::FAN;
  if (cur_sp != this->attr_last_setpoint_ && sp_trackable) {
    judge(ATTR_SETPOINT, cur_sp == this->requested_setpoint_,
          "setpoint " + std::to_string(static_cast<int>(this->attr_last_setpoint_)) + " -> " +
              std::to_string(static_cast<int>(cur_sp)),
          quiet_all || quiet_spfan);
  }

  if (cur_fan != this->attr_last_fan_) {
    judge(ATTR_FAN, cur_fan == this->requested_fan_,
          "fan " + fuji_fan_name(this->attr_last_fan_) + " -> " + fuji_fan_name(cur_fan), quiet_all || quiet_spfan);
  }

  this->attr_last_mode_ = cur_mode;
  this->attr_last_setpoint_ = cur_sp;
  this->attr_last_fan_ = cur_fan;
}

void FujitsuClimate::dump_config() {
  ESP_LOGCONFIG(TAG, "Fujitsu Heat Pump Climate (Phase 4 -- vendored unreality/FujiHeatPump engine):");
  ESP_LOGCONFIG(TAG, "  RX pin: GPIO%d  TX pin: GPIO%d", this->rx_pin_, this->tx_pin_);
  ESP_LOGCONFIG(TAG, "  Role: SECONDARY controller (continuous reply loop, dedicated FreeRTOS task)");
  ESP_LOGCONFIG(TAG, "  Control enabled: %s (see the \"Aircon Control Enabled\" switch)",
                this->control_enabled_ ? "YES -- LIVE" : "no -- read-only");
}

void FujitsuClimate::set_control_enabled(bool enabled) {
  this->control_enabled_ = enabled;
  ESP_LOGW(TAG, "Aircon control %s", enabled ? "ENABLED -- HA commands will now be sent to the real unit"
                                              : "disabled -- back to read-only monitoring");
}

void FujitsuClimate::set_thermo_write_test(bool enabled) {
  this->heat_pump.setThermoWriteTest(enabled);
  ESP_LOGW(TAG, "Thermo Sensor WRITE TEST %s", enabled ? "ENABLED -- replies now set byte 5 bit 7" : "disabled");
}

climate::ClimateTraits FujitsuClimate::traits() {
  auto traits = climate::ClimateTraits();

  traits.set_supported_modes({
      climate::CLIMATE_MODE_OFF,
      climate::CLIMATE_MODE_AUTO,
      climate::CLIMATE_MODE_COOL,
      climate::CLIMATE_MODE_HEAT,
      climate::CLIMATE_MODE_DRY,
      climate::CLIMATE_MODE_FAN_ONLY,
  });

  traits.set_supported_fan_modes({
      climate::CLIMATE_FAN_AUTO,
      climate::CLIMATE_FAN_LOW,
      climate::CLIMATE_FAN_MEDIUM,
      climate::CLIMATE_FAN_HIGH,
  });
  // Quiet is unit-dependent: on the ART30LUAK + AR-3TA3/UTB-TUB it is briefly adopted by the indoor
  // unit's fan, then the wired controller (which has no Quiet state) overwrites it with High a
  // second later, leaving the display on High while the fan runs at Low. So it is opt-in.
  if (this->quiet_fan_mode_) {
    traits.add_supported_fan_mode(climate::CLIMATE_FAN_QUIET);
  }

  traits.set_supported_presets({
      climate::CLIMATE_PRESET_NONE,
      climate::CLIMATE_PRESET_ECO,
  });

  // ESPHome 2026.5.0 replaced the set_supports_*() setters with feature flags. Two-point
  // target temperature is simply not requested (it was already false).
  traits.add_feature_flags(climate::CLIMATE_SUPPORTS_CURRENT_TEMPERATURE | climate::CLIMATE_SUPPORTS_ACTION);
  traits.set_visual_min_temperature(16.0f);
  traits.set_visual_max_temperature(30.0f);
  traits.set_visual_temperature_step(1.0f);

  return traits;
}

// 17 Oct 2026 (4A.11) -- map the HA select's option text to an experiment. One variable at a
// time by construction (a select can only hold one option). Unknown text = off.
void FujitsuClimate::set_thermo_experiment(const std::string &option) {
  uint8_t mode = 0, value = 0, pulse = 0;
  if (option == "Pulse x1 (OR 0x8)") { mode = 1; value = 0x08; pulse = 1; }
  else if (option == "Pulse x5 (OR 0x8)") { mode = 1; value = 0x08; pulse = 5; }
  else if (option == "Held: nibble = 0x8") { mode = 2; value = 0x08; }
  else if (option == "Held: nibble = 0x0") { mode = 2; value = 0x00; }
  else if (option == "Held: OR 0x4") { mode = 1; value = 0x04; }
  else if (option == "Held: OR 0x1") { mode = 1; value = 0x01; }
  // 4 Dec 2026 (4A.14-exp1) -- writeBit=1 variants, all single short pulses.
  bool write = false;
  if (option == "Write x1: bit7") { mode = 1; value = 0x08; pulse = 1; write = true; }
  else if (option == "Write x3: bit7") { mode = 1; value = 0x08; pulse = 3; write = true; }
  else if (option == "Write x1: nibble unchanged") { mode = 1; value = 0x00; pulse = 1; write = true; }
  else if (option == "Write x1: nibble = 0x0") { mode = 2; value = 0x00; pulse = 1; write = true; }
  this->heat_pump.setThermoExperiment(mode, value, pulse, write);
  ESP_LOGW(TAG, "Thermo experiment: '%s' (mode=%u value=0x%X pulse=%u write=%d)", option.c_str(), mode, value, pulse, write);
}

void FujitsuClimate::control(const climate::ClimateCall &call) {
  // Kill switch, per hardware-and-protocol.md's "ESP32 is never the boss" design
  // principle. This is the first time this project's control() path has ever been
  // wired to real setters rather than logging and ignoring every command; command
  // adoption under the new continuous-reply architecture was confirmed live on 20 Aug
  // 2026 (state-of-play.md's "4A.1" section) after a locking hardening pass following
  // a crash. Per James's request, "Aircon Control Enabled" now defaults to on (see
  // retrofujitsu.yaml) rather than requiring it to be flipped on each session --
  // this switch still exists and still gates every command, so control can always be
  // switched back to read-only from HA or the web UI without touching hardware.
  if (!this->control_enabled_) {
    ESP_LOGW(TAG, "Climate control request ignored -- flip \"Aircon Control Enabled\" to arm live control");
    return;
  }

  // NOTE (updated after the first live control test, 20 Aug 2026): these setters
  // mutate heat_pump's internal updateFields/updateState directly from this (the
  // ESPHome main/API) thread, while the dedicated bus task concurrently reads/writes
  // the same FujiHeatPump instance on the other core. This originally matched the
  // reference esphome-fujitsu wrapper's own control()/setState() pattern exactly (it
  // has the same gap, and is reportedly used this way without issue elsewhere) --
  // but this project's first-ever live control test ended in the ESP32 crashing a few
  // minutes after control was enabled, and this unguarded cross-core access is a real,
  // pre-existing candidate cause (not confirmed -- no serial/crash backtrace was
  // captured; a brownout from the compressor's relay switching on the shared 12V rail
  // is an equally plausible, unrelated explanation). Since it costs nothing to close a
  // known race regardless of whether it's the actual cause, control()'s writes are now
  // taken under the same lock the bus task already uses for shared_state, so at least
  // this specific access can no longer race the bus task's own use of heat_pump. This
  // does NOT fully eliminate contention inside waitForFrame() itself (that's vendored,
  // unmodified upstream code, and holding this lock across its full blocking call would
  // starve update_climate_state_()'s own reads) -- so treat this as real hardening, not
  // a confirmed fix. Getting an actual USB-serial capture on the next crash is the only
  // way to know the true cause for certain.
  bool updated = false;

  // 2 Sep 2026 -- requested-vs-actual state sync (plan-to-completion.md). Snapshot the
  // COMPLETE logical target here, not a partial diff of only what this call touched:
  // any field this call doesn't mention keeps its previous requested_* value, exactly
  // mirroring how the frame the firmware actually builds always carries every field.
  // Preset/economy is deliberately not part of this snapshot -- the sync design only
  // tracks power/mode/setpoint/fan (see plan-to-completion.md's entity table).
  bool sync_updated = false;

#ifdef ESP32
  if (xSemaphoreTake(this->lock, pdMS_TO_TICKS(100)) != pdTRUE) {
    ESP_LOGW(TAG, "Climate control request dropped -- could not get the bus lock in time, try again");
    return;
  }
#endif

  if (call.get_mode().has_value()) {
    auto climate_mode = call.get_mode().value();
    if (climate_mode == climate::CLIMATE_MODE_OFF) {
      this->heat_pump.setOnOff(false);
      this->requested_on_ = false;
      this->attr_pending_mask_ |= ATTR_POWER;
    } else {
      this->heat_pump.setMode(static_cast<byte>(this->climate_mode_to_fuji_mode_(climate_mode)));
      this->heat_pump.setOnOff(true);
      this->requested_on_ = true;
      this->requested_mode_ = this->climate_mode_to_fuji_mode_(climate_mode);
      this->attr_pending_mask_ |= ATTR_POWER | ATTR_MODE;
    }
    updated = true;
    sync_updated = true;
  }

  if (call.get_target_temperature().has_value()) {
    this->heat_pump.setTemp(static_cast<byte>(call.get_target_temperature().value()));
    this->requested_setpoint_ = static_cast<byte>(call.get_target_temperature().value());
    this->attr_pending_mask_ |= ATTR_SETPOINT;
    updated = true;
    sync_updated = true;
  }

  if (call.get_fan_mode().has_value()) {
    this->heat_pump.setFanMode(static_cast<byte>(this->climate_fan_to_fuji_fan_(call.get_fan_mode().value())));
    this->requested_fan_ = this->climate_fan_to_fuji_fan_(call.get_fan_mode().value());
    this->attr_pending_mask_ |= ATTR_FAN;
    updated = true;
    sync_updated = true;
  }

  if (call.get_preset().has_value()) {
    this->heat_pump.setEconomyMode(call.get_preset().value() == climate::CLIMATE_PRESET_ECO ? 1 : 0);
    updated = true;
  }

  if (updated) {
    this->pending_update = true;
  }
  if (sync_updated) {
    this->requested_seeded_ = true;
    this->requested_at_ms_ = millis();
  }

#ifdef ESP32
  xSemaphoreGive(this->lock);
#endif

  if (updated) {
    ESP_LOGW(TAG, "Climate control request armed (control ENABLED) -- will be sent as the reply to the next "
                  "addressed frame, not instantly");
  }
}

climate::ClimateMode FujitsuClimate::fuji_mode_to_climate_mode_(FujiMode mode) {
  switch (mode) {
    case FujiMode::HEAT: return climate::CLIMATE_MODE_HEAT;
    case FujiMode::COOL: return climate::CLIMATE_MODE_COOL;
    case FujiMode::DRY: return climate::CLIMATE_MODE_DRY;
    case FujiMode::FAN: return climate::CLIMATE_MODE_FAN_ONLY;
    case FujiMode::AUTO: return climate::CLIMATE_MODE_AUTO;
    default: return climate::CLIMATE_MODE_AUTO;
  }
}

FujiMode FujitsuClimate::climate_mode_to_fuji_mode_(climate::ClimateMode mode) {
  switch (mode) {
    case climate::CLIMATE_MODE_HEAT: return FujiMode::HEAT;
    case climate::CLIMATE_MODE_COOL: return FujiMode::COOL;
    case climate::CLIMATE_MODE_DRY: return FujiMode::DRY;
    case climate::CLIMATE_MODE_FAN_ONLY: return FujiMode::FAN;
    case climate::CLIMATE_MODE_AUTO: return FujiMode::AUTO;
    default: return FujiMode::AUTO;
  }
}

climate::ClimateFanMode FujitsuClimate::fuji_fan_to_climate_fan_(FujiFanMode fan) {
  switch (fan) {
    case FujiFanMode::FAN_AUTO: return climate::CLIMATE_FAN_AUTO;
    case FujiFanMode::FAN_QUIET: return climate::CLIMATE_FAN_QUIET;
    case FujiFanMode::FAN_LOW: return climate::CLIMATE_FAN_LOW;
    case FujiFanMode::FAN_MEDIUM: return climate::CLIMATE_FAN_MEDIUM;
    case FujiFanMode::FAN_HIGH: return climate::CLIMATE_FAN_HIGH;
    default: return climate::CLIMATE_FAN_AUTO;
  }
}

FujiFanMode FujitsuClimate::climate_fan_to_fuji_fan_(climate::ClimateFanMode fan) {
  switch (fan) {
    case climate::CLIMATE_FAN_AUTO: return FujiFanMode::FAN_AUTO;
    case climate::CLIMATE_FAN_QUIET: return FujiFanMode::FAN_QUIET;
    case climate::CLIMATE_FAN_LOW: return FujiFanMode::FAN_LOW;
    case climate::CLIMATE_FAN_MEDIUM: return FujiFanMode::FAN_MEDIUM;
    case climate::CLIMATE_FAN_HIGH: return FujiFanMode::FAN_HIGH;
    default: return FujiFanMode::FAN_AUTO;
  }
}

}  // namespace fujitsu_climate
}  // namespace esphome
