#include "speaker.h"

#ifdef USE_ESP32

#include <cmath>
#include <cstring>

#include <esp_attr.h>
#include <esp_timer.h>

#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

namespace esphome::hires_i2s {

static const char *const TAG = "hires_i2s.speaker";

// Befehle: von start()/stop()/finish() aus beliebigen Tasks gesetzt.
static constexpr EventBits_t COMMAND_START = 1 << 0;
static constexpr EventBits_t COMMAND_STOP = 1 << 1;
static constexpr EventBits_t COMMAND_FINISH = 1 << 2;
// Status: vom Audio-Task gesetzt, von loop() ausgewertet.
static constexpr EventBits_t TASK_RUNNING = 1 << 3;
static constexpr EventBits_t TASK_STOPPED = 1 << 4;
static constexpr EventBits_t TASK_I2S_ERROR = 1 << 5;
static constexpr EventBits_t ALL_BITS = (1 << 6) - 1;

static constexpr uint8_t OUTPUT_CHANNELS = 2;
// Ein Schreibvorgang = genau ein DMA-Puffer. 480 Frames x 2 Kanäle x 4 Bytes = 3840 Bytes liegen unter dem
// ESP-IDF-Limit von 4092 Bytes pro DMA-Deskriptor.
static constexpr size_t FRAMES_PER_CHUNK = 480;
// 6 DMA-Puffer = 2880 Frames Hardware-Puffer: 30 ms bei 96 kHz, 65 ms bei 44,1 kHz.
static constexpr size_t DMA_BUFFER_COUNT = 6;
// Kapazität der Lockstep-Queues. Doppelte Reserve, damit ein kurz hängender Task keine ISR-Events verliert.
static constexpr size_t LOCKSTEP_QUEUE_LENGTH = DMA_BUFFER_COUNT * 2;
static constexpr size_t MAX_INPUT_BYTES_PER_FRAME = 4 * OUTPUT_CHANNELS;  // 32 Bit stereo
// Ungünstigster Fall für den Ringpuffer: 96 kHz x 8 Bytes/Frame = 768 Bytes pro Millisekunde.
static constexpr size_t MAX_BYTES_PER_MS = 96 * MAX_INPUT_BYTES_PER_FRAME;

static constexpr uint32_t UNITY_GAIN = 1 << 16;  // Q16
static constexpr float VOLUME_MIN_DB = -49.0f;   // gleiche Kurve wie i2s_audio
// Darunter gilt die Lautstärke als 0. Media Player hinterlassen beim Herunterregeln oft einen Rest knapp über 0.
// Eigene Konstante statt speaker::Speaker::is_silent_(), das es erst ab ESPHome 2026.10 gibt.
static constexpr float SILENT_VOLUME = 0.001f;

static constexpr TickType_t WRITE_TIMEOUT = pdMS_TO_TICKS(100);
static constexpr uint32_t TASK_STACK_SIZE = 4096;
static constexpr UBaseType_t TASK_PRIORITY = 19;

// Legt interleaved Little-Endian-PCM linksbündig in int32 ab und macht daraus immer Stereo.
// Linksbündig heißt: Das MSB jedes Samples steht auf Bit 31. 16/24/32-Bit-Quellen teilen sich damit eine Skala,
// die Originalbits bleiben unverändert und die unteren Bits sind 0 (keine Rundung, kein Dither).
static void to_int32_stereo(const uint8_t *in, uint8_t bytes_per_sample, uint8_t channels, int32_t *out,
                            size_t frames) {
  const size_t samples = frames * channels;
  // switch außerhalb der Schleifen, damit die inneren Schleifen verzweigungsfrei bleiben.
  switch (bytes_per_sample) {
    case 2:
      for (size_t i = 0; i < samples; i++, in += 2)
        out[i] = static_cast<int32_t>(uint32_t{in[0]} << 16 | uint32_t{in[1]} << 24);
      break;
    case 3:
      for (size_t i = 0; i < samples; i++, in += 3)
        out[i] = static_cast<int32_t>(uint32_t{in[0]} << 8 | uint32_t{in[1]} << 16 | uint32_t{in[2]} << 24);
      break;
    default:  // 32 Bit liegen bereits im Zielformat vor (der ESP32-S3 ist Little-Endian)
      std::memcpy(out, in, samples * sizeof(int32_t));
      break;
  }
  if (channels == 1) {
    // Mono auf beide Kanäle, rückwärts und in place: Die Ziele 2f und 2f+1 liegen für f > 0 immer hinter der
    // Quelle f, deshalb wird kein Sample überschrieben, bevor es kopiert ist.
    for (size_t f = frames; f-- > 0;) {
      out[2 * f + 1] = out[f];
      out[2 * f] = out[f];
    }
  }
}

// Lautstärke auf int32-Stereo-Frames, gerampt von from_q16 nach to_q16 über die übergebenen Frames (~10 ms),
// damit Sprünge vom Music-Assistant-Regler nicht knacken.
//
// Warum int32 x Q16 mit int64-Zwischenergebnis und nicht float32: Ein float32 hat nur 24 Bit Mantisse und würde
// 32-Bit-Samples beim Multiplizieren runden. Das int64-Produkt ist exakt, erst das Ergebnis wird auf 32 Bit gekürzt.
// Weil das Signal vorher linksbündig in 32 Bit liegt, hat eine 16-Bit-Quelle 16 Bit Reserve (96 dB) und eine
// 24-Bit-Quelle 8 Bit (48 dB): Bei 20 % Lautstärke (-39 dB) geht von der Quelle kein einziges Bit verloren.
static void apply_gain(int32_t *samples, size_t frames, uint32_t from_q16, uint32_t to_q16) {
  if (from_q16 == UNITY_GAIN && to_q16 == UNITY_GAIN)
    return;  // 0 dB: Samples unverändert, bit-perfekt

  // Gain in Q32 (Q16-Wert mal 2^16), damit die Schrittweite pro Frame auch bei langsamen Rampen nicht 0 wird.
  const int64_t step_q32 = (int64_t{to_q16} - int64_t{from_q16}) * 65536 / static_cast<int64_t>(frames);
  int64_t gain_q32 = int64_t{from_q16} * 65536;
  for (size_t f = 0; f < frames; f++) {
    gain_q32 += step_q32;
    const int64_t gain_q16 = gain_q32 >> 16;
    for (uint8_t ch = 0; ch < OUTPUT_CHANNELS; ch++, samples++) {
      // 31 Bit Sample x 17 Bit Gain passen in int64. Gain <= 1, also kein Überlauf und kein Clipping.
      *samples = static_cast<int32_t>((int64_t{*samples} * gain_q16) >> 16);
    }
  }
}

// 24-Bit-Ausgabe: Der S3-Treiber erwartet 3 dicht gepackte Bytes pro Sample. Übernommen werden die oberen 3 Bytes
// jedes int32 (Bits 8..31). In place ist sicher, weil Schreibindex 3i+k immer vor Leseindex 4i+k+1 liegt.
static void pack_int24(int32_t *samples, size_t count) {
  auto *bytes = reinterpret_cast<uint8_t *>(samples);
  for (size_t i = 0; i < count; i++) {
    bytes[3 * i] = bytes[4 * i + 1];
    bytes[3 * i + 1] = bytes[4 * i + 2];
    bytes[3 * i + 2] = bytes[4 * i + 3];
  }
}

void HiResI2SSpeaker::setup() {
  this->event_group_ = xEventGroupCreate();
  this->sent_queue_ = xQueueCreate(LOCKSTEP_QUEUE_LENGTH, sizeof(int64_t));
  this->record_queue_ = xQueueCreate(LOCKSTEP_QUEUE_LENGTH, sizeof(uint32_t));

  // Großer Jitter-Puffer im PSRAM: EXTERNAL_FIRST legt ihn in den 8 MB Octal-PSRAM und nutzt internen RAM nur, wenn
  // kein PSRAM da ist. Die Größe deckt den ungünstigsten Fall ab (96 kHz / 32 Bit / stereo), bei 1000 ms also 768 kB.
  this->ring_buffer_ = ring_buffer::RingBuffer::create(this->buffer_duration_ms_ * MAX_BYTES_PER_MS);

  // Die kleinen Arbeitspuffer liegen dagegen im internen RAM: Sie werden pro DMA-Puffer mehrfach komplett gelesen und
  // beschrieben, und PSRAM ist über den Cache eingeblendet und dafür deutlich langsamer.
  RAMAllocator<uint8_t> byte_allocator(RAMAllocator<uint8_t>::ALLOC_INTERNAL);
  RAMAllocator<int32_t> sample_allocator(RAMAllocator<int32_t>::ALLOC_INTERNAL);
  this->in_buf_ = byte_allocator.allocate(FRAMES_PER_CHUNK * MAX_INPUT_BYTES_PER_FRAME);
  this->out_buf_ = sample_allocator.allocate(FRAMES_PER_CHUNK * OUTPUT_CHANNELS);

  if (this->event_group_ == nullptr || this->sent_queue_ == nullptr || this->record_queue_ == nullptr ||
      this->ring_buffer_ == nullptr || this->in_buf_ == nullptr || this->out_buf_ == nullptr ||
      xTaskCreate(audio_task, "hires_i2s", TASK_STACK_SIZE, this, TASK_PRIORITY, &this->task_handle_) != pdPASS) {
    ESP_LOGE(TAG, "Allocation failed");
    this->mark_failed();
    return;
  }

  this->update_gain_();
}

void HiResI2SSpeaker::dump_config() {
  ESP_LOGCONFIG(TAG,
                "HiRes I2S Speaker:\n"
                "  BCLK: GPIO%d, LRCLK: GPIO%d, DOUT: GPIO%d\n"
                "  Output: %u-bit data in 32-bit slots\n"
                "  Buffer: %" PRIu32 " ms",
                this->bclk_pin_, this->lrclk_pin_, this->dout_pin_, this->bits_per_sample_, this->buffer_duration_ms_);
}

void HiResI2SSpeaker::loop() {
  const EventBits_t bits = xEventGroupGetBits(this->event_group_);

  // stop()/finish() im gestoppten Zustand verwirft einen noch nicht ausgeführten Start.
  if ((bits & (COMMAND_STOP | COMMAND_FINISH)) && this->state_ == speaker::STATE_STOPPED) {
    xEventGroupClearBits(this->event_group_, COMMAND_START | COMMAND_STOP | COMMAND_FINISH);
    return;
  }

  if ((bits & COMMAND_START) && this->state_ == speaker::STATE_STOPPED) {
    xEventGroupClearBits(this->event_group_, COMMAND_START);
    this->state_ = speaker::STATE_STARTING;
    xTaskNotifyGive(this->task_handle_);
  }

  if (bits & TASK_RUNNING) {
    xEventGroupClearBits(this->event_group_, TASK_RUNNING);
    this->state_ = speaker::STATE_RUNNING;
  }

  if (bits & TASK_STOPPED) {
    if (bits & TASK_I2S_ERROR) {
      ESP_LOGE(TAG, "I2S channel failed to start, retrying in 1 s");
      this->status_momentary_error("i2s", 1000);
    }
    if (this->desync_.exchange(false)) {
      ESP_LOGW(TAG, "Audio task fell behind the DMA buffers, playback timestamps were lost; restarting");
    }
    // Übrige Befehle galten der beendeten Session. Eine neue startet play() bzw. start().
    xEventGroupClearBits(this->event_group_, ALL_BITS);
    this->state_ = speaker::STATE_STOPPED;
  }
}

size_t HiResI2SSpeaker::play(const uint8_t *data, size_t length, TickType_t ticks_to_wait) {
  if (this->is_failed())
    return 0;

  // Nur schreiben, wenn die laufende Session genau dieses Format spielt. Nach einem Formatwechsel verwirft der Task den
  // Ringpuffer. Ein halber Frame, der davor hineingeschrieben wurde, würde sonst den ganzen neuen Stream verschieben.
  if (this->state_ != speaker::STATE_RUNNING || this->session_info_ != this->audio_stream_info_) {
    this->start();
    vTaskDelay(ticks_to_wait);
    return 0;
  }

  // Ohne Überschreiben: Ist der Puffer voll, wartet der Aufrufer (Decoder / Sendspin) und bekommt so Gegendruck.
  const size_t written = this->ring_buffer_->write_without_replacement(data, length, ticks_to_wait);
  if (written > 0) {
    // Neues Audio hebt ein ausstehendes finish() auf, z. B. wenn Sendspin direkt den nächsten Titel liefert.
    xEventGroupClearBits(this->event_group_, COMMAND_FINISH);
  }
  return written;
}

void HiResI2SSpeaker::start() {
  if (this->is_failed() || this->status_has_error() || this->state_ != speaker::STATE_STOPPED)
    return;
  xEventGroupSetBits(this->event_group_, COMMAND_START);
}

void HiResI2SSpeaker::stop() {
  if (!this->is_failed())
    xEventGroupSetBits(this->event_group_, COMMAND_STOP);
}

void HiResI2SSpeaker::finish() {
  if (!this->is_failed())
    xEventGroupSetBits(this->event_group_, COMMAND_FINISH);
}

bool HiResI2SSpeaker::has_buffered_data() const {
  return this->ring_buffer_ != nullptr && this->ring_buffer_->available() > 0;
}

// Aufrufkette bei Music Assistant: Sendspin on_volume_changed -> speaker_source media_player -> hier.
void HiResI2SSpeaker::set_volume(float volume) {
  speaker::Speaker::set_volume(volume);
  this->update_gain_();
}

void HiResI2SSpeaker::set_mute_state(bool mute_state) {
  speaker::Speaker::set_mute_state(mute_state);
  this->update_gain_();
}

void HiResI2SSpeaker::update_gain_() {
#ifdef USE_AUDIO_DAC
  if (this->audio_dac_ != nullptr) {
    this->gain_q16_ = UNITY_GAIN;  // Lautstärke regelt der DAC in Hardware
    return;
  }
#endif
  if (this->mute_state_ || this->volume_ < SILENT_VOLUME) {
    this->gain_q16_ = 0;
  } else if (this->volume_ >= 1.0f) {
    this->gain_q16_ = UNITY_GAIN;
  } else {
    // Regler 0..1 linear auf -49..0 dB
    const float db = VOLUME_MIN_DB * (1.0f - this->volume_);
    this->gain_q16_ = static_cast<uint32_t>(std::pow(10.0f, db / 20.0f) * UNITY_GAIN);
  }
}

bool IRAM_ATTR HiResI2SSpeaker::on_sent_isr(i2s_chan_handle_t handle, i2s_event_data_t *event, void *user_ctx) {
  // Ein DMA-Puffer ist komplett ausgespielt. Zeitpunkt sofort nehmen, bevor irgendetwas anderes Zeit kostet.
  const int64_t now = esp_timer_get_time();
  auto *self = static_cast<HiResI2SSpeaker *>(user_ctx);
  BaseType_t woken = pdFALSE;
  if (xQueueSendToBackFromISR(self->sent_queue_, &now, &woken) != pdTRUE) {
    // Event verloren: Die 1:1-Zuordnung zu den Schreibvorgängen stimmt nicht mehr, der Task startet neu.
    self->desync_ = true;
  }
  return woken == pdTRUE;
}

size_t HiResI2SSpeaker::start_i2s_(uint32_t sample_rate) {
  i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
  chan_cfg.dma_desc_num = DMA_BUFFER_COUNT;
  chan_cfg.dma_frame_num = FRAMES_PER_CHUNK;
  // Falls der Task doch einmal zu spät kommt: Stille statt Wiederholung des letzten Puffers.
  chan_cfg.auto_clear = true;

  if (i2s_new_channel(&chan_cfg, &this->tx_handle_, nullptr) != ESP_OK)
    return 0;

  const size_t bytes_per_sample = this->bits_per_sample_ / 8;
  const size_t dma_bytes = FRAMES_PER_CHUNK * OUTPUT_CHANNELS * bytes_per_sample;

  i2s_std_config_t std_cfg = {
      // Die Sample-Rate kommt aus dem Stream: Der Bus wird pro Session auf 44,1/48/88,2/96 kHz getaktet, kein
      // Resampling.
      .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(sample_rate),
      .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
          bytes_per_sample == 3 ? I2S_DATA_BIT_WIDTH_24BIT : I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
      .gpio_cfg =
          {
              // PCM5102A: SCK auf GND, der DAC gewinnt seinen Systemtakt per PLL aus BCK. MCLK wird nicht gebraucht.
              .mclk = I2S_GPIO_UNUSED,
              .bclk = this->bclk_pin_,
              .ws = this->lrclk_pin_,
              .dout = this->dout_pin_,
              .din = I2S_GPIO_UNUSED,
              .invert_flags = {.mclk_inv = false, .bclk_inv = false, .ws_inv = false},
          },
  };
  // Fester 32-Bit-Slot, also BCK = 64 x fs. Darauf lockt der PCM5102A bei allen Raten, und 24-Bit-Daten brauchen so
  // kein durch 3 teilbares MCLK-Vielfaches.
  std_cfg.slot_cfg.slot_bit_width = I2S_SLOT_BIT_WIDTH_32BIT;

  esp_err_t err = i2s_channel_init_std_mode(this->tx_handle_, &std_cfg);

  // Der Lockstep verlangt, dass jeder Schreibvorgang genau einen DMA-Puffer füllt. Deshalb die tatsächlich angelegte
  // Größe prüfen, statt sie nur anzunehmen.
  i2s_chan_info_t chan_info;
  if (err == ESP_OK && (i2s_channel_get_info(this->tx_handle_, &chan_info) != ESP_OK ||
                        chan_info.total_dma_buf_size != dma_bytes * DMA_BUFFER_COUNT)) {
    err = ESP_ERR_INVALID_SIZE;
  }

  if (err == ESP_OK) {
    xQueueReset(this->sent_queue_);
    xQueueReset(this->record_queue_);
    this->desync_ = false;

    // Alle DMA-Puffer mit Stille vorladen und für jeden einen Eintrag "0 echte Frames" hinterlegen. Damit hat jedes
    // on_sent-Event ab dem ersten ausgespielten Puffer seinen passenden Eintrag.
    std::memset(this->out_buf_, 0, dma_bytes);
    constexpr uint32_t no_real_frames = 0;
    for (size_t i = 0; i < DMA_BUFFER_COUNT && err == ESP_OK; i++) {
      size_t loaded = 0;
      if (i2s_channel_preload_data(this->tx_handle_, this->out_buf_, dma_bytes, &loaded) != ESP_OK ||
          loaded != dma_bytes || xQueueSend(this->record_queue_, &no_real_frames, 0) != pdTRUE) {
        err = ESP_FAIL;
      }
    }
  }

  if (err == ESP_OK) {
    // Callback vor dem Aktivieren registrieren, damit schon der erste ausgespielte Puffer ein Event erzeugt.
    const i2s_event_callbacks_t callbacks = {.on_sent = on_sent_isr};
    err = i2s_channel_register_event_callback(this->tx_handle_, &callbacks, this);
  }
  if (err == ESP_OK)
    err = i2s_channel_enable(this->tx_handle_);

  if (err != ESP_OK) {
    i2s_del_channel(this->tx_handle_);
    this->tx_handle_ = nullptr;
    return 0;
  }
  return dma_bytes;
}

void HiResI2SSpeaker::stop_i2s_() {
  i2s_channel_disable(this->tx_handle_);
  i2s_del_channel(this->tx_handle_);
  this->tx_handle_ = nullptr;
}

void HiResI2SSpeaker::audio_task(void *params) { static_cast<HiResI2SSpeaker *>(params)->run_audio_task_(); }

void HiResI2SSpeaker::run_audio_task_() {
  while (true) {
    // Schlafen, bis loop() eine Wiedergabe startet.
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);

    // Format für diese Session festhalten. Ändert es sich, endet die Session und play() startet eine neue.
    const audio::AudioStreamInfo info = this->audio_stream_info_;
    this->session_info_ = info;
    const size_t dma_bytes = this->start_i2s_(info.get_sample_rate());
    if (dma_bytes == 0) {
      xEventGroupSetBits(this->event_group_, TASK_STOPPED | TASK_I2S_ERROR);
      continue;
    }
    xEventGroupSetBits(this->event_group_, TASK_RUNNING);

    const uint8_t in_bytes_per_sample = info.get_bits_per_sample() / 8;
    const uint8_t in_channels = info.get_channels();
    const size_t in_bytes_per_frame = size_t{in_bytes_per_sample} * in_channels;
    const size_t out_bytes_per_sample = this->bits_per_sample_ / 8;
    // Höchstens eine halbe DMA-Pufferdauer auf Daten warten, damit der Task nie hinter die ISR zurückfällt.
    const TickType_t read_wait = pdMS_TO_TICKS(FRAMES_PER_CHUNK * 1000 / info.get_sample_rate() / 2);

    size_t carry = 0;                     // Bytes eines unvollständigen Frames aus dem letzten Lesevorgang
    uint32_t pending_real_buffers = 0;    // geschriebene DMA-Puffer mit echtem Audio, noch nicht ausgespielt
    uint32_t gain_q16 = this->gain_q16_;  // neue Session: ohne Rampe mit der aktuellen Lautstärke beginnen

    while (true) {
      const EventBits_t bits = xEventGroupGetBits(this->event_group_);
      if ((bits & COMMAND_STOP) || this->desync_ || this->audio_stream_info_ != info)
        break;

      // A) Ausgespielte DMA-Puffer quittieren: jedes ISR-Event gehört zum ältesten Schreibvorgang.
      int64_t sent_us;
      while (xQueueReceive(this->sent_queue_, &sent_us, 0) == pdTRUE) {
        uint32_t real_frames;
        if (xQueueReceive(this->record_queue_, &real_frames, 0) != pdTRUE) {
          this->desync_ = true;
          break;
        }
        if (real_frames > 0) {
          pending_real_buffers--;
          // Echtes Audio steht am Pufferanfang, die Stille dahinter. Es war also um die Dauer der Stille früher fertig.
          // Sendspin rechnet mit diesem Zeitpunkt seine Synchronisation.
          this->audio_output_callback_.call(real_frames,
                                            sent_us - info.frames_to_microseconds(FRAMES_PER_CHUNK - real_frames));
        }
      }
      if (this->desync_)
        break;

      // finish(): erst beenden, wenn der Ringpuffer leer ist und alles Geschriebene wirklich ausgespielt wurde.
      if ((bits & COMMAND_FINISH) && pending_real_buffers == 0 && this->ring_buffer_->available() == 0)
        break;

      // B) Einen DMA-Puffer mit echtem Audio füllen. Nur der erste Lesevorgang darf warten, damit der Takt nie reißt.
      size_t frames_filled = 0;
      TickType_t wait = read_wait;
      while (!this->paused_ && frames_filled < FRAMES_PER_CHUNK) {
        // read() liefert an der Umlaufgrenze des Ringpuffers auch halbe Frames. Der Rest bleibt als carry am
        // Pufferanfang und wird beim nächsten Mal ergänzt, damit Bytes und Kanäle nie verrutschen.
        const size_t want = (FRAMES_PER_CHUNK - frames_filled) * in_bytes_per_frame - carry;
        const size_t bytes = carry + this->ring_buffer_->read(this->in_buf_ + carry, want, wait);
        wait = 0;
        const size_t frames = bytes / in_bytes_per_frame;
        carry = bytes - frames * in_bytes_per_frame;
        if (frames == 0)
          break;

        to_int32_stereo(this->in_buf_, in_bytes_per_sample, in_channels,
                        this->out_buf_ + frames_filled * OUTPUT_CHANNELS, frames);
        if (carry > 0)
          std::memmove(this->in_buf_, this->in_buf_ + frames * in_bytes_per_frame, carry);
        frames_filled += frames;
      }

      // C) Rest mit Stille auffüllen, Lautstärke anwenden, bei 24-Bit-Ausgabe packen.
      std::memset(this->out_buf_ + frames_filled * OUTPUT_CHANNELS, 0,
                  (FRAMES_PER_CHUNK - frames_filled) * OUTPUT_CHANNELS * sizeof(int32_t));
      if (frames_filled > 0) {
        const uint32_t target_q16 = this->gain_q16_.load(std::memory_order_relaxed);
        apply_gain(this->out_buf_, frames_filled, gain_q16, target_q16);
        gain_q16 = target_q16;
      }
      if (out_bytes_per_sample == 3)
        pack_int24(this->out_buf_, FRAMES_PER_CHUNK * OUTPUT_CHANNELS);

      // D) Genau einen DMA-Puffer übergeben. Der Aufruf blockiert, bis einer frei ist, und gibt so den Takt vor.
      size_t written = 0;
      i2s_channel_write(this->tx_handle_, this->out_buf_, dma_bytes, &written, WRITE_TIMEOUT);
      const uint32_t real_frames = frames_filled;
      if (written != dma_bytes || xQueueSend(this->record_queue_, &real_frames, 0) != pdTRUE) {
        this->desync_ = true;
        break;
      }
      if (real_frames > 0)
        pending_real_buffers++;
    }

    this->stop_i2s_();
    // Rest verwerfen: Nach stop() gehört er zum alten Stream, nach einem Formatwechsel wäre er falsch interpretiert.
    this->ring_buffer_->reset();
    xEventGroupSetBits(this->event_group_, TASK_STOPPED);
  }
}

}  // namespace esphome::hires_i2s

#endif  // USE_ESP32
