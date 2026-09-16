# hires_i2s: Integrationsanleitung für KI-Assistenten

Diese Datei richtet sich an KI-Assistenten, die `hires_i2s` in die ESPHome-Konfiguration eines Nutzers einbauen oder
den Code ändern sollen. Sie ist so geschrieben, dass sie ohne weiteren Kontext ausreicht. Eine vollständige, kompilierte
Konfiguration liegt in [`example.yaml`](example.yaml).

## Was die Komponente ist

`hires_i2s` ist eine ESPHome-**Speaker-Plattform** (`speaker:` → `platform: hires_i2s`) für I2S-DACs wie den
**PCM5102A** auf dem **ESP32-S3** (ESP-IDF). Sie ersetzt `platform: i2s_audio` für Hi-Res-Wiedergabe:

- nimmt 16/24/32-Bit-PCM mono/stereo mit 16 bis 96 kHz an,
- verbreitert jedes Sample linksbündig auf `int32` und rechnet **danach** die Lautstärke (int32 × Q16, int64-Zwischenwert),
  sodass bei leiser Wiedergabe keine Bits der Quelle verloren gehen; bei 100 % ist die Ausgabe bit-perfekt,
- taktet den I2S-Bus auf die Sample-Rate des Streams (kein Resampling auf dem ESP),
- gibt 24- oder 32-Bit-Daten in 32-Bit-Slots aus (BCK = 64 × fs),
- puffert im PSRAM (Ringpuffer), rechnet im internen RAM,
- liefert ISR-genaue Abspiel-Zeitstempel, die **Sendspin** (Music Assistant) für die Synchronisation braucht,
- kann Sendspin optional **24 Bit** bei Music Assistant anmelden lassen (`sendspin_bit_depth: 24`).

Getesteter Stand: kompiliert für ESP32-S3 mit ESPHome **2026.8.2** und **2026.10.0-dev**. **Noch nicht auf Hardware
getestet.** Versionsunterschiede stehen unter [Kompatibilität](#kompatibilität).

## Entscheidung: passt die Komponente?

| Situation | Empfehlung |
|---|---|
| ESP32-S3/ESP32 mit ESP-IDF, externer I2S-DAC ohne I2C-Steuerung (PCM5102A, PCM5100, ES9023, …) | `hires_i2s` |
| Wiedergabe über Music Assistant / Sendspin | `hires_i2s` + `speaker_source` (Weg A unten) |
| DAC braucht MCLK (z. B. ES8388, WM8960) oder I2S-Mikrofon am selben Bus | **nicht** `hires_i2s`, sondern `i2s_audio` |
| Arduino-Framework, ESP8266, RP2040 | nicht unterstützt (nur ESP-IDF auf ESP32) |
| Nur Home-Assistant-TTS/Durchsagen | funktioniert, bringt aber keinen Hi-Res-Vorteil (HA liefert 16 Bit) |

## Integration Schritt für Schritt

### 1. Komponente einbinden

```yaml
external_components:
  - source: github://UnlegitWolfHD/esphome@hires-i2s
    components: [hires_i2s]
    refresh: 1h
```

`components: [hires_i2s]` ist Pflicht: Die Quelle ist ein ESPHome-Fork, ohne die Liste verweigert ESPHome den Import.

ESPHome klont dafür den ganzen Fork (rund 9000 Dateien) nach `<Konfigurationsordner>/.esphome/external_components/`.
Unter Windows mit deaktivierten langen Pfaden scheitert das in tief verschachtelten Ordnern mit `Filename too long`.
Dann den Konfigurationsordner kurz halten (z. B. `D:\esphome-config`). Im Home-Assistant-Add-on (Linux) tritt das nicht auf.

### 2. Plattform und PSRAM

```yaml
esp32:
  board: esp32-s3-devkitc-1
  variant: esp32s3
  flash_size: 16MB        # an das Modul anpassen (N16R8 = 16 MB Flash, 8 MB PSRAM)
  framework:
    type: esp-idf         # Pflicht

psram:
  mode: octal             # N16R8/N8R8: octal; Module mit Quad-PSRAM (z. B. N8R2): quad
  speed: 80MHz
```

Ohne PSRAM läuft die Komponente auch, legt den Ringpuffer (bis 768 kB bei 1000 ms) dann aber im internen RAM an. Dann
`buffer_duration` auf 200ms bis 300ms senken, sonst schlägt das Setup mit `Allocation failed` fehl.

### 3. Hardware verdrahten (PCM5102A)

| PCM5102A | Anschluss | Hinweis |
|---|---|---|
| BCK | `bclk_pin` | |
| LCK (LRCK) | `lrclk_pin` | |
| DIN | `dout_pin` | |
| SCK | GND | PLL-Modus: der DAC erzeugt den Systemtakt aus BCK, MCLK wird nicht verwendet |
| FMT | GND | I2S-Format |
| XSMT | 3,3 V | High = nicht stummgeschaltet |
| FLT, DEMP | GND | normaler Filter, keine De-Emphasis |
| VIN / GND | 3,3 V oder 5 V / GND | je nach Modul |

Bei den verbreiteten lila Modulen sind SCK, FLT, DEMP, XSMT und FMT meist über Lötbrücken voreingestellt; SCK muss
trotzdem auf GND liegen.

ESP32-S3-Pins, die **nicht** verwendet werden dürfen: GPIO0, 3, 45, 46 (Strapping), 19/20 (USB), 26 bis 32 (Flash),
33 bis 37 (Octal-PSRAM bei N16R8/N8R8). Unkritisch sind z. B. GPIO4 bis 18.

### 4. Speaker konfigurieren

```yaml
speaker:
  - platform: hires_i2s
    id: hires_dac
    bclk_pin: GPIO5
    lrclk_pin: GPIO6
    dout_pin: GPIO7
    bits_per_sample: 32
    sample_rate: 96000
    buffer_duration: 1000ms
    sendspin_bit_depth: 24   # nur mit Weg A
```

### 5. Signalquelle wählen

**Weg A: Music Assistant über Sendspin (empfohlen, einziger Weg mit Hi-Res und Lautstärke am Gerät)**

```yaml
sendspin:
  task_stack_in_psram: true

media_source:
  - platform: sendspin
    id: sendspin_source
    sample_rate: 96000       # diese Rate liefert Music Assistant; sie sollte zu speaker.sample_rate passen
    # ab ESPHome 2026.10 zusätzlich möglich: codecs: [flac, pcm]  (opus nur bei 48000 und immer 16 Bit)
    task_stack_in_psram: true

media_player:
  - platform: speaker_source
    id: hires_player
    name: HiRes DAC
    volume_initial: 0.3
    media_pipeline:
      speaker: hires_dac
      format: FLAC
      sources:
        - sendspin_source
```

Lautstärke-Kette: Music Assistant → Sendspin `on_volume_changed` → `speaker_source` → `HiResI2SSpeaker::set_volume()`.
Der Server skaliert das Audio nicht, die Rechnung passiert auf dem ESP.

**Weg B: klassischer Home-Assistant-Media-Player (`platform: speaker`)**

```yaml
media_player:
  - platform: speaker
    name: HiRes DAC
    announcement_pipeline:
      speaker: hires_dac
      format: FLAC
```

Einschränkungen von Weg B (liegen in ESPHome, nicht in `hires_i2s`): Die Pipeline akzeptiert nur 16-Bit-Audio und fordert
bei Home Assistant 16 Bit an. Ein Speaker kann nicht gleichzeitig `announcement_pipeline` und `media_pipeline` bedienen.

Sollen zusätzlich URLs aus Home Assistant über `speaker_source` laufen, kann `platform: audio_http` als weitere
`media_source` in `sources` stehen (nicht getestet; kommt mit 16 Bit an).

### 6. Prüfen

```bash
esphome config hires-dac.yaml
esphome compile hires-dac.yaml
```

Windows: Der ESP-IDF-Installer läuft nicht aus Git Bash/MSYS, dafür PowerShell oder cmd verwenden. Sind lange Pfade
deaktiviert, vorher einen kurzen Toolchain-Pfad setzen, z. B. `$env:ESPHOME_ESP_IDF_PREFIX = 'D:\eidf'`.

Nach dem Flashen erscheint im Log:

```text
HiRes I2S Speaker:
  BCLK: GPIO5, LRCLK: GPIO6, DOUT: GPIO7
  Output: 32-bit data in 32-bit slots
  Buffer: 1000 ms
```

## Konfigurationsreferenz

| Option | Typ | Standard | Bedeutung |
|---|---|---|---|
| `id` | ID | automatisch | Referenz für Media Player |
| `bclk_pin` | GPIO | **Pflicht** | Bit-Clock |
| `lrclk_pin` | GPIO | **Pflicht** | Word-Select / LRCK |
| `dout_pin` | GPIO | **Pflicht** | Daten zum DAC |
| `bits_per_sample` | `24` oder `32` | `32` | Datenbreite am DAC, immer in 32-Bit-Slots. Eine 24-Bit-Quelle ist auch mit `32` verlustfrei |
| `sample_rate` | `44100`, `48000`, `88200`, `96000` | `48000` | Wird von Media-Player-Pipelines geerbt und dort bei Home Assistant angefordert. Der I2S-Takt folgt immer dem tatsächlichen Stream |
| `buffer_duration` | Zeit | `1000ms` | Ringpuffer, bemessen für 96 kHz/32 Bit/stereo (768 kB pro Sekunde) |
| `sendspin_bit_depth` | `16` oder `24` | nicht gesetzt | Ersetzt die Sendspin-Player-Konfiguration: FLAC/PCM werden mit dieser Tiefe angemeldet. Braucht `media_source` mit `platform: sendspin` |
| `audio_dac` | ID | nicht gesetzt | Hardware-Lautstärke über eine `audio_dac`-Komponente; die Software-Lautstärke bleibt dann bei 0 dB |

Angenommene Streams (Stream-Limits für andere Komponenten): 16 bis 32 Bit, 1 bis 2 Kanäle, 16 bis 96 kHz. Ausgang ist
immer stereo, mono wird auf beide Kanäle gelegt.

## Aufbau (für Codeänderungen)

| Datei | Inhalt |
|---|---|
| `__init__.py` | Paket-Marker |
| `speaker/__init__.py` | YAML-Schema, Stream-Limits, Codegen, `_announce_sendspin_bit_depth` |
| `speaker/speaker.h` | Klasse `esphome::hires_i2s::HiResI2SSpeaker` (`Component` + `speaker::Speaker`) |
| `speaker/speaker.cpp` | Task, Pufferverarbeitung, Lautstärke, I2S, ISR |

```text
play() ──► Ringpuffer (PSRAM, Rohbytes im Eingangsformat)
       ──► Audio-Task, pro Durchlauf genau ein DMA-Puffer (480 Frames):
             A) ISR-Zeitstempel mit Schreib-Einträgen paaren → audio_output_callback_ (Sendspin-Sync)
             B) Frames lesen → to_int32_stereo() (linksbündig)
             C) Rest mit Stille füllen → apply_gain() (Rampe) → ggf. pack_int24()
             D) i2s_channel_write() blockiert bis ein DMA-Puffer frei ist = Taktgeber
on_sent_isr() ──► Zeitstempel je ausgespieltem DMA-Puffer
```

Zustandsmaschine: `start()`/`stop()`/`finish()` setzen Bits in einer Event-Group; `loop()` weckt den Task und setzt
`state_` aus den Status-Bits `TASK_RUNNING`/`TASK_STOPPED`. `state_` wird nur in `loop()` geschrieben.

### Invarianten, die bei Änderungen erhalten bleiben müssen

1. **Lockstep:** Jeder Durchlauf schreibt genau `dma_bytes` und legt genau einen Eintrag in `record_queue_` ab, auch
   pausiert und ohne Daten. Wer einen Schreibvorgang auslässt oder teilt, verschiebt alle Zeitstempel und Sendspin
   fängt an, Samples einzufügen oder zu verwerfen.
2. **DMA-Größe:** `FRAMES_PER_CHUNK × 2 × 4` muss ≤ 4092 Bytes bleiben (ESP-IDF-Limit pro DMA-Deskriptor).
   `start_i2s_()` prüft die tatsächliche Größe und bricht sonst ab.
3. **Wartezeit:** Pro Durchlauf darf nur der erste `read()` warten, höchstens eine halbe DMA-Pufferdauer. Längeres Warten
   lässt die DMA-Queue leerlaufen und führt zu `Audio task fell behind the DMA buffers`.
4. **Lautstärke nach dem Verbreitern:** `apply_gain()` läuft auf linksbündigen `int32`. Nicht auf float32 umstellen
   (24 Bit Mantisse würde 32-Bit-Samples runden) und nicht vor `to_int32_stereo()` ziehen.
5. **Frame-Ausrichtung:** Unvollständige Frames bleiben als `carry` am Anfang von `in_buf_`. `play()` schreibt nur, wenn
   `state_ == STATE_RUNNING` und `session_info_ == audio_stream_info_`; sonst könnte nach einem Formatwechsel ein halber
   Frame den ganzen folgenden Stream verschieben.
6. **Stream-Limits:** `min_bits_per_sample=16` ist Absicht, `to_int32_stereo()` hat keinen 8-Bit-Zweig.
7. **Sendspin-Spiegelung:** `_announce_sendspin_bit_depth` kopiert die Felder von `sendspin::PlayerRoleConfig` aus
   `esphome/components/sendspin/__init__.py` und läuft mit `CoroPriority.LATE`, damit der Aufruf nach dem des Hubs
   kommt. Ändert ESPHome diese Felder, schlägt der Build fehl; dann die Liste angleichen.

## Kompatibilität

| Thema | ESPHome 2026.8.x | ESPHome 2026.10.0-dev |
|---|---|---|
| Komponente kompiliert | ja (getestet 2026.8.2) | ja |
| `media_source` sendspin: Option `codecs` | gibt es nicht (fest: FLAC, Opus nur bei 48 kHz, PCM) | vorhanden |
| `sendspin_bit_depth` | funktioniert, übernimmt die feste Codec-Liste | funktioniert, übernimmt `codecs` |
| Lautstärke 0 mit `audio_dac` | DAC wird nur über `mute` stumm | DAC wird auch bei Lautstärke 0 stumm |

Regeln für Codeänderungen, damit beide Versionen bauen:

- In C++ nur `speaker::Speaker`-Mitglieder verwenden, die es in 2026.8 gibt. Nicht verwenden: `is_silent_()` und
  `speaker::SILENT_VOLUME_THRESHOLD` (beide erst ab 2026.10); die Komponente hat dafür die eigene Konstante `SILENT_VOLUME`.
- In Python aus `esphome.components.sendspin` nur `DOMAIN`, `CODEC_FORMAT_*`, `CONF_FIXED_DELAY`,
  `CONF_INITIAL_STATIC_DELAY`, `CONF_DECODE_MEMORY`, `MEMORY_LOCATION_ENUM`, `AudioSupportedFormatObject` und
  `PlayerRoleConfig` verwenden. `CONF_CODECS`, `CODECS` und `CODEC_OPUS` gibt es erst ab 2026.10.
- Nach jeder Änderung mit beiden Versionen kompilieren. Eine ältere Version lässt sich getrennt installieren, z. B.
  `uv venv v82 && uv pip install --python v82 esphome==2026.8.2`.

## Fehlerbilder

| Symptom / Log | Ursache | Lösung |
|---|---|---|
| `Allocation failed`, Komponente `failed` | kein PSRAM erkannt oder Puffer zu groß | `psram:` prüfen (`octal` vs. `quad`), `buffer_duration` senken |
| `I2S channel failed to start, retrying in 1 s` | Pins belegt/ungültig oder DMA-Größe passt nicht | Pins prüfen, kein zweites I2S-Gerät auf denselben Pins, Invariante 2 |
| `Audio task fell behind the DMA buffers …` | Task zu langsam (CPU-Last, zu lange Wartezeit) | Invariante 3; Logger-Level senken; Wiedergabe startet automatisch neu |
| Kein Ton, Log unauffällig | XSMT low (stumm) oder SCK nicht auf GND | Verdrahtung Schritt 3 |
| Rauschen/Knacken im Takt | BCK/LCK vertauscht oder lose Masse | Pins und GND prüfen |
| `'sendspin_bit_depth' needs a 'media_source' with 'platform: sendspin'` | Option ohne Sendspin-Quelle | Option entfernen oder Weg A konfigurieren |
| `Incompatible bits per sample. Only 16 bits per sample is supported` | Weg B mit 24-Bit-Quelle | ESPHome-Grenze von `platform: speaker`; Weg A nutzen |
| Music Assistant spielt nur 16 Bit | `sendspin_bit_depth` fehlt oder der Server wählt 16 Bit | Option setzen; die Formatwahl trifft Music Assistant |
| `has no member named 'is_silent_'` oder `module 'esphome.components.sendspin' has no attribute 'CONF_CODECS'` | alter Stand des Branches mit ESPHome 2026.8.x; beide sind behoben | Cache erneuern: `refresh: 0s` setzen oder `.esphome/external_components/` löschen, dann neu kompilieren |
| Änderungen am Branch kommen nicht an | ESPHome lädt Git-Quellen nur nach Ablauf von `refresh` neu (Standard 1 Tag) | `refresh` kürzer setzen oder `.esphome/external_components/` löschen |

## Grenzen

- Sendspin meldet genau eine Sample-Rate an. Weicht die Quelle ab, resampelt Music Assistant auf dem Server.
- Kein MCLK-Ausgang, kein I2S-Eingang, keine gemeinsame Nutzung des Busses mit `i2s_audio`.
- Nur ESP-IDF; `sendspin_bit_depth` hängt an der internen Struktur der `sendspin`-Komponente.
- Der PCM5102A erreicht etwa 112 dB Dynamik (rund 19 Bit). 32-Bit-Ausgabe schadet nicht, bringt über 24 Bit aber keinen
  hörbaren Gewinn.
