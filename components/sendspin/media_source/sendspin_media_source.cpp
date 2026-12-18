#include "sendspin_media_source.h"

#if defined(USE_ESP_IDF) && defined(USE_SENDSPIN_CONTROLLER) && defined(USE_SENDSPIN_PLAYER)

#include "esphome/components/audio/audio.h"
#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"
#include "esphome/core/preferences.h"

#include <cmath>
#include <cstring>

namespace esphome::sendspin_ {

ESPHOME_LOG_TAG(TAG, "sendspin.media_source");

static constexpr char URI_PREFIX[] = "sendspin://";
static constexpr char VOLUME_PREF_KEY[] = "sendspin_audio_volume";

static uint32_t volume_pref_key() { return fnv1a_hash(VOLUME_PREF_KEY); }

void SendspinMediaSource::setup() {
  this->player_role_ = this->parent_->get_player_role();
  if (!this->player_role_) {
    ESP_LOGE(TAG, "Failed to get player role from hub");
    this->mark_failed();
    return;
  }

  // Restore Sendspin's own volume separately from the speaker_source volume.
  auto pref = global_preferences->make_preference<uint8_t>(volume_pref_key());
  uint8_t saved = 0;
  if (pref.load(&saved) && (saved & 0x7F) <= 100) {
    this->cached_volume_ = (saved & 0x7F) / 100.0f;
    this->cached_muted_ = (saved & 0x80) != 0;
  }

  this->player_role_->update_volume(std::roundf(this->cached_volume_ * 100.0f));
  this->player_role_->update_muted(this->cached_muted_);
  this->player_role_->set_output_delay_adjustable(this->static_delay_adjustable_);
}

static void apply_gain(uint8_t *data, size_t length, uint8_t bits_per_sample, float gain) {
  if (gain <= 0.0f) {
    memset(data, 0, length);
    return;
  }

  if (bits_per_sample == 16) {
    for (size_t i = 0; i + 2 <= length; i += 2) {
      int16_t sample;
      memcpy(&sample, data + i, sizeof(sample));
      float scaled = sample * gain;
      int16_t out = static_cast<int16_t>(std::lroundf(scaled));
      memcpy(data + i, &out, sizeof(out));
    }
  } else if (bits_per_sample == 24) {
    for (size_t i = 0; i + 3 <= length; i += 3) {
      int32_t sample = static_cast<int32_t>(data[i]) |
                       (static_cast<int32_t>(data[i + 1]) << 8) |
                       (static_cast<int32_t>(static_cast<int8_t>(data[i + 2])) << 16);
      float scaled = sample * gain;
      int32_t out = static_cast<int32_t>(std::lroundf(scaled));
      if (out > 8388607) out = 8388607;
      if (out < -8388608) out = -8388608;
      data[i] = static_cast<uint8_t>(out & 0xFF);
      data[i + 1] = static_cast<uint8_t>((out >> 8) & 0xFF);
      data[i + 2] = static_cast<uint8_t>((out >> 16) & 0xFF);
    }
  } else if (bits_per_sample == 32) {
    for (size_t i = 0; i + 4 <= length; i += 4) {
      int32_t sample;
      memcpy(&sample, data + i, sizeof(sample));
      int64_t scaled = static_cast<int64_t>(std::llround(static_cast<double>(sample) * gain));
      if (scaled > INT32_MAX) scaled = INT32_MAX;
      if (scaled < INT32_MIN) scaled = INT32_MIN;
      int32_t out = static_cast<int32_t>(scaled);
      memcpy(data + i, &out, sizeof(out));
    }
  }
}

void SendspinMediaSource::dump_config() {
  ESP_LOGCONFIG(TAG, "Sendspin Media Source: static_delay_adjustable=%s", YESNO(this->static_delay_adjustable_));
}

// THREAD CONTEXT: Main loop. Retry a stream start if a concurrent A2DP URI replaced
// our queued request in the orchestrator's single-item playlist.
void SendspinMediaSource::loop() {
  if (!this->stream_active_ || this->get_state() != media_source::MediaSourceState::IDLE) {
    return;
  }
  const uint32_t now = millis();
  if (now - this->pending_start_ms_ < 2000) {
    return;
  }
  this->pending_start_ = true;
  this->pending_start_ms_ = now;
  this->request_play_uri_("sendspin://current");
}

// THREAD CONTEXT: Main loop (invoked from ESPHome actions / config)
void SendspinMediaSource::set_static_delay_adjustable(bool adjustable) {
  this->static_delay_adjustable_ = adjustable;
  if (this->player_role_) {
    this->player_role_->set_output_delay_adjustable(adjustable);
  }
}

// --- MediaSource interface ---

bool SendspinMediaSource::can_handle(const std::string &uri) const { return uri.starts_with(URI_PREFIX); }

// THREAD CONTEXT: Main loop (media_source.h documents play_uri as main-loop only)
bool SendspinMediaSource::play_uri(const std::string &uri) {
  // The queued request has been delivered, whatever the outcome, so the next stream start may request again
  this->pending_start_ = false;
  if (!this->is_ready() || this->is_failed() || !this->has_listener()) {
    return false;
  }

  if (this->get_state() != media_source::MediaSourceState::IDLE) {
    ESP_LOGE(TAG, "Cannot play '%s': source is busy", uri.c_str());
    return false;
  }

  if (!this->parent_->is_client_running()) {
    ESP_LOGE(TAG, "Cannot play '%s': Sendspin is disabled", uri.c_str());
    return false;
  }

  if (!uri.starts_with(URI_PREFIX)) {
    ESP_LOGE(TAG, "Invalid URI: '%s'", uri.c_str());
    return false;
  }

  std::string sendspin_id = uri.substr(sizeof(URI_PREFIX) - 1);

  if (sendspin_id.empty()) {
    ESP_LOGE(TAG, "Invalid URI: '%s'", uri.c_str());
    return false;
  }

  ESP_LOGD(TAG, "sendspin_id: %s", sendspin_id.c_str());

  if (sendspin_id != "current") {
    // Connect to a new server as a websocket client
    this->parent_->connect_to_server("ws://" + sendspin_id);
  }

  // Tell the orchestrator we're now playing so it routes audio output from us
  this->set_state_(media_source::MediaSourceState::PLAYING);
  this->parent_->clear_left_group();

  return true;
}

// THREAD CONTEXT: Main loop (media_source.h documents handle_command as main-loop only)
void SendspinMediaSource::handle_command(media_source::MediaSourceCommand command) {
  if (!this->parent_->is_client_running()) {
    if (command == media_source::MediaSourceCommand::STOP) {
      // Nothing is playing, so the orchestrator gets its pipeline back straight away
      this->on_stream_end();
    } else {
      ESP_LOGW(TAG, "Cannot handle command: Sendspin is disabled");
    }
    return;
  }
  switch (command) {
    case media_source::MediaSourceCommand::STOP: {
      if (!this->pending_start_) {
        // Ignore stop commands if we have a pending start, since the orchestrator may send a stop command before
        // play_uri
        ESP_LOGD(TAG, "Received STOP command, leaving the Sendspin group");
        this->parent_->leave_group();
      }
      // Always release the pipeline. leave_group() does not change state, and
      // it no-ops when the group is idle/paused, which otherwise leaves this
      // source PLAYING and blocks A2DP forever.
      this->on_stream_end();
      break;
    }
    case media_source::MediaSourceCommand::PLAY:  // NOLINT(bugprone-branch-clone)
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::PLAY, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::PAUSE:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::PAUSE, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::NEXT:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::NEXT, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::PREVIOUS:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::PREVIOUS, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::REPEAT_ALL:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::REPEAT_ALL, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::REPEAT_ONE:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::REPEAT_ONE, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::REPEAT_OFF:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::REPEAT_OFF, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::SHUFFLE:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::SHUFFLE, std::nullopt, std::nullopt);
      break;
    case media_source::MediaSourceCommand::UNSHUFFLE:
      this->parent_->send_client_command(sendspin::SendspinControllerCommand::UNSHUFFLE, std::nullopt, std::nullopt);
      break;
    default:
      break;
  }
}

// THREAD CONTEXT: Main loop. The speaker_source master volume is independent for Bluetooth.
// Sendspin volume/mute is kept locally and applied on the player's PCM output.

// THREAD CONTEXT: Speaker playback callback thread (forwarded from the speaker).
// PlayerRole::notify_audio_played() is documented as thread-safe for this use.
void SendspinMediaSource::notify_audio_played(uint32_t frames, int64_t timestamp) {
  if (this->player_role_) {
    this->player_role_->notify_audio_played(frames, timestamp);
  }
}

// --- Sendspin PlayerRoleListener overrides ---

// THREAD CONTEXT: Sendspin sync task background thread. May block up to timeout_ms.
size_t SendspinMediaSource::on_audio_output(std::span<const uint8_t> pcm, const sendspin::AudioFormat &format,
                                            uint32_t timeout_ms) {
  if (!this->has_listener() || (this->get_state() != media_source::MediaSourceState::PLAYING)) {
    vTaskDelay(pdMS_TO_TICKS(timeout_ms));
    return 0;
  }

  audio::AudioStreamInfo stream_info(format.bits_per_sample, format.channels, format.sample_rate);
  float gain = this->cached_muted_ ? 0.0f : this->cached_volume_;
  if (gain >= 0.999f) {
    return this->write_output(pcm.data(), pcm.size(), timeout_ms, stream_info);
  }

  const size_t sample_bytes = format.bits_per_sample / 8;
  if (sample_bytes == 0) {
    return this->write_output(pcm.data(), pcm.size(), timeout_ms, stream_info);
  }

  // Scale in a fixed member buffer; allocating or using a large stack buffer
  // during audio output can fail under memory pressure and abort the sync task.
  const uint8_t *src = pcm.data();
  size_t remaining = pcm.size();
  size_t written_total = 0;
  while (remaining > 0) {
    size_t chunk = remaining < sizeof(this->gain_buffer_) ? remaining : sizeof(this->gain_buffer_);
    if (chunk < remaining) {
      chunk -= chunk % sample_bytes;
      if (chunk == 0) {
        break;
      }
    }
    memcpy(this->gain_buffer_, src, chunk);
    apply_gain(this->gain_buffer_, chunk, format.bits_per_sample, gain);
    size_t written = this->write_output(this->gain_buffer_, chunk, timeout_ms, stream_info);
    written_total += written;
    if (written < chunk) {
      break;
    }
    src += chunk;
    remaining -= chunk;
  }
  return written_total;
}

// THREAD CONTEXT: Main loop (PlayerRoleListener lifecycle callback)
void SendspinMediaSource::on_stream_start() {
  this->stream_active_ = true;
  // A stream/start for a stream already playing only changes its format, which each audio write carries
  if (this->get_state() != media_source::MediaSourceState::IDLE) {
    return;
  }
  if (!this->pending_start_) {
    // Dedup rapid on_stream_start() calls
    this->pending_start_ = true;
    this->pending_start_ms_ = millis();
    // Request the orchestrator to start this source
    this->request_play_uri_("sendspin://current");
  }
}

// THREAD CONTEXT: Main loop (PlayerRoleListener lifecycle callback)
void SendspinMediaSource::on_stream_end() {
  this->stream_active_ = false;
  this->pending_start_ = false;
  if (this->get_state() != media_source::MediaSourceState::IDLE) {
    // Only set to IDLE if we were previously in a non-IDLE state, to avoid duplicate state changes
    this->set_state_(media_source::MediaSourceState::IDLE);
  }
}

// THREAD CONTEXT: Main loop (PlayerRoleListener callback)
void SendspinMediaSource::on_volume_changed(uint8_t volume) {
  this->cached_volume_ = volume / 100.0f;
  uint8_t state = static_cast<uint8_t>(volume) | (this->cached_muted_ ? 0x80 : 0);
  auto pref = global_preferences->make_preference<uint8_t>(volume_pref_key());
  pref.save(&state);
}

// THREAD CONTEXT: Main loop (PlayerRoleListener callback)
void SendspinMediaSource::on_mute_changed(bool muted) {
  this->cached_muted_ = muted;
  uint8_t state = static_cast<uint8_t>(std::roundf(this->cached_volume_ * 100.0f)) | (muted ? 0x80 : 0);
  auto pref = global_preferences->make_preference<uint8_t>(volume_pref_key());
  pref.save(&state);
}

}  // namespace esphome::sendspin_

#endif  // USE_ESP_IDF && USE_SENDSPIN_PLAYER && USE_SENDSPIN_CONTROLLER
