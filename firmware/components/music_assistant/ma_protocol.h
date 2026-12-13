#pragma once
// Music Assistant WebSocket 協定核心：純 C++＋ArduinoJson 7，不碰網路與 LVGL。
// 傳輸層（ESP 上是 esp_websocket_client，主機測試是假傳輸）負責收發完整文字訊息，
// 所有呼叫都必須在同一個執行緒（ESPHome loop），因此無鎖。

#include <ArduinoJson.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ma_model.h"
#include "ma_tracks.h"

namespace ma {

enum class ConnState : uint8_t {
  DISCONNECTED,
  WAIT_SERVER_INFO,  // 已連上 WS，等伺服器先送 server_info
  AUTHENTICATING,
  SYNCING,  // 已認證，等 players/all 與 player_queues/all 快照
  ONLINE,
  AUTH_FAILED,     // Token 無效／過期／撤銷：不應快速重連
  SETUP_REQUIRED,  // MA 尚未完成初始設定
  NO_TOKEN,
};
const char *conn_state_str(ConnState s);

enum Change : uint32_t {
  CH_CONN = 1u << 0,
  CH_PLAYERS = 1u << 1,
  CH_NOW_PLAYING = 1u << 2,
  CH_PROGRESS = 1u << 3,
  CH_QUEUE_ITEMS = 1u << 4,
  CH_USER = 1u << 5,
  CH_ERROR = 1u << 6,
  CH_PLAYLISTS = 1u << 7,
  CH_TRACKS = 1u << 8,
};

struct Stats {
  uint32_t rx_messages{0};
  uint32_t rx_events{0};
  uint32_t rx_parse_errors{0};
  uint32_t rx_stale_dropped{0};  // 舊 session 世代的回應
  uint32_t rx_unknown_id{0};
  uint32_t request_timeouts{0};
  uint32_t command_errors{0};
};

class Protocol {
 public:
  // 這個韌體撰寫時對照的 API schema（MA 2.10.16 = 65）
  static constexpr int CLIENT_SCHEMA = 65;
  static constexpr uint32_t REQUEST_TIMEOUT_MS = 10000;
  // 曲目清單：MA 可能要先向串流服務抓資料；每收到一段 partial 會重新計時
  static constexpr uint32_t TRACKS_TIMEOUT_MS = 30000;

  using SendFn = std::function<bool(const std::string &)>;

  Protocol();
  void set_send(SendFn fn) { send_ = std::move(fn); }
  void set_token(const std::string &token);
  void set_allocator(ArduinoJson::Allocator *alloc) {
    alloc_ = alloc;
    tracks_.set_allocator(alloc);
  }
  void set_preferred_player(const std::string &id);
  // 切換使用者：清掉舊使用者的所有資料與待回應請求（session 世代 +1，舊回應一律作廢）。
  // 呼叫端負責斷開並重新建立連線，之後走正常的 server info → auth → 快照流程。
  void switch_user(const std::string &token, const std::string &preferred_player, uint32_t now_ms);

  // 傳輸層事件
  void on_transport_connected(uint32_t now_ms);
  void on_transport_disconnected(uint32_t now_ms);
  void handle_text(const char *data, size_t len, uint32_t now_ms);
  void tick(uint32_t now_ms);

  // 取出並清除自上次以來的變更旗標
  uint32_t take_changes() {
    uint32_t c = changes_;
    changes_ = 0;
    return c;
  }

  ConnState state() const { return state_; }
  uint32_t session_gen() const { return gen_; }
  const Model &model() const { return model_; }
  const User &user() const { return user_; }
  const ServerInfo &server_info() const { return server_info_; }
  const std::string &last_error() const { return last_error_; }
  const Stats &stats() const { return stats_; }
  bool schema_warning() const { return schema_warning_; }
  const NowPlaying &now_playing() const { return np_; }
  // 進度（秒）：最後一次 MA 回報的位置＋本機經過時間（播放中才累加），不超過曲長
  double elapsed_now(uint32_t now_ms) const;
  uint32_t last_rx_ms() const { return last_rx_ms_; }

  // 送出一般命令；回傳 message_id（失敗回空字串）。fill 可為 nullptr。
  std::string send_command(const char *command, const std::function<void(JsonObject)> &fill);

  // ---- 播放控制：目標一律取自目前 NowPlaying（有 MA 佇列用 player_queues/*，外部來源用 players/cmd/*）----
  bool cmd_play_pause();
  bool cmd_next();
  bool cmd_previous();
  bool cmd_volume_set(int level);  // 0..100
  bool cmd_volume_mute(bool muted);
  bool cmd_shuffle(bool enabled);
  bool cmd_repeat(RepeatMode mode);
  bool cmd_seek(int position_s);
  // option: "replace"（取代佇列並播放）、"play"、"next"、"add"
  // start_item：播放清單從哪一首開始（曲目 uri），空字串 = 從頭
  bool cmd_play_media(const std::string &uri, const char *option, const std::string &start_item = std::string());

  // ---- 播放清單（目前使用者可見的 MA 音樂庫播放清單）----
  bool request_playlists(int offset, int limit);
  // 重新整理：先向 MA 重讀使用者偏好（排序可能在 MA 網頁改過），再從頭載入播放清單
  bool refresh_playlists(int limit);
  const std::vector<Playlist> &playlists() const { return playlists_; }
  bool playlists_loading() const { return playlists_loading_; }
  bool playlists_has_more() const { return playlists_has_more_; }
  const std::string &playlists_error() const { return playlists_error_; }

  // ---- 目前佇列的內容（佇列頁）----
  bool request_queue_items(int offset, int limit);  // offset 0 = 從頭重新載入
  const std::vector<QueueEntry> &queue_entries() const { return qentries_; }
  const std::string &queue_entries_queue_id() const { return qentries_queue_; }
  bool queue_entries_loading() const { return qentries_loading_; }
  bool queue_entries_has_more() const { return qentries_has_more_; }
  const std::string &queue_entries_error() const { return qentries_error_; }
  bool cmd_play_index(int index);  // 從佇列第 index 首開始播

  // ---- 播放清單曲目（一次只保留一份清單）----
  bool request_playlist_tracks(const Playlist &pl);
  const TrackList &tracks() const { return tracks_; }
  const Playlist &tracks_playlist() const { return tracks_playlist_; }
  bool tracks_loading() const { return tracks_loading_; }
  const std::string &tracks_error() const { return tracks_error_; }
  // 等待中的曲目請求 message_id（傳輸層據此在收訊時直接串流解析，不組整則訊息）；空 = 沒有
  const std::string &tracks_request_id() const { return tracks_req_id_; }
  // 收到（或傳輸層已解析好）一段曲目回應；取得所有權
  void handle_track_chunk(TrackChunk *chunk, uint32_t now_ms);

 private:
  enum class Kind : uint8_t { AUTH, PLAYERS_ALL, QUEUES_ALL, COMMAND, PLAYLISTS, TRACKS, QUEUE_ITEMS, ME };
  struct Pending {
    std::string id;
    Kind kind;
    uint32_t sent_ms;
    uint32_t timeout_ms;
  };
  void reset_tracks_();
  std::string control_queue_id_() const;  // play_media 用：沒有佇列時用播放器（或 leader）id

  std::string next_id_();
  std::string request_(Kind kind, const char *command, const std::function<void(JsonObject)> &fill);
  bool take_pending_(const std::string &id, Kind *kind);
  bool id_is_stale_(const char *id) const;
  void set_state_(ConnState s);
  void start_sync_(uint32_t now_ms);
  void handle_result_(Kind kind, const char *payload, size_t len, uint32_t now_ms);
  void handle_event_(const char *event, const char *object_id, const char *payload, size_t len, uint32_t now_ms);
  void refresh_now_playing_(uint32_t now_ms, bool force_anchor);
  void build_filters_();

  SendFn send_;
  ArduinoJson::Allocator *alloc_{nullptr};
  std::string token_;
  ConnState state_{ConnState::DISCONNECTED};
  uint32_t gen_{0};
  uint32_t seq_{0};
  std::vector<Pending> pending_;
  bool have_players_{false}, have_queues_{false};
  uint32_t changes_{0};

  Model model_;
  User user_;
  ServerInfo server_info_;
  NowPlaying np_;
  std::string last_error_;
  Stats stats_;
  bool schema_warning_{false};
  uint32_t last_rx_ms_{0};

  // 進度錨點
  uint32_t now_ms_{0};  // 最近一次 tick／收訊的時間，用來記錄請求送出時間
  double anchor_elapsed_{0};
  uint32_t anchor_ms_{0};
  std::string anchor_queue_id_;

  // 切換使用者時各佇列「上一位留下的」目前曲目（queue_id → queue_item_id）。
  // 新使用者沒開始播放、也沒換歌之前，這些內容顯示成「沒有播放」。
  std::vector<std::pair<std::string, std::string>> inherited_;
  bool capture_inherited_{false};  // 下一份佇列快照要記下來

  std::vector<Playlist> playlists_;
  std::string last_user_id_;
  bool playlists_loading_{false}, playlists_has_more_{false};
  std::string playlists_error_;
  int playlists_req_offset_{0}, playlists_req_limit_{0};

  std::vector<QueueEntry> qentries_;
  std::string qentries_queue_, qentries_error_;
  bool qentries_loading_{false}, qentries_has_more_{false};
  int qentries_req_offset_{0}, qentries_req_limit_{0};
  int refresh_limit_{20};
  bool me_fallback_{false};  // auth/me 逾時：迴圈外再載入播放清單

  TrackList tracks_;
  Playlist tracks_playlist_;
  bool tracks_loading_{false};
  std::string tracks_error_, tracks_req_id_;

  JsonDocument f_header_, f_auth_, f_players_, f_queues_, f_player_evt_, f_queue_evt_, f_time_evt_, f_playlists_,
      f_qitems_, f_me_;
};

// 解析輔助（也供測試使用）
Player parse_player(JsonObjectConst o);
Queue parse_queue(JsonObjectConst o);

}  // namespace ma
