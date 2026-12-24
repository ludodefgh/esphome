#ifdef USE_ZEPHYR

#include "zephyr_pdm_mic.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"

#include <zephyr/audio/dmic.h>
#include <zephyr/kernel.h>

#include <cmath>

namespace esphome::zephyr_pdm_mic {

static const char *const TAG = "zephyr_pdm_mic";

// One block = 320 stereo frames of 16-bit samples (20 ms at 16 kHz). The driver queues up to `queue-size` (8, set in
// the overlay) filled blocks; if the main loop doesn't drain them in time the driver stops itself, and loop()
// restarts the stream when no block has arrived for STALL_MS.
static constexpr size_t BLOCK_FRAMES = 320;
static constexpr size_t BLOCK_SIZE = BLOCK_FRAMES * 2 * sizeof(int16_t);
static constexpr size_t BLOCK_COUNT = 10;
// Power-up time of the MSM261DGT003 is up to 20 ms, plus the decimation filter settling: drop the first 100 ms.
static constexpr uint8_t BLOCKS_TO_SKIP = 5;
static constexpr uint32_t STALL_MS = 1000;

K_MEM_SLAB_DEFINE_STATIC(pdm_rx_slab, BLOCK_SIZE, BLOCK_COUNT, sizeof(uint32_t));

bool ZephyrPDMMic::start_() {
  pcm_stream_cfg stream{};
  stream.pcm_rate = this->sample_rate_;
  stream.pcm_width = 16;
  stream.block_size = BLOCK_SIZE;
  stream.mem_slab = &pdm_rx_slab;

  dmic_cfg cfg{};
  cfg.io.min_pdm_clk_freq = this->min_clk_;
  cfg.io.max_pdm_clk_freq = this->max_clk_;
  cfg.io.min_pdm_clk_dc = 40;
  cfg.io.max_pdm_clk_dc = 60;
  cfg.streams = &stream;
  cfg.channel.req_num_streams = 1;
  cfg.channel.req_num_chan = 2;
  // Zephyr's nRF driver: LEFT = sampled on the falling edge (slot 0), RIGHT = rising edge (slot 1).
  cfg.channel.req_chan_map_lo = dmic_build_channel_map(0, 0, PDM_CHAN_LEFT) | dmic_build_channel_map(1, 0, PDM_CHAN_RIGHT);

  int err = dmic_configure(this->dev_, &cfg);
  if (err != 0) {
    ESP_LOGE(TAG, "dmic_configure failed: %d", err);
    return false;
  }
  err = dmic_trigger(this->dev_, DMIC_TRIGGER_START);
  if (err != 0) {
    ESP_LOGE(TAG, "PDM start failed: %d", err);
    return false;
  }
  this->blocks_to_skip_ = BLOCKS_TO_SKIP;
  this->last_block_ms_ = millis();
  this->running_ = true;
  return true;
}

void ZephyrPDMMic::restart_() {
  this->restarts_++;
  ESP_LOGW(TAG, "No PDM data for %u ms, restarting the stream (%u restarts so far)", STALL_MS, this->restarts_);
  dmic_trigger(this->dev_, DMIC_TRIGGER_STOP);
  // Give back whatever is still queued, so the slab is full again for the new stream.
  void *block = nullptr;
  size_t size = 0;
  while (dmic_read(this->dev_, 0, &block, &size, 0) == 0) {
    k_mem_slab_free(&pdm_rx_slab, block);
  }
  this->running_ = false;
  this->start_();
  this->last_block_ms_ = millis();  // retry after another STALL_MS even if start failed
}

void ZephyrPDMMic::setup() {
  if (this->dev_ == nullptr || !device_is_ready(this->dev_)) {
    ESP_LOGE(TAG, "PDM device not ready");
    this->mark_failed();
    return;
  }
  if (!this->start_()) {
    this->mark_failed();
  }
}

void ZephyrPDMMic::accumulate_(const int16_t *frames, size_t frame_count) {
  for (size_t i = 0; i < frame_count; i++) {
    for (size_t s = 0; s < 2; s++) {
      const double sample = frames[i * 2 + s];
      this->sum_[s] += sample;
      this->sum_squares_[s] += sample * sample;
    }
  }
  this->sample_count_ += frame_count;
}

void ZephyrPDMMic::loop() {
  if (!this->running_) {
    return;
  }
  for (;;) {
    void *block = nullptr;
    size_t size = 0;
    if (dmic_read(this->dev_, 0, &block, &size, 0) != 0) {
      break;  // nothing queued right now
    }
    this->blocks_++;
    this->last_block_ms_ = millis();
    if (this->blocks_to_skip_ > 0) {
      this->blocks_to_skip_--;
    } else {
      this->accumulate_(static_cast<const int16_t *>(block), size / (2 * sizeof(int16_t)));
    }
    k_mem_slab_free(&pdm_rx_slab, block);
  }
  if (millis() - this->last_block_ms_ > STALL_MS) {
    this->restart_();
  }
}

void ZephyrPDMMic::update() {
  if (this->sample_count_ == 0) {
    return;
  }
  const double n = this->sample_count_;
  constexpr double FULL_SCALE = 32768.0;
  for (size_t s = 0; s < 2; s++) {
    const double mean = this->sum_[s] / n;
    // Variance, i.e. the mean-square with the microphone's DC offset removed.
    const double mean_square = std::max(this->sum_squares_[s] / n - mean * mean, 0.0);
    // Floor at 1 LSB rms so digital silence reads about -90 dBFS instead of -inf.
    const double rms = std::max(std::sqrt(mean_square), 1.0);
    this->rms_dbfs_[s] = static_cast<float>(20.0 * std::log10(rms / FULL_SCALE));
    this->sum_[s] = 0;
    this->sum_squares_[s] = 0;
  }
  this->sample_count_ = 0;
  this->publish_state(this->rms_dbfs_[this->slot_] + this->offset_);
}

void ZephyrPDMMic::dump_config() {
  LOG_SENSOR("", "PDM microphone", this);
  ESP_LOGCONFIG(TAG,
                "  Sample rate: %u Hz\n"
                "  PDM clock: %u-%u Hz\n"
                "  Sampled on: %s clock edge\n"
                "  Offset: %.1f dB\n"
                "  Stream restarts: %u",
                this->sample_rate_, this->min_clk_, this->max_clk_, this->slot_ ? "rising" : "falling",
                static_cast<double>(this->offset_), this->restarts_);
  LOG_UPDATE_INTERVAL(this);
}

}  // namespace esphome::zephyr_pdm_mic

#endif  // USE_ZEPHYR
