#pragma once

#include "esphome/components/audio/audio.h"
#include "esphome/components/media_source/media_source.h"
#include "esphome/core/component.h"
#include "../a2dp_sink_hub.h"

#include <atomic>
#include <freertos/FreeRTOS.h>
#include <freertos/ringbuf.h>
#include <freertos/task.h>

namespace esphome::a2dp_sink {

/**
 * @brief Media source integration for the A2DP Bluetooth audio sink.
 *
 * A2DP callbacks run in the Bluetooth stack task. Writing decoded PCM straight
 * into ESPHome's media pipeline from that callback blocks the BT stack when the
 * pipeline is busy and causes choppy playback on the original ESP32. This
 * bridge copies PCM into a PSRAM ring buffer and feeds the pipeline from a
 * dedicated drain task instead.
 *
 * The source claims the media pipeline when A2DP playback actually starts, not
 * when a phone merely connects, so Sendspin playback is not interrupted by a
 * paired phone coming into range.
 */
class A2DPSinkMediaSource : public A2DPSinkChild, public media_source::MediaSource {
 public:
  void setup() override;
  void dump_config() override;

  // MediaSource interface
  bool play_uri(const std::string &uri) override;
  void handle_command(media_source::MediaSourceCommand command) override;
  bool can_handle(const std::string &uri) const override;
  bool has_internal_playlist() const override { return true; }

  // Diagnostics for the HA text sensor.
  bool is_audio_flowing() const { return this->audio_flowing_.load(std::memory_order_relaxed); }
  bool is_pipeline_started() const { return this->pipeline_started_.load(std::memory_order_relaxed); }
  bool is_output_active() const { return this->output_active_.load(std::memory_order_relaxed); }
  bool is_request_pending() const { return this->request_pending_.load(std::memory_order_relaxed); }
  uint32_t get_dropped_bytes() const { return this->dropped_bytes_.load(std::memory_order_relaxed); }

 protected:
  /// Called from the Bluetooth stack task. Copies PCM into the ring buffer.
  void a2dp_data_stream(const uint8_t *data, uint32_t length);

  /// Feeds the ring buffer into ESPHome's media pipeline (drain task).
  void drain_task();
  static void drain_task_trampoline_(void *arg);

  /// Update the published state and whether the drain task may write.
  void apply_state_(media_source::MediaSourceState state);

  /// Ask the orchestrator to make this the active source (deduplicated).
  void request_pipeline_();

  /// Ask the drain task to discard queued PCM.
  void reset_buffer_();

  audio::AudioStreamInfo current_stream_info_() const;

  static constexpr uint32_t PCM_BUFFER_SIZE = 64 * 1024;
  static constexpr uint32_t DRAIN_CHUNK = 2048;
  static constexpr uint32_t AUDIO_WRITE_TIMEOUT_MS = 50;
  static constexpr const char *URI_PREFIX = "a2dp://";

  RingbufHandle_t pcm_buffer_{nullptr};
  TaskHandle_t drain_task_handle_{nullptr};
  bool buffer_ready_{false};

  // Written by BT/AVRCP callbacks, read by the drain task.
  std::atomic<bool> pipeline_started_{false};
  std::atomic<bool> audio_playing_{false};
  std::atomic<bool> output_active_{false};
  std::atomic<bool> reset_pending_{false};
  std::atomic<bool> request_pending_{false};
  std::atomic<uint32_t> last_request_ms_{0};
  std::atomic<bool> audio_flowing_{false};
  std::atomic<bool> paused_by_user_{false};
  std::atomic<uint16_t> sample_rate_{44100};
  std::atomic<uint8_t> channels_{2};
  std::atomic<uint32_t> dropped_bytes_{0};
};

}  // namespace esphome::a2dp_sink
