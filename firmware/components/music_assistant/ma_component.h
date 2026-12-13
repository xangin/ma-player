#pragma once
// ESPHome 元件：以 esp_websocket_client 直連 Music Assistant（不經 Home Assistant）。
// 執行緒模型：
//   websocket 任務 ─(分段重組、PSRAM 複製)→ FreeRTOS 佇列 ─→ ESPHome loop()
//   loop() 與 LVGL 同一執行緒：協定解析、模型更新、觸發 UI 自動化都在這裡。

#include "esphome/core/automation.h"
#include "esphome/core/component.h"
#include "esphome/core/preferences.h"
#include "esphome/components/sensor/sensor.h"
#include "esphome/components/text_sensor/text_sensor.h"

#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <esp_websocket_client.h>

#include <string>
#include <vector>

#include "ma_protocol.h"

namespace esphome {
namespace music_assistant {

class PsramAllocator : public ArduinoJson::Allocator {
 public:
  void *allocate(size_t n) override;
  void deallocate(void *p) override;
  void *reallocate(void *p, size_t n) override;
};

class MusicAssistant : public Component {
 public:
  // ---- 設定 ----
  void set_url(const std::string &url) { url_ = url; }
  // 使用者清單（每位一個 MA 長效 Token）；第一位是預設
  void add_user(const std::string &name, const std::string &token) { users_.push_back({name, token}); }
  void set_preferred_player(const std::string &id) { default_player_ = id; }
  void set_status_text_sensor(text_sensor::TextSensor *s) { status_ts_ = s; }
  void set_error_text_sensor(text_sensor::TextSensor *s) { error_ts_ = s; }
  void set_server_text_sensor(text_sensor::TextSensor *s) { server_ts_ = s; }
  void set_user_text_sensor(text_sensor::TextSensor *s) { user_ts_ = s; }
  void set_reconnects_sensor(sensor::Sensor *s) { reconnects_s_ = s; }
  void set_heap_min_sensor(sensor::Sensor *s) { heap_min_s_ = s; }
  void set_psram_free_sensor(sensor::Sensor *s) { psram_free_s_ = s; }
  void set_rx_dropped_sensor(sensor::Sensor *s) { rx_dropped_s_ = s; }

  Trigger<> *get_now_playing_trigger() { return &now_playing_trigger_; }
  Trigger<> *get_connection_trigger() { return &connection_trigger_; }
  Trigger<> *get_progress_trigger() { return &progress_trigger_; }
  Trigger<> *get_playlists_trigger() { return &playlists_trigger_; }
  Trigger<> *get_players_trigger() { return &players_trigger_; }
  Trigger<> *get_tracks_trigger() { return &tracks_trigger_; }
  Trigger<> *get_queue_trigger() { return &queue_trigger_; }

  // ---- ESPHome ----
  void setup() override;
  void loop() override;
  void dump_config() override;
  float get_setup_priority() const override { return setup_priority::AFTER_WIFI; }
  void on_shutdown() override;

  // ---- 給 YAML lambda 使用的唯讀介面（UI 不直接碰 JSON） ----
  const ma::NowPlaying &now_playing() const { return proto_.now_playing(); }
  std::string title() const;
  std::string artist() const { return proto_.now_playing().track.artist; }
  std::string player_name() const { return proto_.now_playing().player_name; }
  std::string user_name() const;
  bool is_online() const { return proto_.state() == ma::ConnState::ONLINE; }
  bool is_playing() const { return proto_.now_playing().state == ma::PlaybackState::PLAYING; }
  bool is_paused() const { return proto_.now_playing().state == ma::PlaybackState::PAUSED; }
  // 有資料但連線不在線上 → UI 標示為過期
  bool is_stale() const { return !is_online() && !proto_.now_playing().track.empty(); }
  int elapsed_s() const;
  int duration_s() const { return proto_.now_playing().track.duration; }
  std::string status_text() const;  // 繁中連線狀態
  std::string state_text() const;   // 繁中播放狀態（播放中／已暫停／待機）
  // 封面網址：size 須為 MA 允許的 80/160/256/512/1024；無封面回空字串
  std::string image_url(int size) const;
  const ma::Protocol &protocol() const { return proto_; }

  // 重新連線（例如更換 Token 後）
  void reconnect();

  // ---- 使用者 ----
  size_t user_count() const { return users_.size(); }
  const std::string &user_label(size_t i) const { return users_.at(i).name; }
  size_t active_user() const { return active_user_; }
  // 切換使用者：斷線、清掉舊使用者資料、用新 Token 重新登入；選擇存入 flash
  void switch_user(size_t index);

  // ---- 命令錯誤（UI 用來顯示提示） ----
  uint32_t command_error_count() const { return proto_.stats().command_errors; }
  const std::string &last_error() const { return proto_.last_error(); }

  // ---- 控制（UI 只呼叫這些，不組 JSON）。回傳 false = 目前無法執行（離線／不支援） ----
  bool play_pause() { return proto_.cmd_play_pause(); }
  bool next_track() { return proto_.cmd_next(); }
  bool previous_track() { return proto_.cmd_previous(); }
  bool toggle_shuffle() { return proto_.cmd_shuffle(!proto_.now_playing().shuffle); }
  bool cycle_repeat();  // 關 → 全部 → 單曲 → 關
  bool toggle_mute() { return proto_.cmd_volume_mute(!proto_.now_playing().volume_muted); }
  bool seek(int position_s) { return proto_.cmd_seek(position_s); }
  // 音量滑桿：拖曳中呼叫，最多每 200 ms 送一次，最後一個值一定會送出
  void set_volume_throttled(int level);
  // 音量 +/- 按鈕：連按時以上一次的目標為基準（MA 回報有延遲），回傳新目標（-1 = 無法調整）
  int volume_step(int delta);
  int volume() const { return proto_.now_playing().volume_level; }
  bool can_seek() const;
  bool has_volume() const { return (proto_.now_playing().features & ma::FEAT_VOLUME_SET) != 0; }
  bool has_queue() const { return !proto_.now_playing().queue_id.empty(); }

  // ---- 播放器 ----
  // 目前使用者可見、啟用且未隱藏的播放器（MA 已依使用者 player_filter 過濾）
  std::vector<const ma::Player *> visible_players() const;
  // 選定播放器並記住（存 flash）；離線的播放器也可選
  void select_player(const std::string &player_id);

  // ---- 播放清單 ----
  bool load_playlists(bool more);  // more=false 從頭載入
  bool refresh_playlists() { return proto_.refresh_playlists(20); }
  size_t playlist_count() const { return proto_.playlists().size(); }
  const ma::Playlist *playlist(size_t i) const {
    return i < proto_.playlists().size() ? &proto_.playlists()[i] : nullptr;
  }
  bool playlists_loading() const { return proto_.playlists_loading(); }
  bool playlists_has_more() const { return proto_.playlists_has_more(); }
  const std::string &playlists_error() const { return proto_.playlists_error(); }
  // option："replace"（取代佇列立即播放）／"next"／"add"
  bool play_playlist(size_t index, const char *option);

  // ---- 播放清單內頁（曲目） ----
  bool open_playlist(size_t index);  // 載入第 index 個清單的曲目
  const ma::Playlist &open_playlist_info() const { return proto_.tracks_playlist(); }
  const ma::TrackList &tracks() const { return proto_.tracks(); }
  bool tracks_loading() const { return proto_.tracks_loading(); }
  const std::string &tracks_error() const { return proto_.tracks_error(); }
  // 播放目前開啟的清單；start_index >= 0 表示從那一首開始
  bool play_open_playlist(const char *option, int start_index = -1);
  bool has_player() const { return !proto_.now_playing().player_id.empty(); }

  // ---- 佇列頁 ----
  bool load_queue(bool more) {
    return proto_.request_queue_items(more ? (int) proto_.queue_entries().size() : 0, 30);
  }
  const std::vector<ma::QueueEntry> &queue_entries() const { return proto_.queue_entries(); }
  bool queue_loading() const { return proto_.queue_entries_loading(); }
  bool queue_has_more() const { return proto_.queue_entries_has_more(); }
  const std::string &queue_error() const { return proto_.queue_entries_error(); }
  bool play_queue_index(int index) { return proto_.cmd_play_index(index); }

 protected:
  enum class RxType : uint8_t { CONNECTED, DISCONNECTED, DATA, TRACKS };
  struct RxItem {
    RxType type;
    char *data;  // DATA：PSRAM 文字，由 loop() 釋放；TRACKS：ma::TrackChunk*，由協定接手
    size_t len;
  };
  static void free_item_(RxItem &it);
  void sync_tracks_expect_();

  static void ws_event_(void *arg, esp_event_base_t base, int32_t id, void *data);
  void on_ws_data_(esp_websocket_event_data_t *d);
  void push_(RxType t, char *data, size_t len);
  bool send_text_(const std::string &s);
  void apply_backoff_();
  void publish_diagnostics_();
  std::string http_base_() const;

  struct UserCfg {
    std::string name, token;
  };
  void apply_user_(size_t index, uint32_t now);
  void drain_rx_();
  std::string load_player_pref_(size_t index);

  std::string url_, default_player_;
  std::vector<UserCfg> users_;
  size_t active_user_{0};
  esp_websocket_client_handle_t client_{nullptr};
  QueueHandle_t rx_q_{nullptr};
  PsramAllocator psram_alloc_;
  ma::Protocol proto_;

  // websocket 任務專用（重組）
  char *asm_buf_{nullptr};
  size_t asm_cap_{0};
  size_t asm_len_{0};
  bool asm_discard_{false};
  // 曲目清單串流解析（websocket 任務）：等待中的請求 id 由 loop 設定，受 tracks_mux_ 保護
  ma::TrackScanner scan_{&psram_alloc_};
  bool scanning_{false}, scan_hit_{false};
  portMUX_TYPE tracks_mux_ = portMUX_INITIALIZER_UNLOCKED;
  char tracks_expect_[32]{};
  std::string tracks_expect_loop_;  // loop 端最後同步的值
  static constexpr size_t RX_MAX = 256 * 1024;
  static constexpr size_t RX_INITIAL = 16 * 1024;
  static constexpr UBaseType_t RX_QUEUE_LEN = 24;
  volatile uint32_t rx_dropped_{0};  // 超過上限或佇列滿而丟棄的訊息數

  // loop 專用
  uint32_t reconnects_{0};
  uint32_t consecutive_failures_{0};
  int applied_backoff_ms_{0};
  bool ever_connected_{false};
  ma::ConnState last_state_{ma::ConnState::DISCONNECTED};
  uint32_t last_diag_ms_{0};

  ESPPreferenceObject user_pref_;
  bool has_token_{false};  // 只記有無，Token 本身不進 log
  int volume_pending_{-1};
  int vol_step_target_{-1};
  uint32_t vol_step_ms_{0};
  uint32_t volume_last_sent_ms_{0};

  Trigger<> now_playing_trigger_, connection_trigger_, progress_trigger_, playlists_trigger_, players_trigger_,
      tracks_trigger_, queue_trigger_;
  text_sensor::TextSensor *status_ts_{nullptr}, *error_ts_{nullptr}, *server_ts_{nullptr}, *user_ts_{nullptr};
  sensor::Sensor *reconnects_s_{nullptr}, *heap_min_s_{nullptr}, *psram_free_s_{nullptr}, *rx_dropped_s_{nullptr};
};

}  // namespace music_assistant
}  // namespace esphome
