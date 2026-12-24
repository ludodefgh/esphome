"""PDM microphone (MSM261DGT003 and similar) sound level on Zephyr (nRF54L15 only for now).

ESPHome's `microphone` / `sound_level` stack is ESP32-only, so like
`zephyr_i2s_mic` this is a standalone sensor platform: it owns pdm20 through
Zephyr's DMIC driver, captures both clock edges (stereo) and publishes the RMS
level in dBFS of the edge the microphone drives.
"""

from esphome import pins
import esphome.codegen as cg
from esphome.components import sensor
from esphome.components.zephyr import zephyr_add_overlay, zephyr_add_prj_conf, zephyr_data
from esphome.components.zephyr.const import KEY_BOARD
import esphome.config_validation as cv
from esphome.const import (
    CONF_CHANNEL,
    CONF_NUMBER,
    CONF_OFFSET,
    CONF_SAMPLE_RATE,
    STATE_CLASS_MEASUREMENT,
    UNIT_DECIBEL,
)

DEPENDENCIES = ["zephyr"]

CONF_CLK_PIN = "clk_pin"
CONF_DATA_PIN = "data_pin"
CONF_LEFT = "left"
CONF_RIGHT = "right"
CONF_MIN_CLOCK = "min_clock_frequency"
CONF_MAX_CLOCK = "max_clock_frequency"

_NRF54L_BOARDS = ("raytac_an54lq_db_15/nrf54l15/cpuapp",)
# pdm20 belongs to the 20/21/22 peripheral family, tied to GPIO port P1. Its CLK
# must also be on a pin with clock capability (PS v1.0 section 10.1.2); that
# list is not checked here (P1.12, used by MultiSensors USB and Nordic's DK
# sample, is one).
_PDM_PORT = 1

zephyr_pdm_mic_ns = cg.esphome_ns.namespace("zephyr_pdm_mic")
ZephyrPDMMic = zephyr_pdm_mic_ns.class_(
    "ZephyrPDMMic", sensor.Sensor, cg.PollingComponent
)


def _validate(config):
    board = zephyr_data()[KEY_BOARD]
    if board not in _NRF54L_BOARDS:
        raise cv.Invalid(
            f"zephyr_pdm_mic is only implemented for {', '.join(_NRF54L_BOARDS)} "
            f"so far (board is '{board}')"
        )
    for opt in (CONF_CLK_PIN, CONF_DATA_PIN):
        if config[opt][CONF_NUMBER] // 32 != _PDM_PORT:
            raise cv.Invalid(
                f"pdm20 can only use GPIO port P{_PDM_PORT} pins", path=[opt]
            )
    if config[CONF_MIN_CLOCK] > config[CONF_MAX_CLOCK]:
        raise cv.Invalid(f"{CONF_MIN_CLOCK} must not exceed {CONF_MAX_CLOCK}")
    return config


CONFIG_SCHEMA = cv.All(
    sensor.sensor_schema(
        ZephyrPDMMic,
        unit_of_measurement=UNIT_DECIBEL,
        icon="mdi:microphone",
        accuracy_decimals=1,
        state_class=STATE_CLASS_MEASUREMENT,
    )
    .extend(
        {
            cv.Required(CONF_CLK_PIN): pins.internal_gpio_output_pin_schema,
            cv.Required(CONF_DATA_PIN): pins.internal_gpio_input_pin_schema,
            cv.Optional(CONF_SAMPLE_RATE, default=16000): cv.int_range(
                min=8000, max=48000
            ),
            # Microphone convention: "left" = L/R (SELECT) pin to GND. Most PDM
            # microphones (MSM261DGT003, datasheet table "Asserts/Latch DATA")
            # then drive DATA after the falling edge, so it is latched on the
            # rising edge; "right" (L/R to VDD) is latched on the falling edge.
            cv.Optional(CONF_CHANNEL, default=CONF_LEFT): cv.one_of(
                CONF_LEFT, CONF_RIGHT, lower=True
            ),
            # MSM261DGT003 standard performance mode: 1.1-4.0 MHz.
            cv.Optional(CONF_MIN_CLOCK, default="1.1MHz"): cv.All(
                cv.frequency, cv.int_range(min=150000, max=4000000)
            ),
            cv.Optional(CONF_MAX_CLOCK, default="3.2MHz"): cv.All(
                cv.frequency, cv.int_range(min=150000, max=4000000)
            ),
            # Added to the dBFS value. 0 publishes plain dBFS; ~120 turns an
            # MSM261DGT003 (-26 dBFS at 94 dB SPL) into an approximate dB SPL,
            # before any calibration of the nRF PDM gain.
            cv.Optional(CONF_OFFSET, default=0.0): cv.float_,
        }
    )
    .extend(cv.polling_component_schema("5s")),
    cv.only_on_nrf52,
    _validate,
)


def _psel(fun: str, pin: dict) -> str:
    n = pin[CONF_NUMBER]
    return f"NRF_PSEL({fun}, {n // 32}, {n % 32})"


async def to_code(config):
    zephyr_add_prj_conf("AUDIO", True)
    zephyr_add_prj_conf("AUDIO_DMIC", True)

    psels = [
        _psel("PDM_CLK", config[CONF_CLK_PIN]),
        _psel("PDM_DIN", config[CONF_DATA_PIN]),
    ]
    psel_list = ", ".join(f"<{p}>" for p in psels)
    zephyr_add_overlay(
        f"""
        &pinctrl {{
            pdm20_esphome_default: pdm20_esphome_default {{
                group1 {{
                    psels = {psel_list};
                }};
            }};
        }};

        &pdm20 {{
            status = "okay";
            pinctrl-0 = <&pdm20_esphome_default>;
            pinctrl-names = "default";
            clock-source = "PCLK32M";
            queue-size = <8>;
        }};
        """
    )

    var = await sensor.new_sensor(
        config,
        cg.RawExpression("DEVICE_DT_GET_OR_NULL(DT_NODELABEL(pdm20))"),
    )
    await cg.register_component(var, config)
    cg.add(var.set_sample_rate(config[CONF_SAMPLE_RATE]))
    # Slot 1 = rising edge, i.e. a "left" (L/R to GND) microphone.
    cg.add(var.set_slot(1 if config[CONF_CHANNEL] == CONF_LEFT else 0))
    cg.add(var.set_clock_range(config[CONF_MIN_CLOCK], config[CONF_MAX_CLOCK]))
    cg.add(var.set_offset(config[CONF_OFFSET]))
