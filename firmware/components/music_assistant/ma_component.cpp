#include "ma_component.h"

#include "esphome/core/hal.h"
#include "esphome/core/helpers.h"
#include "esphome/core/log.h"

#include <esp_heap_caps.h>

#include <cstring>

namespace esphome {
namespace music_assistant {

static const char *const TAG = "music_assistant";

// ---------------------------------------------------------------------------
// ArduinoJson 文件放 PSRAM，避免大型 JSON 吃內部 heap；PSRAM 不足才退回內部 RAM
void *PsramAllocator::allocate(size_t n) {
  void *p = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return p ? p : heap_caps_malloc(n, MALLOC_CAP_8BIT);
}
void PsramAllocator::deallocate(void *p) { heap_caps_free(p); }
void *PsramAllocator::reallocate(void *p, size_t n) {
  void *r = heap_caps_realloc(p, n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  return r ? r : heap_caps_realloc(p, n, MALLOC_CAP_8BIT);
}

// ---------------------------------------------------------------------------
struct SavedPlayer {
  char id[96];
};
struct SavedUser {
  uint8_t index;
};

static uint32_t player_pref_key(size_t user_index) {
  // 第一位沿用舊鍵，升級後保留原本選的播放器
  return user_index == 0 ? fnv1_hash("ma_player") : fnv1_hash("ma_player_" + std::to_string(user_index));
}

std::string MusicAssistant::load_player_pref_(size_t index) {
  auto pref = global_preferences->make_preference<SavedPlayer>(player_pref_key(index));
  SavedPlayer saved{};
  if (pref.load(&saved) && saved.id[0] != 0) {
    saved.id[sizeof(saved.id) - 1] = 0;
    return saved.id;
  }
  return default_player_;
}

void MusicAssistant::apply_user_(size_t index, uint32_t now) {
  active_user_ = index;
  const std::string token = index < users_.size() ? users_[index].token : std::string();
  has_token_ = !token.empty();
  proto_.switch_user(token, load_player_pref_(index), now);
  volume_pending_ = -1;
}

void MusicAssistant::setup() {
  rx_q_ = xQueueCreate(RX_QUEUE_LEN, sizeof(RxItem));
  // 上次使用的使用者（超出清單範圍就回到第一位）
  user_pref_ = global_preferences->make_preference<SavedUser>(fnv1_hash("ma_user"));
  SavedUser su{};
  size_t idx = (user_pref_.load(&su) && su.index < users_.size()) ? su.index : 0;
  apply_user_(idx, millis());
  proto_.set_allocator(&psram_alloc_);
  proto_.set_send([this](const std::string &s) { return this->send_text_(s); });

  esp_websocket_client_config_t cfg = {};
  cfg.uri = url_.c_str();
  cfg.buffer_size = 4096;  // 單次收到的片段；完整訊息在 asm_buf_ 重組
  cfg.task_stack = 6144;
  cfg.task_prio = 5;
  cfg.reconnect_timeout_ms = 1000;
  cfg.network_timeout_ms = 10000;
  cfg.ping_interval_sec = 10;  // MA 端 heartbeat 25 s；這裡更積極以便盡快發現斷線
  cfg.pingpong_timeout_sec = 25;
  cfg.enable_close_reconnect = true;
  client_ = esp_websocket_client_init(&cfg);
  if (client_ == nullptr) {
    ESP_LOGE(TAG, "esp_websocket_client_init failed");
    this->mark_failed();
    return;
  }
  esp_websocket_register_events(client_, WEBSOCKET_EVENT_ANY, &MusicAssistant::ws_event_, this);
  applied_backoff_ms_ = 1000;
  esp_websocket_client_start(client_);
}

void MusicAssistant::on_shutdown() {
  if (client_ != nullptr) {
    esp_websocket_client_stop(client_);
  }
}

void MusicAssistant::reconnect() {
  if (client_ == nullptr) return;
  // stop() 會等待 websocket 任務結束；只能在 loop（非 websocket 任務）呼叫
  esp_websocket_client_stop(client_);
  drain_rx_();
  proto_.on_transport_disconnected(millis());
  consecutive_failures_ = 0;
  applied_backoff_ms_ = 1000;
  esp_websocket_client_set_reconnect_timeout(client_, applied_backoff_ms_);
  esp_websocket_client_start(client_);
}

void MusicAssistant::drain_rx_() {
  // 只在 websocket 任務停止後呼叫：丟掉舊連線還沒處理的訊息（不能套用到下一個 session／使用者）
  RxItem it;
  while (xQueueReceive(rx_q_, &it, 0) == pdTRUE) free_item_(it);
}

void MusicAssistant::sync_tracks_expect_() {
  const std::string &id = proto_.tracks_request_id();
  if (id == tracks_expect_loop_) return;
  tracks_expect_loop_ = id;
  portENTER_CRITICAL(&tracks_mux_);
  memset(tracks_expect_, 0, sizeof(tracks_expect_));
  strncpy(tracks_expect_, id.c_str(), sizeof(tracks_expect_) - 1);
  portEXIT_CRITICAL(&tracks_mux_);
}

void MusicAssistant::switch_user(size_t index) {
  if (index >= users_.size() || index == active_user_) return;
  ESP_LOGI(TAG, "switch user -> #%u %s", (unsigned) index, users_[index].name.c_str());
  SavedUser su{(uint8_t) index};
  user_pref_.save(&su);
  // 切換使用者後不沿用任何播放器：畫面回到「沒有在播放」，等新使用者自己選
  {
    auto pref = global_preferences->make_preference<SavedPlayer>(player_pref_key(index));
    SavedPlayer none{};
    strncpy(none.id, ma::Model::NO_PLAYER, sizeof(none.id) - 1);
    pref.save(&none);
  }
  if (client_ != nullptr) esp_websocket_client_stop(client_);
  drain_rx_();
  apply_user_(index, millis());
  if (client_ == nullptr) return;
  consecutive_failures_ = 0;
  applied_backoff_ms_ = 1000;
  esp_websocket_client_set_reconnect_timeout(client_, applied_backoff_ms_);
  esp_websocket_client_start(client_);
}

// ---------------------------------------------------------------------------
// websocket 任務：只做重組與入列，不碰協定狀態、LVGL 或 ESPHome 元件
void MusicAssistant::ws_event_(void *arg, esp_event_base_t, int32_t id, void *data) {
  auto *self = static_cast<MusicAssistant *>(arg);
  switch (id) {
    case WEBSOCKET_EVENT_CONNECTED:
      self->asm_len_ = 0;
      self->asm_discard_ = false;
      self->push_(RxType::CONNECTED, nullptr, 0);
      break;
    case WEBSOCKET_EVENT_DISCONNECTED:
    case WEBSOCKET_EVENT_CLOSED:
      self->push_(RxType::DISCONNECTED, nullptr, 0);
      break;
    case WEBSOCKET_EVENT_DATA:
      self->on_ws_data_(static_cast<esp_websocket_event_data_t *>(data));
      break;
    default:
      break;
  }
}

void MusicAssistant::on_ws_data_(esp_websocket_event_data_t *d) {
  const uint8_t op = d->op_code;
  if (op != 0x1 && op != 0x0) return;  // 只處理 text 與 continuation；ping/pong/close 由 client 處理
  if (op == 0x1 && d->payload_offset == 0) {
    asm_len_ = 0;  // 新訊息
    asm_discard_ = false;
    // 有等待中的曲目請求：這則訊息同時交給串流解析器（曲目回應可達數 MB，不能整則組起來）
    char expect[sizeof(tracks_expect_)];
    portENTER_CRITICAL(&tracks_mux_);
    memcpy(expect, tracks_expect_, sizeof(expect));
    portEXIT_CRITICAL(&tracks_mux_);
    scanning_ = expect[0] != 0;
    scan_hit_ = false;
    if (scanning_) scan_.begin(expect);
  }
  if (scanning_) {
    scan_.feed((const char *) d->data_ptr, d->data_len);
    if (!scan_hit_ && scan_.matched()) {
      scan_hit_ = true;  // 確定是曲目回應：不再組整則訊息
      asm_len_ = 0;
    }
  }
  if (asm_discard_ || scan_hit_) goto check_end;
  {
    size_t need = asm_len_ + (size_t) d->data_len;
    if (need > RX_MAX) {
      asm_discard_ = true;
      rx_dropped_ = rx_dropped_ + 1;
      goto check_end;
    }
    if (need + 1 > asm_cap_) {
      size_t cap = asm_cap_ ? asm_cap_ : RX_INITIAL;
      while (cap < need + 1) cap *= 2;
      if (cap > RX_MAX + 1) cap = RX_MAX + 1;
      char *nb = (char *) heap_caps_realloc(asm_buf_, cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
      if (nb == nullptr) {
        asm_discard_ = true;
        rx_dropped_ = rx_dropped_ + 1;
        goto check_end;
      }
      asm_buf_ = nb;
      asm_cap_ = cap;
    }
    memcpy(asm_buf_ + asm_len_, d->data_ptr, d->data_len);
    asm_len_ = need;
  }
check_end:
  // 一個 frame 收齊（offset+len == payload_len）且 FIN → 一則完整訊息
  if ((size_t) (d->payload_offset + d->data_len) < (size_t) d->payload_len || !d->fin) return;
  if (scan_hit_) {
    scanning_ = scan_hit_ = false;
    asm_discard_ = false;
    asm_len_ = 0;
    push_(RxType::TRACKS, reinterpret_cast<char *>(scan_.take()), 0);
    return;
  }
  scanning_ = false;
  if (asm_discard_) {
    asm_discard_ = false;
    asm_len_ = 0;
    return;
  }
  char *msg = (char *) heap_caps_malloc(asm_len_ + 1, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
  if (msg == nullptr) {
    rx_dropped_ = rx_dropped_ + 1;
    asm_len_ = 0;
    return;
  }
  memcpy(msg, asm_buf_, asm_len_);
  msg[asm_len_] = 0;
  push_(RxType::DATA, msg, asm_len_);
  asm_len_ = 0;
}

void MusicAssistant::free_item_(RxItem &it) {
  if (it.type == RxType::DATA && it.data) heap_caps_free(it.data);
  if (it.type == RxType::TRACKS) delete reinterpret_cast<ma::TrackChunk *>(it.data);
  it.data = nullptr;
}

void MusicAssistant::push_(RxType t, char *data, size_t len) {
  RxItem it{t, data, len};
  if (t == RxType::TRACKS) {
    // 曲目結果不能丟（否則要等逾時）：佇列滿時等一下
    if (xQueueSend(rx_q_, &it, pdMS_TO_TICKS(2000)) != pdTRUE) {
      rx_dropped_ = rx_dropped_ + 1;
      free_item_(it);
    }
    return;
  }
  if (xQueueSend(rx_q_, &it, 0) != pdTRUE) {
    rx_dropped_ = rx_dropped_ + 1;
    if (data) heap_caps_free(data);
    if (t != RxType::DATA) {
      // 連線事件不可遺失：等待空位（websocket 任務可以短暫阻塞）
      xQueueSend(rx_q_, &it, pdMS_TO_TICKS(500));
    }
  }
}

bool MusicAssistant::send_text_(const std::string &s) {
  if (client_ == nullptr || !esp_websocket_client_is_connected(client_)) return false;
  int r = esp_websocket_client_send_text(client_, s.data(), s.size(), pdMS_TO_TICKS(1000));
  return r >= 0;
}

// ---------------------------------------------------------------------------
void MusicAssistant::loop() {
  const uint32_t now = millis();
  RxItem it;
  int budget = 6;  // 每次 loop 最多處理幾則，讓 LVGL 保持流暢
  while (budget-- > 0 && xQueueReceive(rx_q_, &it, 0) == pdTRUE) {
    switch (it.type) {
      case RxType::CONNECTED:
        ESP_LOGI(TAG, "WebSocket connected");
        if (ever_connected_) reconnects_++;
        ever_connected_ = true;
        proto_.on_transport_connected(now);
        break;
      case RxType::DISCONNECTED:
        ESP_LOGW(TAG, "WebSocket disconnected");
        consecutive_failures_++;
        proto_.on_transport_disconnected(now);
        break;
      case RxType::DATA:
        proto_.handle_text(it.data, it.len, now);
        heap_caps_free(it.data);
        break;
      case RxType::TRACKS:
        proto_.handle_track_chunk(reinterpret_cast<ma::TrackChunk *>(it.data), now);  // 協定接手並釋放
        break;
    }
  }
  proto_.tick(now);
  sync_tracks_expect_();

  if (volume_pending_ >= 0 && now - volume_last_sent_ms_ >= 200) {
    proto_.cmd_volume_set(volume_pending_);
    volume_pending_ = -1;
    volume_last_sent_ms_ = now;
  }

  uint32_t ch = proto_.take_changes();
  if (ch & ma::CH_CONN) {
    ma::ConnState st = proto_.state();
    ESP_LOGI(TAG, "state: %s", ma::conn_state_str(st));
    if (st == ma::ConnState::ONLINE) consecutive_failures_ = 0;
    if (st == ma::ConnState::ONLINE && proto_.schema_warning())
      ESP_LOGW(TAG, "MA schema %d (min client %d) 未經驗證", proto_.server_info().schema_version,
               proto_.server_info().min_supported_schema_version);
    apply_backoff_();
    last_state_ = st;
    connection_trigger_.trigger();
  }
  if ((ch & ma::CH_ERROR) && !proto_.last_error().empty()) ESP_LOGW(TAG, "error: %s", proto_.last_error().c_str());
  if (ch & ma::CH_USER) ESP_LOGI(TAG, "user: %s (%s)", user_name().c_str(), proto_.user().role.c_str());
  if (ch & ma::CH_NOW_PLAYING) {
    const auto &np = proto_.now_playing();
    ESP_LOGD(TAG, "now playing [%s] %s - %s (%s)", np.player_name.c_str(), np.track.artist.c_str(),
             np.track.title.c_str(), ma::playback_state_str(np.state));
    now_playing_trigger_.trigger();
  }
  if (ch & (ma::CH_PROGRESS | ma::CH_NOW_PLAYING)) progress_trigger_.trigger();
  if (ch & ma::CH_PLAYLISTS) playlists_trigger_.trigger();
  if (ch & ma::CH_QUEUE_ITEMS) queue_trigger_.trigger();
  if (ch & ma::CH_TRACKS) {
    sync_tracks_expect_();
    tracks_trigger_.trigger();
  }
  if (ch & (ma::CH_PLAYERS | ma::CH_NOW_PLAYING)) players_trigger_.trigger();
  if (ch & (ma::CH_CONN | ma::CH_ERROR | ma::CH_USER)) publish_diagnostics_();

  if (now - last_diag_ms_ > 30000) {
    last_diag_ms_ = now;
    publish_diagnostics_();
  }
}

// 退避：一般斷線 1→2→4…→30 s；Token 失效時 5 分鐘才再試（避免狂敲伺服器）
void MusicAssistant::apply_backoff_() {
  if (client_ == nullptr) return;
  int ms;
  ma::ConnState st = proto_.state();
  if (st == ma::ConnState::AUTH_FAILED || st == ma::ConnState::NO_TOKEN) {
    ms = 300000;
  } else if (st == ma::ConnState::SETUP_REQUIRED) {
    ms = 60000;
  } else {
    uint32_t n = consecutive_failures_ > 5 ? 5 : consecutive_failures_;
    ms = 1000 << n;
    if (ms > 30000) ms = 30000;
  }
  if (ms != applied_backoff_ms_) {
    esp_websocket_client_set_reconnect_timeout(client_, ms);
    applied_backoff_ms_ = ms;
    ESP_LOGD(TAG, "reconnect backoff %d ms", ms);
  }
  // Token 無效時主動斷線，交給退避計時重試
  if ((st == ma::ConnState::AUTH_FAILED || st == ma::ConnState::NO_TOKEN) &&
      esp_websocket_client_is_connected(client_)) {
    esp_websocket_client_close(client_, pdMS_TO_TICKS(1000));
  }
}

void MusicAssistant::publish_diagnostics_() {
  if (status_ts_) status_ts_->publish_state(ma::conn_state_str(proto_.state()));
  if (error_ts_) error_ts_->publish_state(proto_.last_error());
  if (server_ts_ && !proto_.server_info().server_version.empty())
    server_ts_->publish_state(proto_.server_info().server_version + " (schema " +
                              std::to_string(proto_.server_info().schema_version) + ")");
  if (user_ts_) user_ts_->publish_state(user_name());
  if (reconnects_s_) reconnects_s_->publish_state(reconnects_);
  if (rx_dropped_s_) rx_dropped_s_->publish_state(rx_dropped_);
  if (heap_min_s_) heap_min_s_->publish_state(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
  if (psram_free_s_) psram_free_s_->publish_state(heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
}

// ---------------------------------------------------------------------------
bool MusicAssistant::cycle_repeat() {
  ma::RepeatMode next;
  switch (proto_.now_playing().repeat) {
    case ma::RepeatMode::OFF:
      next = ma::RepeatMode::ALL;
      break;
    case ma::RepeatMode::ALL:
      next = ma::RepeatMode::ONE;
      break;
    default:
      next = ma::RepeatMode::OFF;
      break;
  }
  return proto_.cmd_repeat(next);
}

void MusicAssistant::set_volume_throttled(int level) {
  const uint32_t now = millis();
  if (now - volume_last_sent_ms_ >= 200) {
    proto_.cmd_volume_set(level);
    volume_last_sent_ms_ = now;
    volume_pending_ = -1;
  } else {
    volume_pending_ = level;  // loop() 會在 200 ms 到期時送出最後的值
  }
}

int MusicAssistant::volume_step(int delta) {
  const uint32_t now = millis();
  int base = (vol_step_target_ >= 0 && now - vol_step_ms_ < 2000) ? vol_step_target_ : volume();
  if (base < 0 || !has_volume()) return -1;
  int t = base + delta;
  if (t < 0) t = 0;
  if (t > 100) t = 100;
  vol_step_target_ = t;
  vol_step_ms_ = now;
  set_volume_throttled(t);
  return t;
}

bool MusicAssistant::can_seek() const {
  const auto &np = proto_.now_playing();
  return !np.queue_id.empty() && (np.features & ma::FEAT_SEEK) && np.track.duration > 0;
}

std::vector<const ma::Player *> MusicAssistant::visible_players() const {
  std::vector<const ma::Player *> v;
  for (const auto &p : proto_.model().players())
    if (p.enabled && !p.hide_in_ui) v.push_back(&p);
  return v;
}

void MusicAssistant::select_player(const std::string &player_id) {
  proto_.set_preferred_player(player_id);
  auto pref = global_preferences->make_preference<SavedPlayer>(player_pref_key(active_user_));
  SavedPlayer s{};
  strncpy(s.id, player_id.c_str(), sizeof(s.id) - 1);
  pref.save(&s);
  ESP_LOGI(TAG, "selected player %s (user #%u)", player_id.c_str(), (unsigned) active_user_);
}

bool MusicAssistant::load_playlists(bool more) {
  if (proto_.playlists_loading()) return false;
  int offset = more ? (int) proto_.playlists().size() : 0;
  return proto_.request_playlists(offset, 20);
}

bool MusicAssistant::play_playlist(size_t index, const char *option) {
  const ma::Playlist *p = playlist(index);
  if (p == nullptr) return false;
  ESP_LOGI(TAG, "play playlist '%s' (%s)", p->name.c_str(), option ? option : "default");
  return proto_.cmd_play_media(p->uri, option);
}

bool MusicAssistant::open_playlist(size_t index) {
  const ma::Playlist *p = playlist(index);
  if (p == nullptr) return false;
  ESP_LOGI(TAG, "open playlist '%s'", p->name.c_str());
  bool ok = proto_.request_playlist_tracks(*p);
  sync_tracks_expect_();  // 立刻告訴 websocket 任務：快取命中時 MA 幾毫秒內就回應
  return ok;
}

bool MusicAssistant::play_open_playlist(const char *option, int start_index) {
  const ma::Playlist &pl = proto_.tracks_playlist();
  if (pl.uri.empty()) return false;
  std::string start;
  if (start_index >= 0 && (size_t) start_index < proto_.tracks().size()) start = proto_.tracks().uri(start_index);
  ESP_LOGI(TAG, "play playlist '%s' (%s) from #%d", pl.name.c_str(), option ? option : "default", start_index);
  return proto_.cmd_play_media(pl.uri, option, start);
}

std::string MusicAssistant::title() const { return proto_.now_playing().track.title; }

std::string MusicAssistant::user_name() const {
  // 優先用設定檔（secrets）裡的名稱，與「切換使用者」頁一致；沒有才用 MA 的顯示名稱／帳號
  if (active_user_ < users_.size() && !users_[active_user_].name.empty()) return users_[active_user_].name;
  return proto_.user().shown_name();
}

int MusicAssistant::elapsed_s() const { return (int) proto_.elapsed_now(millis()); }

std::string MusicAssistant::status_text() const {
  switch (proto_.state()) {
    case ma::ConnState::ONLINE:
      return "已連線";
    case ma::ConnState::WAIT_SERVER_INFO:
      return "連線中…";
    case ma::ConnState::AUTHENTICATING:
      return "登入中…";
    case ma::ConnState::SYNCING:
      return "同步中…";
    case ma::ConnState::AUTH_FAILED:
      return "使用者憑證無效或已過期";
    case ma::ConnState::SETUP_REQUIRED:
      return "Music Assistant 尚未完成設定";
    case ma::ConnState::NO_TOKEN:
      return "尚未設定使用者 Token";
    case ma::ConnState::DISCONNECTED:
    default:
      return "離線，重新連線中";
  }
}

std::string MusicAssistant::state_text() const {
  switch (proto_.now_playing().state) {
    case ma::PlaybackState::PLAYING:
      return "播放中";
    case ma::PlaybackState::PAUSED:
      return "已暫停";
    case ma::PlaybackState::IDLE:
      return "待機";
    default:
      return "";
  }
}

std::string MusicAssistant::http_base_() const {
  // ws://host:port/ws → http://host:port
  std::string u = url_;
  std::string scheme = "http://";
  if (u.rfind("wss://", 0) == 0) {
    scheme = "https://";
    u = u.substr(6);
  } else if (u.rfind("ws://", 0) == 0) {
    u = u.substr(5);
  }
  size_t slash = u.find('/');
  if (slash != std::string::npos) u = u.substr(0, slash);
  return scheme + u;
}

std::string MusicAssistant::image_url(int size) const {
  const auto &t = proto_.now_playing().track;
  if (!t.image_proxy_id.empty())
    return http_base_() + "/imageproxy/" + t.image_proxy_id + "?size=" + std::to_string(size) + "&fmt=jpeg";
  // 舊版 MA 或外部來源：只接受 http(s) 直連網址（Phase 2 再補舊版 path+provider 形式）
  if (t.image_path.rfind("http://", 0) == 0 || t.image_path.rfind("https://", 0) == 0) return t.image_path;
  return std::string();
}

void MusicAssistant::dump_config() {
  ESP_LOGCONFIG(TAG, "Music Assistant (direct, no Home Assistant):");
  ESP_LOGCONFIG(TAG, "  URL: %s", url_.c_str());
  for (size_t i = 0; i < users_.size(); i++)
    ESP_LOGCONFIG(TAG, "  User #%u: %s, token %s%s", (unsigned) i, users_[i].name.c_str(),
                  users_[i].token.empty() ? "(none)" : "(set, hidden)", i == active_user_ ? "  <- active" : "");
  ESP_LOGCONFIG(TAG, "  Preferred player: %s",
                proto_.model().preferred_player().empty() ? "(auto)" : proto_.model().preferred_player().c_str());
  ESP_LOGCONFIG(TAG, "  Client schema: %d", ma::Protocol::CLIENT_SCHEMA);
}

}  // namespace music_assistant
}  // namespace esphome
