#include "a2dp_sink_media_source.h"

#include "esphome/core/log.h"

#include "BluetoothA2DPSink.h"

#include <esp_heap_caps.h>

namespace esphome::a2dp_sink {

static const char *const TAG = "a2dp_sink_media_source";

/** @brief Singleton used by the C-style stream reader callback. */
static A2DPSinkMediaSource *g_a2dp_sink_instance = nullptr;

void A2DPSinkMediaSource::setup() {
  ESP_LOGI(TAG, "A2DP Sink Media Source initializing");

  // Event driven: no loop() work.
  this->disable_loop();

  g_a2dp_sink_instance = this;

  this->parent_->set_stream_reader([](const uint8_t *data, uint32_t length) {
    if (g_a2dp_sink_instance != nullptr) {
      g_a2dp_sink_instance->a2dp_data_stream(data, length);
    }
  });

  this->parent_->add_audio_state_callback([this](esp_a2d_audio_state_t state) {
    ESP_LOGD(TAG, "Audio state: %d", state);
    if (state == ESP_A2D_AUDIO_STATE_STARTED) {
      this->audio_playing_.store(true, std::memory_order_relaxed);
      if (this->pipeline_started_.load(std::memory_order_relaxed)) {
        this->apply_state_(media_source::MediaSourceState::PLAYING);
      } else {
        // Audio is already flowing, but Sendspin (or another source) may own
        // the pipeline. Ask for it only now, not on connect.
        this->request_pipeline_();
      }
    } else {
      this->audio_playing_.store(false, std::memory_order_relaxed);
      this->audio_flowing_.store(false, std::memory_order_relaxed);
      this->pipeline_started_.store(false, std::memory_order_relaxed);
      this->request_pending_.store(false, std::memory_order_relaxed);
      this->last_request_ms_.store(0, std::memory_order_relaxed);
      this->reset_buffer_();
      this->apply_state_(media_source::MediaSourceState::IDLE);
    }
  });

  this->parent_->add_playback_status_callbacks([this](esp_avrc_playback_stat_t playback) {
    ESP_LOGD(TAG, "Playback status: %d", playback);
    switch (playback) {
      case ESP_AVRC_PLAYBACK_PLAYING:
        this->audio_playing_.store(true, std::memory_order_relaxed);
        if (this->pipeline_started_.load(std::memory_order_relaxed)) {
          this->apply_state_(media_source::MediaSourceState::PLAYING);
        } else {
          this->request_pipeline_();
        }
        break;
      case ESP_AVRC_PLAYBACK_PAUSED:
        this->audio_playing_.store(false, std::memory_order_relaxed);
        this->audio_flowing_.store(false, std::memory_order_relaxed);
        this->request_pending_.store(false, std::memory_order_relaxed);
        this->last_request_ms_.store(0, std::memory_order_relaxed);
        this->reset_buffer_();
        if (this->pipeline_started_.load(std::memory_order_relaxed)) {
          this->apply_state_(media_source::MediaSourceState::PAUSED);
        }
        break;
      case ESP_AVRC_PLAYBACK_STOPPED:
      default:
        this->audio_playing_.store(false, std::memory_order_relaxed);
        this->audio_flowing_.store(false, std::memory_order_relaxed);
        this->pipeline_started_.store(false, std::memory_order_relaxed);
        this->request_pending_.store(false, std::memory_order_relaxed);
        this->last_request_ms_.store(0, std::memory_order_relaxed);
        this->reset_buffer_();
        this->apply_state_(media_source::MediaSourceState::IDLE);
        break;
    }
  });

  this->parent_->add_connection_state_callbacks(
      [this](esp_a2d_connection_state_t state, void * /*user_data*/) {
        if (state == ESP_A2D_CONNECTION_STATE_CONNECTED) {
          // Deliberately do not request playback here. A phone that merely
          // connects must not interrupt Sendspin.
          ESP_LOGD(TAG, "A2DP connected; waiting for playback to start");
          return;
        }
        if (state == ESP_A2D_CONNECTION_STATE_DISCONNECTED ||
            state == ESP_A2D_CONNECTION_STATE_DISCONNECTING) {
          this->pipeline_started_.store(false, std::memory_order_relaxed);
          this->audio_playing_.store(false, std::memory_order_relaxed);
          this->audio_flowing_.store(false, std::memory_order_relaxed);
          this->request_pending_.store(false, std::memory_order_relaxed);
          this->last_request_ms_.store(0, std::memory_order_relaxed);
          this->reset_buffer_();
          this->apply_state_(media_source::MediaSourceState::IDLE);
        }
      });

  this->parent_->add_sample_rate_callback([this](uint16_t sample_rate) {
    uint8_t channels = this->parent_->a2dp_sink()->channels();
    if (channels < 1 || channels > 2) {
      channels = 2;
    }
    if (sample_rate < 8000) {
      sample_rate = 44100;
    }
    this->channels_.store(channels, std::memory_order_relaxed);
    this->sample_rate_.store(sample_rate, std::memory_order_relaxed);
    // Old-rate PCM must not be played as if it were the new rate.
    this->reset_buffer_();
    ESP_LOGI(TAG, "Stream: %u Hz, %u channel(s), 16 bit", sample_rate, channels);
  });

  // 64 KiB of PCM: ~185 ms at 44.1 kHz stereo / 16 bit. Placed in PSRAM so
  // the BT stack keeps its internal RAM.
  this->pcm_buffer_ = xRingbufferCreateWithCaps(
      PCM_BUFFER_SIZE, RINGBUF_TYPE_BYTEBUF, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (this->pcm_buffer_ == nullptr) {
    ESP_LOGW(TAG, "PSRAM PCM buffer unavailable, falling back to internal RAM");
    this->pcm_buffer_ =
        xRingbufferCreate(PCM_BUFFER_SIZE, RINGBUF_TYPE_BYTEBUF);
  }

  if (this->pcm_buffer_ != nullptr &&
      xTaskCreate(&A2DPSinkMediaSource::drain_task_trampoline_, "a2dp_pcm_drain",
                  4096, this, 20, &this->drain_task_handle_) == pdPASS) {
    this->buffer_ready_ = true;
  } else {
    ESP_LOGE(TAG, "Could not create A2DP PCM buffer/drain task; using direct writes");
    if (this->pcm_buffer_ != nullptr) {
      vRingbufferDeleteWithCaps(this->pcm_buffer_);
      this->pcm_buffer_ = nullptr;
    }
  }

  ESP_LOGI(TAG, "A2DP Sink Media Source initialized");
}

void A2DPSinkMediaSource::dump_config() {
  ESP_LOGCONFIG(TAG,
                "A2DP Sink Media Source:\n"
                "  PCM queue: %u bytes%s",
                static_cast<unsigned>(PCM_BUFFER_SIZE),
                this->buffer_ready_ ? " (drain task)" : " (direct writes)");
}

bool A2DPSinkMediaSource::can_handle(const std::string &uri) const {
  return uri.starts_with(URI_PREFIX);
}


bool A2DPSinkMediaSource::play_uri(const std::string &uri) {
  ESP_LOGD(TAG, "Play URI: '%s'", uri.c_str());

  // The queued request has been delivered, whatever the outcome.
  this->request_pending_.store(false, std::memory_order_relaxed);

  if (!this->is_ready() || this->is_failed() || this->status_has_error()) {
    return false;
  }
  if (!this->can_handle(uri)) {
    ESP_LOGW(TAG, "URI '%s' not handled: does not start with '%s'", uri.c_str(),
             URI_PREFIX);
    return false;
  }

  // A queued request may have outlived the Bluetooth stream. Do not claim an
  // idle pipeline while Sendspin could be playing.
  if (!this->audio_playing_.load(std::memory_order_relaxed) &&
      !this->audio_flowing_.load(std::memory_order_relaxed)) {
    ESP_LOGD(TAG, "URI '%s' ignored: no A2DP audio", uri.c_str());
    return false;
  }

  const bool was_playing = this->audio_playing_.load(std::memory_order_relaxed);
  const bool already_started =
      this->pipeline_started_.exchange(true, std::memory_order_relaxed);
  if (!already_started) {
    this->reset_buffer_();
  }

  this->paused_by_user_.store(false, std::memory_order_relaxed);
  this->apply_state_(media_source::MediaSourceState::PLAYING);

  ESP_LOGI(TAG, "URI '%s' accepted (already_started=%d, audio_playing=%d)",
           uri.c_str(), already_started, was_playing);
  return true;
}

void A2DPSinkMediaSource::handle_command(media_source::MediaSourceCommand command) {
  ESP_LOGD(TAG, "Handling media command: %d", command);
  switch (command) {
    case media_source::MediaSourceCommand::STOP:
      ESP_LOGD(TAG, "Executing STOP command");
      // Do not pause or disconnect the Bluetooth source when another source
      // takes over. Keeping its stream alive is what lets the Bluetooth-default
      // arbitration reclaim the pipeline when Sendspin stops; pausing a PC's
      // A2DP transport stalls it with no new event to resume from.
      this->pipeline_started_.store(false, std::memory_order_relaxed);
      this->audio_playing_.store(false, std::memory_order_relaxed);
      this->audio_flowing_.store(false, std::memory_order_relaxed);
      this->paused_by_user_.store(false, std::memory_order_relaxed);
      this->request_pending_.store(false, std::memory_order_relaxed);
      this->reset_buffer_();
      this->apply_state_(media_source::MediaSourceState::IDLE);
      break;

    case media_source::MediaSourceCommand::PAUSE:
      ESP_LOGD(TAG, "Executing PAUSE command");
      if (this->get_state() != media_source::MediaSourceState::PLAYING) {
        ESP_LOGW(TAG, "Cannot pause: source not in PLAYING state");
        return;
      }
      if (this->parent_->get_connection_state() == ESP_A2D_CONNECTION_STATE_CONNECTED) {
        this->parent_->pause_a2dp();
      }
      this->paused_by_user_.store(true, std::memory_order_relaxed);
      this->reset_buffer_();
      this->apply_state_(media_source::MediaSourceState::PAUSED);
      break;

    case media_source::MediaSourceCommand::PLAY:
      ESP_LOGD(TAG, "Executing PLAY command");
      if (this->parent_->get_connection_state() != ESP_A2D_CONNECTION_STATE_CONNECTED) {
        ESP_LOGW(TAG, "Cannot play: A2DP not connected (state=%d)",
                 this->parent_->get_connection_state());
        return;
      }
      this->paused_by_user_.store(false, std::memory_order_relaxed);
      this->reset_buffer_();
      this->pipeline_started_.store(true, std::memory_order_relaxed);
      this->audio_playing_.store(true, std::memory_order_relaxed);
      this->apply_state_(media_source::MediaSourceState::PLAYING);
      this->parent_->play_a2dp();
      break;

    case media_source::MediaSourceCommand::NEXT:
      ESP_LOGD(TAG, "Executing NEXT command");
      if (this->parent_->get_connection_state() != ESP_A2D_CONNECTION_STATE_CONNECTED) {
        ESP_LOGW(TAG, "Cannot skip next: A2DP not connected");
        return;
      }
      this->parent_->next_track();
      break;

    case media_source::MediaSourceCommand::PREVIOUS:
      ESP_LOGD(TAG, "Executing PREVIOUS command");
      if (this->parent_->get_connection_state() != ESP_A2D_CONNECTION_STATE_CONNECTED) {
        ESP_LOGW(TAG, "Cannot skip previous: A2DP not connected");
        return;
      }
      this->parent_->prev_track();
      break;

    default:
      ESP_LOGW(TAG, "Unhandled media command: %d", static_cast<uint8_t>(command));
      break;
  }
}

void A2DPSinkMediaSource::a2dp_data_stream(const uint8_t *data, uint32_t length) {
  if (this->reset_pending_.load(std::memory_order_relaxed)) {
    return;
  }
  this->audio_playing_.store(true, std::memory_order_relaxed);
  this->audio_flowing_.store(true, std::memory_order_relaxed);

  if (!this->pipeline_started_.load(std::memory_order_relaxed)) {
    // Bluetooth priority: whenever A2DP audio is flowing, retry the pipeline
    // at most every 2 s, even if Sendspin is playing. Sendspin is best-effort.
    const uint32_t now = millis();
    const uint32_t last = this->last_request_ms_.load(std::memory_order_relaxed);
    if (last == 0 || now - last >= 2000) {
      this->request_pending_.store(false, std::memory_order_relaxed);
      this->request_pipeline_();
    }
    return;
  }

  // Recover a half-started source: play_uri() may have been accepted before
  // any audio-state callback, leaving it accepted but never PLAYING. Report
  // PLAYING now that audio is actually flowing.
  if (!this->output_active_.load(std::memory_order_relaxed) &&
      !this->paused_by_user_.load(std::memory_order_relaxed)) {
    this->apply_state_(media_source::MediaSourceState::PLAYING);
  }

  if (!this->buffer_ready_) {
    // Fallback only: this blocks the BT stack, exactly what the queue avoids.
    this->write_output(data, length, AUDIO_WRITE_TIMEOUT_MS,
                       this->current_stream_info_());
    return;
  }

  const size_t sent = xRingbufferSend(this->pcm_buffer_, data, length, 0);
  if (sent != length) {
    this->dropped_bytes_.fetch_add(length - sent, std::memory_order_relaxed);
  }
}

void A2DPSinkMediaSource::drain_task_trampoline_(void *arg) {
  static_cast<A2DPSinkMediaSource *>(arg)->drain_task();
}

void A2DPSinkMediaSource::drain_task() {
  uint32_t last_diag_ms = 0;
  uint32_t last_dropped = 0;
  uint32_t last_flags_ms = 0;

  while (true) {
    const uint32_t flags_now = millis();
    if (flags_now - last_flags_ms >= 5000) {
      last_flags_ms = flags_now;
      ESP_LOGI(TAG, "diag af=%d ps=%d oa=%d rq=%d drop=%u",
               this->audio_flowing_.load(std::memory_order_relaxed),
               this->pipeline_started_.load(std::memory_order_relaxed),
               this->output_active_.load(std::memory_order_relaxed),
               this->request_pending_.load(std::memory_order_relaxed),
               static_cast<unsigned>(this->dropped_bytes_.load(std::memory_order_relaxed)));
    }
    if (this->reset_pending_.exchange(false, std::memory_order_relaxed)) {
      size_t item_size = 0;
      while (void *item = xRingbufferReceiveUpTo(this->pcm_buffer_, &item_size, 0,
                                                 DRAIN_CHUNK)) {
        vRingbufferReturnItem(this->pcm_buffer_, item);
      }
      continue;
    }

    // Keep the queue moving even while the pipeline is not our output. If
    // output_active_ is false, discard the chunk instead of letting the ring
    // fill and force the Bluetooth callback to drop.
    size_t item_size = 0;
    void *item = xRingbufferReceiveUpTo(this->pcm_buffer_, &item_size,
                                        pdMS_TO_TICKS(20), DRAIN_CHUNK);
    if (item == nullptr) {
      continue;
    }

    const bool active = this->output_active_.load(std::memory_order_relaxed);
    if (active) {
      this->write_output(static_cast<const uint8_t *>(item), item_size,
                         AUDIO_WRITE_TIMEOUT_MS, this->current_stream_info_());
    }
    vRingbufferReturnItem(this->pcm_buffer_, item);

    const uint32_t now = millis();
    if (now - last_diag_ms >= 5000) {
      const size_t free_bytes = xRingbufferGetCurFreeSize(this->pcm_buffer_);
      const uint32_t dropped = this->dropped_bytes_.load(std::memory_order_relaxed);
      ESP_LOGD(TAG, "drain: active=%d free=%u dropped=%u", active,
               static_cast<unsigned>(free_bytes),
               static_cast<unsigned>(dropped - last_dropped));
      last_dropped = dropped;
      last_diag_ms = now;
    }
  }
}

void A2DPSinkMediaSource::apply_state_(media_source::MediaSourceState state) {
  const bool active = state == media_source::MediaSourceState::PLAYING;
  const bool was_active = this->output_active_.exchange(active, std::memory_order_relaxed);
  if (active != was_active) {
    ESP_LOGI(TAG, "State -> %d (output_active=%d, pipeline_started=%d, audio_playing=%d)",
             static_cast<int>(state), active,
             this->pipeline_started_.load(std::memory_order_relaxed),
             this->audio_playing_.load(std::memory_order_relaxed));
  }
  // Callbacks run in the Bluetooth stack task; set_state_() must run on the
  // ESPHome main loop because it notifies the media player orchestrator.
  this->defer([this, state]() { this->set_state_(state); });
}

void A2DPSinkMediaSource::request_pipeline_() {
  bool expected = false;
  if (this->request_pending_.compare_exchange_strong(expected, true,
                                                     std::memory_order_relaxed)) {
    this->last_request_ms_.store(millis(), std::memory_order_relaxed);
    this->request_play_uri_(URI_PREFIX);
  }
}

void A2DPSinkMediaSource::reset_buffer_() {
  // Without the drain task nothing consumes reset_pending_, which would make
  // a2dp_data_stream() discard every packet forever.
  this->reset_pending_.store(this->buffer_ready_, std::memory_order_relaxed);
}

audio::AudioStreamInfo A2DPSinkMediaSource::current_stream_info_() const {
  uint8_t channels = this->channels_.load(std::memory_order_relaxed);
  uint32_t sample_rate = this->sample_rate_.load(std::memory_order_relaxed);
  if (channels < 1 || channels > 2) {
    channels = 2;
  }
  if (sample_rate < 8000) {
    sample_rate = 44100;
  }
  return audio::AudioStreamInfo(16, channels, sample_rate);
}

}  // namespace esphome::a2dp_sink
