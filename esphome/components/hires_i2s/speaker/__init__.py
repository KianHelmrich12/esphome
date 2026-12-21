from esphome import pins
import esphome.codegen as cg
from esphome.components import audio, speaker
from esphome.components.esp32 import (
    add_idf_sdkconfig_option,
    include_builtin_idf_component,
)
import esphome.config_validation as cv
from esphome.const import (
    CONF_BITS_PER_SAMPLE,
    CONF_BUFFER_DURATION,
    CONF_BUFFER_SIZE,
    CONF_ID,
    CONF_NUM_CHANNELS,
    CONF_SAMPLE_RATE,
    CONF_TASK_STACK_IN_PSRAM,
)
from esphome.core import CORE
from esphome.coroutine import CoroPriority, coroutine_with_priority
import esphome.final_validate as fv
from esphome.types import ConfigType

AUTO_LOAD = ["audio", "ring_buffer"]
DEPENDENCIES = ["esp32"]

CONF_BCLK_PIN = "bclk_pin"
CONF_LRCLK_PIN = "lrclk_pin"
CONF_DOUT_PIN = "dout_pin"
CONF_SENDSPIN_BIT_DEPTH = "sendspin_bit_depth"

hires_i2s_ns = cg.esphome_ns.namespace("hires_i2s")
HiResI2SSpeaker = hires_i2s_ns.class_("HiResI2SSpeaker", cg.Component, speaker.Speaker)


def _set_stream_limits(config):
    # Was der Speaker annimmt. Jeder Stream wird auf int32 verbreitert und der Bus auf die Sample-Rate des Streams
    # getaktet, vorgelagerte Komponenten müssen also nichts konvertieren.
    audio.set_stream_limits(
        min_bits_per_sample=16,
        max_bits_per_sample=32,
        min_channels=1,
        max_channels=2,
        min_sample_rate=16000,
        max_sample_rate=96000,
    )(config)
    # Der PCM5102A ist stereo. Media Player erben den Wert und fordern Stereo-Streams an.
    config[CONF_NUM_CHANNELS] = 2
    return config


CONFIG_SCHEMA = cv.All(
    speaker.SPEAKER_SCHEMA.extend(
        {
            cv.GenerateID(): cv.declare_id(HiResI2SSpeaker),
            cv.Required(CONF_BCLK_PIN): pins.internal_gpio_output_pin_number,
            cv.Required(CONF_LRCLK_PIN): pins.internal_gpio_output_pin_number,
            cv.Required(CONF_DOUT_PIN): pins.internal_gpio_output_pin_number,
            # Datenbreite am DAC (immer in einem 32-Bit-Slot).
            cv.Optional(CONF_BITS_PER_SAMPLE, default=32): cv.one_of(24, 32, int=True),
            # Rate, die Media-Player-Pipelines bei Home Assistant anfordern (sie erben den Wert).
            cv.Optional(CONF_SAMPLE_RATE, default=48000): cv.one_of(
                44100, 48000, 88200, 96000, int=True
            ),
            cv.Optional(
                CONF_BUFFER_DURATION, default="1000ms"
            ): cv.positive_time_period_milliseconds,
            # Bit-Tiefe, die Sendspin bei Music Assistant anmeldet. ESPHome selbst meldet fest 16.
            cv.Optional(CONF_SENDSPIN_BIT_DEPTH): cv.one_of(16, 24, int=True),
        }
    ).extend(cv.COMPONENT_SCHEMA),
    cv.only_on_esp32,
    _set_stream_limits,
)


def _final_validate(config: ConfigType) -> None:
    if CONF_SENDSPIN_BIT_DEPTH in config and not _sendspin_player_config():
        raise cv.Invalid(
            f"'{CONF_SENDSPIN_BIT_DEPTH}' needs a 'media_source' with 'platform: sendspin'",
            path=[CONF_SENDSPIN_BIT_DEPTH],
        )


FINAL_VALIDATE_SCHEMA = _final_validate


def _sendspin_player_config():
    # Die sendspin-Komponente legt ihre Rollen-Konfiguration beim Validieren in CORE.data["sendspin"] ab.
    if (
        "sendspin" not in fv.full_config.get()
        or (data := CORE.data.get("sendspin")) is None
    ):
        return None
    return data.player_config


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    await speaker.register_speaker(var, config)

    # ESPHome baut den I2S-Treiber nur ein, wenn eine Komponente ihn anfordert.
    include_builtin_idf_component("esp_driver_i2s")
    # Die I2S-ISR (und damit die Sendspin-Zeitstempel) läuft weiter, während der Flash-Cache aus ist (OTA, NVS).
    add_idf_sdkconfig_option("CONFIG_I2S_ISR_IRAM_SAFE", True)

    cg.add(var.set_bclk_pin(config[CONF_BCLK_PIN]))
    cg.add(var.set_lrclk_pin(config[CONF_LRCLK_PIN]))
    cg.add(var.set_dout_pin(config[CONF_DOUT_PIN]))
    cg.add(var.set_bits_per_sample(config[CONF_BITS_PER_SAMPLE]))
    cg.add(var.set_buffer_duration(config[CONF_BUFFER_DURATION]))

    if (bit_depth := config.get(CONF_SENDSPIN_BIT_DEPTH)) is not None:
        CORE.add_job(_announce_sendspin_bit_depth, bit_depth)


# LATE läuft nach dem to_code() des Sendspin-Hubs, dieser Aufruf ersetzt also dessen Player-Konfiguration.
# ponytail: spiegelt die Felder aus esphome/components/sendspin/__init__.py (geprüft: 2026.8.2 und 2026.10.0-dev);
# entfernen, sobald ESPHome die Bit-Tiefe selbst konfigurierbar macht. Ändert ESPHome die Felder, bricht der Build
# laut statt still.
@coroutine_with_priority(CoroPriority.LATE)
async def _announce_sendspin_bit_depth(bit_depth: int) -> None:
    from esphome.components import sendspin

    player = CORE.data[sendspin.DOMAIN].player_config
    hub = await cg.get_variable(CORE.config[sendspin.DOMAIN][CONF_ID])
    sample_rate = player[CONF_SAMPLE_RATE]

    # Die YAML-Option "codecs" gibt es erst ab 2026.10. Ohne sie gilt der ESPHome-Standard: FLAC, Opus (nur 48 kHz),
    # PCM. Die Codec-Namen sind in beiden Versionen gleich, die Enum-Werte heißen überall CODEC_FORMAT_*.
    codec_formats = {
        "flac": sendspin.CODEC_FORMAT_FLAC,
        "opus": sendspin.CODEC_FORMAT_OPUS,
        "pcm": sendspin.CODEC_FORMAT_PCM,
    }
    codecs = player.get("codecs") or [
        codec for codec in codec_formats if codec != "opus" or sample_rate == 48000
    ]

    formats = [
        cg.StructInitializer(
            sendspin.AudioSupportedFormatObject,
            ("codec", codec_formats[str(codec)]),
            ("channels", channels),
            ("sample_rate", sample_rate),
            # Opus kennt nur 16 Bit. FLAC und PCM kommen in der gewünschten Tiefe.
            ("bit_depth", 16 if str(codec) == "opus" else bit_depth),
        )
        for codec in codecs
        for channels in (2, 1)
    ]
    fields = [
        ("audio_formats", formats),
        ("audio_buffer_capacity", player[CONF_BUFFER_SIZE]),
        ("fixed_delay_us", player[sendspin.CONF_FIXED_DELAY]),
        # sendspin-cpp 0.10 hat das Feld von initial_static_delay_ms in initial_output_delay_ms umbenannt.
        ("initial_output_delay_ms", player[sendspin.CONF_INITIAL_STATIC_DELAY]),
        ("psram_stack", player.get(CONF_TASK_STACK_IN_PSRAM, False)),
    ]
    if (decode_memory := player.get(sendspin.CONF_DECODE_MEMORY)) is not None:
        fields.append(
            (
                "decode_buffer_location",
                sendspin.MEMORY_LOCATION_ENUM[decode_memory],
            )
        )
    cg.add(
        hub.set_player_config(cg.StructInitializer(sendspin.PlayerRoleConfig, *fields))
    )
