#pragma once

#ifdef USE_ESP32

#include <atomic>
#include <memory>

#include <driver/i2s_std.h>
#include <freertos/FreeRTOS.h>
#include <freertos/event_groups.h>
#include <freertos/queue.h>
#include <freertos/task.h>

#include "esphome/components/audio/audio.h"
#include "esphome/components/ring_buffer/ring_buffer.h"
#include "esphome/components/speaker/speaker.h"
#include "esphome/core/component.h"

namespace esphome::hires_i2s {

/// Speaker für I2S-DACs wie den PCM5102A, der nie auf 16 Bit reduziert.
///
/// Datenfluss:
///   play() ──► Ringpuffer (PSRAM, Rohbytes im Eingangsformat)
///          ──► Audio-Task: Frames lesen ─► int32 linksbündig ─► Lautstärke (int32/int64) ─► i2s_channel_write()
///
/// Lautstärke: set_volume() kommt von jedem Media Player, bei speaker_source also auch von Music Assistant über
/// Sendspin. Sie wird erst NACH dem Verbreitern auf 32 Bit angewendet, so bleibt die Bit-Tiefe der Quelle erhalten.
///
/// Zeitstempel: Sendspin synchronisiert über audio_output_callback_. Der Task schreibt deshalb pro Durchlauf genau
/// einen DMA-Puffer und merkt sich, wie viele echte Frames darin stecken. Die on_sent-ISR liefert den Zeitpunkt, zu
/// dem dieser Puffer ausgespielt war (Lockstep wie in i2s_audio).
class HiResI2SSpeaker : public Component, public speaker::Speaker {
 public:
  void setup() override;
  void loop() override;
  void dump_config() override;

  void set_bclk_pin(uint8_t pin) { this->bclk_pin_ = static_cast<gpio_num_t>(pin); }
  void set_lrclk_pin(uint8_t pin) { this->lrclk_pin_ = static_cast<gpio_num_t>(pin); }
  void set_dout_pin(uint8_t pin) { this->dout_pin_ = static_cast<gpio_num_t>(pin); }
  void set_bits_per_sample(uint8_t bits) { this->bits_per_sample_ = bits; }
  void set_buffer_duration(uint32_t ms) { this->buffer_duration_ms_ = ms; }

  size_t play(const uint8_t *data, size_t length) override { return this->play(data, length, 0); }
  size_t play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) override;

  void start() override;
  void stop() override;
  void finish() override;
  bool has_buffered_data() const override;

  void set_pause_state(bool pause_state) override { this->paused_ = pause_state; }
  bool get_pause_state() const override { return this->paused_; }

  void set_volume(float volume) override;
  void set_mute_state(bool mute_state) override;

 protected:
  static void audio_task(void *params);
  static bool on_sent_isr(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx);
  void run_audio_task_();
  /// Öffnet den Kanal, lädt alle DMA-Puffer mit Stille vor und startet ihn. Liefert Bytes pro DMA-Puffer, 0 bei Fehler.
  size_t start_i2s_(uint32_t sample_rate);
  void stop_i2s_();
  void update_gain_();

  gpio_num_t bclk_pin_{GPIO_NUM_NC};
  gpio_num_t lrclk_pin_{GPIO_NUM_NC};
  gpio_num_t dout_pin_{GPIO_NUM_NC};
  uint8_t bits_per_sample_{32};
  uint32_t buffer_duration_ms_{1000};

  std::unique_ptr<ring_buffer::RingBuffer> ring_buffer_;
  EventGroupHandle_t event_group_{nullptr};
  TaskHandle_t task_handle_{nullptr};
  i2s_chan_handle_t tx_handle_{nullptr};  // gehört dem Audio-Task
  audio::AudioStreamInfo session_info_;   // Format der laufenden Session, nur vom Audio-Task geschrieben

  // Lockstep: ISR -> Zeitstempel je ausgespieltem DMA-Puffer, Task -> echte Frames je geschriebenem DMA-Puffer.
  QueueHandle_t sent_queue_{nullptr};
  QueueHandle_t record_queue_{nullptr};
  std::atomic<bool> desync_{false};

  // Arbeitspuffer für genau einen DMA-Puffer, einmalig im internen RAM angelegt (siehe setup()).
  uint8_t *in_buf_{nullptr};
  int32_t *out_buf_{nullptr};

  // Vom Main-Loop geschrieben, vom Audio-Task pro DMA-Puffer gelesen.
  std::atomic<uint32_t> gain_q16_{1 << 16};  // Q16: 65536 = 0 dB
  std::atomic<bool> paused_{false};
};

}  // namespace esphome::hires_i2s

#endif  // USE_ESP32
