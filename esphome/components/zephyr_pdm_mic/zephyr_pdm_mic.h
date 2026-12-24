#pragma once

#ifdef USE_ZEPHYR

#include "esphome/core/component.h"
#include "esphome/components/sensor/sensor.h"

#include <zephyr/device.h>

namespace esphome::zephyr_pdm_mic {

/// Sound level (RMS, dBFS + offset) of a PDM microphone read through Zephyr's DMIC driver (nRF PDM peripheral).
/// The PDM runs in stereo so both clock edges are captured; the configured channel is published, the other one is
/// kept for diagnostics (rms_dbfs_[]), which tells on real hardware which edge the microphone drives.
class ZephyrPDMMic final : public sensor::Sensor, public PollingComponent {
 public:
  explicit ZephyrPDMMic(const device *dev) : dev_(dev) {}

  void setup() override;
  void loop() override;
  void update() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::HARDWARE; }

  void set_sample_rate(uint32_t sample_rate) { this->sample_rate_ = sample_rate; }
  /// Index in the stereo frame: 0 = sampled on the falling clock edge, 1 = on the rising edge.
  void set_slot(uint8_t slot) { this->slot_ = slot; }
  void set_clock_range(uint32_t min_hz, uint32_t max_hz) {
    this->min_clk_ = min_hz;
    this->max_clk_ = max_hz;
  }
  void set_offset(float offset) { this->offset_ = offset; }

  // Diagnostics, readable over SWD: level of both slots over the last window, blocks received, stream restarts.
  float rms_dbfs_[2]{-99.0f, -99.0f};
  uint32_t blocks_{0};
  uint32_t restarts_{0};

 protected:
  bool start_();
  void restart_();
  void accumulate_(const int16_t *frames, size_t frame_count);

  const device *dev_;
  uint32_t sample_rate_{16000};
  uint8_t slot_{1};
  uint32_t min_clk_{1100000};
  uint32_t max_clk_{3200000};
  float offset_{0.0f};

  bool running_{false};
  uint8_t blocks_to_skip_{0};
  uint32_t last_block_ms_{0};

  // Statistics over the current measurement window, per slot (DC removed at publish time).
  double sum_[2]{0, 0};
  double sum_squares_[2]{0, 0};
  uint32_t sample_count_{0};
};

}  // namespace esphome::zephyr_pdm_mic

#endif  // USE_ZEPHYR
