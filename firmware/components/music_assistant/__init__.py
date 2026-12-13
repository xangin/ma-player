"""Music Assistant 直連元件（不經 Home Assistant）。

WebSocket：espressif/esp_websocket_client；JSON：ESPHome json（ArduinoJson 7）。
"""

import esphome.codegen as cg
import esphome.config_validation as cv
from esphome import automation
from esphome.components import sensor, text_sensor
from esphome.components.esp32 import add_idf_component
from esphome.const import (
    CONF_ID,
    CONF_NAME,

    CONF_URL,
    ENTITY_CATEGORY_DIAGNOSTIC,
    STATE_CLASS_MEASUREMENT,
    UNIT_BYTES,
)

CODEOWNERS = []
DEPENDENCIES = ["network", "psram"]
AUTO_LOAD = ["json", "sensor", "text_sensor"]

ma_ns = cg.esphome_ns.namespace("music_assistant")
MusicAssistant = ma_ns.class_("MusicAssistant", cg.Component)

CONF_TOKEN = "token"
CONF_USERS = "users"
CONF_PLAYER_ID = "player_id"
CONF_ON_NOW_PLAYING = "on_now_playing"
CONF_ON_CONNECTION = "on_connection"
CONF_ON_PROGRESS = "on_progress"
CONF_ON_PLAYLISTS = "on_playlists"
CONF_ON_PLAYERS = "on_players"
CONF_ON_TRACKS = "on_tracks"
CONF_ON_QUEUE = "on_queue"
CONF_STATUS = "status"
CONF_LAST_ERROR = "last_error"
CONF_SERVER_VERSION = "server_version"
CONF_USER = "user"
CONF_RECONNECTS = "reconnects"
CONF_HEAP_MIN_FREE = "heap_min_free"
CONF_PSRAM_FREE = "psram_free"
CONF_RX_DROPPED = "rx_dropped"


def _ws_url(value):
    value = cv.string_strict(value)
    if not (value.startswith("ws://") or value.startswith("wss://")):
        raise cv.Invalid("url 必須是 ws:// 或 wss://，例如 ws://192.168.1.10:8095/ws")
    return value


_diag_text = text_sensor.text_sensor_schema(entity_category=ENTITY_CATEGORY_DIAGNOSTIC)
_diag_count = sensor.sensor_schema(
    accuracy_decimals=0,
    state_class=STATE_CLASS_MEASUREMENT,
    entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
)
_diag_bytes = sensor.sensor_schema(
    unit_of_measurement=UNIT_BYTES,
    accuracy_decimals=0,
    state_class=STATE_CLASS_MEASUREMENT,
    entity_category=ENTITY_CATEGORY_DIAGNOSTIC,
)

CONFIG_SCHEMA = cv.Schema(
    {
        cv.GenerateID(): cv.declare_id(MusicAssistant),
        cv.Required(CONF_URL): _ws_url,
        # 每位使用者一個 MA 長效 Token；面板可在畫面上切換（Token 不進 log）
        cv.Required(CONF_USERS): cv.All(
            cv.ensure_list(
                cv.Schema(
                    {
                        cv.Required(CONF_NAME): cv.string,
                        cv.Optional(CONF_TOKEN, default=""): cv.string,
                    }
                )
            ),
            cv.Length(min=1, max=8),
        ),
        cv.Optional(CONF_PLAYER_ID, default=""): cv.string,
        cv.Optional(CONF_ON_NOW_PLAYING): automation.validate_automation(single=True),
        cv.Optional(CONF_ON_CONNECTION): automation.validate_automation(single=True),
        cv.Optional(CONF_ON_PROGRESS): automation.validate_automation(single=True),
        cv.Optional(CONF_ON_PLAYLISTS): automation.validate_automation(single=True),
        cv.Optional(CONF_ON_PLAYERS): automation.validate_automation(single=True),
        cv.Optional(CONF_ON_TRACKS): automation.validate_automation(single=True),
        cv.Optional(CONF_ON_QUEUE): automation.validate_automation(single=True),
        cv.Optional(CONF_STATUS): _diag_text,
        cv.Optional(CONF_LAST_ERROR): _diag_text,
        cv.Optional(CONF_SERVER_VERSION): _diag_text,
        cv.Optional(CONF_USER): _diag_text,
        cv.Optional(CONF_RECONNECTS): _diag_count,
        cv.Optional(CONF_RX_DROPPED): _diag_count,
        cv.Optional(CONF_HEAP_MIN_FREE): _diag_bytes,
        cv.Optional(CONF_PSRAM_FREE): _diag_bytes,
    }
).extend(cv.COMPONENT_SCHEMA)


async def to_code(config):
    var = cg.new_Pvariable(config[CONF_ID])
    await cg.register_component(var, config)
    cg.add(var.set_url(config[CONF_URL]))
    for user in config[CONF_USERS]:
        cg.add(var.add_user(user[CONF_NAME], user[CONF_TOKEN]))
    cg.add(var.set_preferred_player(config[CONF_PLAYER_ID]))

    for key, getter in (
        (CONF_ON_NOW_PLAYING, var.get_now_playing_trigger()),
        (CONF_ON_CONNECTION, var.get_connection_trigger()),
        (CONF_ON_PROGRESS, var.get_progress_trigger()),
        (CONF_ON_PLAYLISTS, var.get_playlists_trigger()),
        (CONF_ON_PLAYERS, var.get_players_trigger()),
        (CONF_ON_TRACKS, var.get_tracks_trigger()),
        (CONF_ON_QUEUE, var.get_queue_trigger()),
    ):
        if key in config:
            await automation.build_automation(getter, [], config[key])

    for key, setter in (
        (CONF_STATUS, var.set_status_text_sensor),
        (CONF_LAST_ERROR, var.set_error_text_sensor),
        (CONF_SERVER_VERSION, var.set_server_text_sensor),
        (CONF_USER, var.set_user_text_sensor),
    ):
        if key in config:
            cg.add(setter(await text_sensor.new_text_sensor(config[key])))
    for key, setter in (
        (CONF_RECONNECTS, var.set_reconnects_sensor),
        (CONF_RX_DROPPED, var.set_rx_dropped_sensor),
        (CONF_HEAP_MIN_FREE, var.set_heap_min_sensor),
        (CONF_PSRAM_FREE, var.set_psram_free_sensor),
    ):
        if key in config:
            cg.add(setter(await sensor.new_sensor(config[key])))

    add_idf_component(name="espressif/esp_websocket_client", ref="1.5.0")
