#include "ma_protocol.h"

#include <memory>

#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace ma {

const char *conn_state_str(ConnState s) {
  switch (s) {
    case ConnState::DISCONNECTED:
      return "disconnected";
    case ConnState::WAIT_SERVER_INFO:
      return "connecting";
    case ConnState::AUTHENTICATING:
      return "authenticating";
    case ConnState::SYNCING:
      return "syncing";
    case ConnState::ONLINE:
      return "online";
    case ConnState::AUTH_FAILED:
      return "auth_failed";
    case ConnState::SETUP_REQUIRED:
      return "setup_required";
    case ConnState::NO_TOKEN:
      return "no_token";
  }
  return "?";
}

// ---------------------------------------------------------------------------
// JSON 解析：只讀需要的欄位；不存在的欄位維持預設值
// ---------------------------------------------------------------------------
// MA 前端把列表設定存在使用者偏好的這個鍵（路徑.類型）
static const char *const PLAYLIST_PREF_KEY = "itemsListing.libraryplaylists.playlists";

// 只接受 MA 的排序鍵格式（小寫英文與底線），其他一律用伺服器預設
static bool valid_sort_key(const std::string &s) {
  if (s.empty() || s.size() > 40) return false;
  for (char c : s)
    if (!((c >= 'a' && c <= 'z') || c == '_')) return false;
  return true;
}

static std::string str_or(JsonVariantConst v, const char *def = "") {
  const char *s = v.as<const char *>();
  return s ? std::string(s) : std::string(def);
}

static void fill_player_fields(JsonObject p) {
  p["player_id"] = true;
  p["name"] = true;
  p["available"] = true;
  p["enabled"] = true;
  p["hide_in_ui"] = true;
  p["playback_state"] = true;
  p["state"] = true;  // 舊版欄位名
  p["volume_level"] = true;
  p["volume_muted"] = true;
  p["supported_features"] = true;
  p["active_source"] = true;
  p["synced_to"] = true;
  p["group_members"] = true;
  JsonObject cm = p["current_media"].to<JsonObject>();
  cm["title"] = true;
  cm["artist"] = true;
  cm["image_url"] = true;
  cm["duration"] = true;
}

static void fill_queue_fields(JsonObject q) {
  q["queue_id"] = true;
  q["display_name"] = true;
  q["active"] = true;
  q["available"] = true;
  q["items"] = true;
  q["shuffle_enabled"] = true;
  q["repeat_mode"] = true;
  q["current_index"] = true;
  q["state"] = true;
  q["elapsed_time"] = true;
  JsonObject ci = q["current_item"].to<JsonObject>();
  ci["queue_item_id"] = true;
  ci["name"] = true;
  ci["duration"] = true;
  JsonObject img = ci["image"].to<JsonObject>();
  img["path"] = true;
  img["provider"] = true;
  img["proxy_id"] = true;
  JsonObject mi = ci["media_item"].to<JsonObject>();
  mi["name"] = true;
  mi["duration"] = true;
  mi["artists"][0]["name"] = true;
  mi["album"]["name"] = true;
  JsonObject sm = ci["streamdetails"]["stream_metadata"].to<JsonObject>();
  sm["title"] = true;
  sm["artist"] = true;
  sm["album"] = true;
}

Player parse_player(JsonObjectConst o) {
  Player p;
  p.player_id = str_or(o["player_id"]);
  p.name = str_or(o["name"], p.player_id.c_str());
  p.available = o["available"] | false;
  p.enabled = o["enabled"] | true;
  p.hide_in_ui = o["hide_in_ui"] | false;
  const char *st = o["playback_state"].as<const char *>();
  if (st == nullptr) st = o["state"].as<const char *>();
  p.state = parse_playback_state(st);
  p.volume_level = o["volume_level"].is<int>() ? o["volume_level"].as<int>() : -1;
  p.volume_muted = o["volume_muted"] | false;
  for (JsonVariantConst f : o["supported_features"].as<JsonArrayConst>()) p.features |= parse_feature(f.as<const char *>());
  p.active_source = str_or(o["active_source"]);
  p.synced_to = str_or(o["synced_to"]);
  for (JsonVariantConst m : o["group_members"].as<JsonArrayConst>()) {
    const char *s = m.as<const char *>();
    if (s) p.group_members.emplace_back(s);
  }
  JsonObjectConst cm = o["current_media"];
  if (!cm.isNull()) {
    p.media_title = str_or(cm["title"]);
    p.media_artist = str_or(cm["artist"]);
    p.media_image_url = str_or(cm["image_url"]);
    p.media_duration = cm["duration"] | 0;
  }
  return p;
}

static Track parse_track(JsonObjectConst ci) {
  Track t;
  t.queue_item_id = str_or(ci["queue_item_id"]);
  t.duration = ci["duration"] | 0;
  JsonObjectConst img = ci["image"];
  if (!img.isNull()) {
    t.image_proxy_id = str_or(img["proxy_id"]);
    t.image_path = str_or(img["path"]);
    t.image_provider = str_or(img["provider"]);
  }
  JsonObjectConst mi = ci["media_item"];
  JsonObjectConst sm = ci["streamdetails"]["stream_metadata"];
  if (!sm.isNull() && sm["title"].is<const char *>()) {
    // 電台等串流：以串流 metadata 為準
    t.title = str_or(sm["title"]);
    t.artist = str_or(sm["artist"]);
    t.album = str_or(sm["album"]);
  } else if (!mi.isNull()) {
    t.title = str_or(mi["name"]);
    std::string artists;
    for (JsonVariantConst a : mi["artists"].as<JsonArrayConst>()) {
      const char *n = a["name"].as<const char *>();
      if (n == nullptr || *n == 0) continue;
      if (!artists.empty()) artists += ", ";
      artists += n;
    }
    t.artist = artists;
    t.album = str_or(mi["album"]["name"]);
    if (t.duration == 0) t.duration = mi["duration"] | 0;
  }
  if (t.title.empty()) t.title = str_or(ci["name"]);  // 最後手段：佇列項目名稱
  return t;
}

Queue parse_queue(JsonObjectConst o) {
  Queue q;
  q.queue_id = str_or(o["queue_id"]);
  q.display_name = str_or(o["display_name"]);
  q.active = o["active"] | false;
  q.available = o["available"] | false;
  q.items = o["items"] | 0;
  q.shuffle_enabled = o["shuffle_enabled"] | false;
  q.repeat_mode = parse_repeat_mode(o["repeat_mode"].as<const char *>());
  q.current_index = o["current_index"].is<int>() ? o["current_index"].as<int>() : -1;
  q.state = parse_playback_state(o["state"].as<const char *>());
  q.elapsed_time = o["elapsed_time"] | 0.0;
  JsonObjectConst ci = o["current_item"];
  if (!ci.isNull()) {
    q.current = parse_track(ci);
    q.has_current = true;
  }
  return q;
}

// ---------------------------------------------------------------------------

Protocol::Protocol() { build_filters_(); }

void Protocol::build_filters_() {
  f_header_["message_id"] = true;
  f_header_["event"] = true;
  f_header_["object_id"] = true;
  f_header_["error_code"] = true;
  f_header_["details"] = true;
  f_header_["partial"] = true;
  f_header_["server_id"] = true;
  f_header_["server_version"] = true;
  f_header_["schema_version"] = true;
  f_header_["min_supported_schema_version"] = true;
  f_header_["onboard_done"] = true;

  JsonObject r = f_auth_["result"].to<JsonObject>();
  r["authenticated"] = true;
  JsonObject u = r["user"].to<JsonObject>();
  u["user_id"] = true;
  u["username"] = true;
  u["display_name"] = true;
  u["role"] = true;
  u["player_filter"] = true;
  u["preferences"][PLAYLIST_PREF_KEY]["sortBy"] = true;
  f_me_["result"]["preferences"][PLAYLIST_PREF_KEY]["sortBy"] = true;

  fill_player_fields(f_players_["result"][0].to<JsonObject>());
  fill_queue_fields(f_queues_["result"][0].to<JsonObject>());
  fill_player_fields(f_player_evt_["data"].to<JsonObject>());
  fill_queue_fields(f_queue_evt_["data"].to<JsonObject>());
  f_time_evt_["data"] = true;

  JsonObject pl = f_playlists_["result"][0].to<JsonObject>();
  pl["item_id"] = true;
  pl["name"] = true;
  pl["uri"] = true;
  pl["provider"] = true;
  pl["provider_mappings"][0]["provider_domain"] = true;
  pl["metadata"]["images"][0]["proxy_id"] = true;
  pl["metadata"]["images"][0]["type"] = true;

  JsonObject qi = f_qitems_["result"][0].to<JsonObject>();
  qi["queue_item_id"] = true;
  qi["name"] = true;
  qi["duration"] = true;
  qi["media_item"]["name"] = true;
  qi["media_item"]["artists"][0]["name"] = true;
}

void Protocol::set_token(const std::string &token) { token_ = token; }

void Protocol::set_preferred_player(const std::string &id) {
  model_.set_preferred_player(id);
  refresh_now_playing_(last_rx_ms_, true);
}

void Protocol::switch_user(const std::string &token, const std::string &preferred_player, uint32_t now_ms) {
  token_ = token;
  gen_++;
  pending_.clear();
  have_players_ = have_queues_ = false;
  model_.clear();
  model_.set_preferred_player(preferred_player);
  inherited_.clear();
  capture_inherited_ = true;
  user_ = User();
  last_user_id_.clear();
  playlists_.clear();
  playlists_loading_ = false;
  playlists_has_more_ = false;
  playlists_error_.clear();
  qentries_.clear();
  qentries_queue_.clear();
  qentries_loading_ = qentries_has_more_ = false;
  qentries_error_.clear();
  reset_tracks_();
  tracks_.clear();
  last_error_.clear();
  anchor_elapsed_ = 0;
  anchor_ms_ = now_ms;
  anchor_queue_id_.clear();
  last_rx_ms_ = now_ms;
  refresh_now_playing_(now_ms, true);
  state_ = ConnState::DISCONNECTED;
  changes_ |= CH_CONN | CH_PLAYERS | CH_NOW_PLAYING | CH_PROGRESS | CH_USER | CH_ERROR | CH_PLAYLISTS;
}

void Protocol::set_state_(ConnState s) {
  if (state_ == s) return;
  state_ = s;
  changes_ |= CH_CONN;
}

std::string Protocol::next_id_() {
  char buf[24];
  snprintf(buf, sizeof(buf), "%u.%u", (unsigned) gen_, (unsigned) ++seq_);
  return buf;
}

bool Protocol::id_is_stale_(const char *id) const {
  // message_id 格式 "<gen>.<seq>"；前綴不是目前世代即為舊 session 的回應
  if (id == nullptr) return false;
  char *end = nullptr;
  unsigned long g = strtoul(id, &end, 10);
  if (end == id || *end != '.') return false;
  return g != gen_;
}

std::string Protocol::request_(Kind kind, const char *command, const std::function<void(JsonObject)> &fill) {
  if (!send_) return std::string();
  JsonDocument doc;
  std::string id = next_id_();
  doc["message_id"] = id;
  doc["command"] = command;
  if (fill) fill(doc["args"].to<JsonObject>());
  std::string out;
  serializeJson(doc, out);
  if (!send_(out)) {
    last_error_ = std::string("send failed: ") + command;
    changes_ |= CH_ERROR;
    return std::string();
  }
  // 送出時間用「目前時間」（tick／收訊時更新），不能用最後收訊時間：
  // 閒置 10 秒以上沒有訊息時，會讓新請求一送出就被判定逾時
  pending_.push_back({id, kind, now_ms_, kind == Kind::TRACKS ? TRACKS_TIMEOUT_MS : REQUEST_TIMEOUT_MS});
  return id;
}

std::string Protocol::send_command(const char *command, const std::function<void(JsonObject)> &fill) {
  if (state_ != ConnState::ONLINE && state_ != ConnState::SYNCING) return std::string();
  return request_(Kind::COMMAND, command, fill);
}

bool Protocol::take_pending_(const std::string &id, Kind *kind) {
  for (auto it = pending_.begin(); it != pending_.end(); ++it) {
    if (it->id == id) {
      *kind = it->kind;
      pending_.erase(it);
      return true;
    }
  }
  return false;
}

void Protocol::on_transport_connected(uint32_t now_ms) {
  now_ms_ = now_ms;
  gen_++;  // 新 session：之前所有請求作廢
  pending_.clear();
  have_players_ = have_queues_ = false;
  last_rx_ms_ = now_ms;
  set_state_(ConnState::WAIT_SERVER_INFO);
}

void Protocol::on_transport_disconnected(uint32_t now_ms) {
  gen_++;
  pending_.clear();
  if (playlists_loading_) {
    playlists_loading_ = false;
    changes_ |= CH_PLAYLISTS;
  }
  if (tracks_loading_) {
    reset_tracks_();
    tracks_error_ = "連線中斷";
  }
  if (qentries_loading_) {
    qentries_loading_ = false;
    changes_ |= CH_QUEUE_ITEMS;
  }
  last_rx_ms_ = now_ms;
  // 認證失敗／需設定的狀態保留，讓 UI 顯示原因；其他回到 DISCONNECTED。
  // 模型資料保留（UI 標示為過期），重連成功後由快照取代。
  if (state_ != ConnState::AUTH_FAILED && state_ != ConnState::SETUP_REQUIRED && state_ != ConnState::NO_TOKEN)
    set_state_(ConnState::DISCONNECTED);
}

void Protocol::tick(uint32_t now_ms) {
  now_ms_ = now_ms;
  for (auto it = pending_.begin(); it != pending_.end();) {
    if ((int32_t) (now_ms - it->sent_ms) > (int32_t) it->timeout_ms) {
      stats_.request_timeouts++;
      if (it->kind != Kind::COMMAND) {
        last_error_ = "request timeout";
        changes_ |= CH_ERROR;
      }
      if (it->kind == Kind::QUEUE_ITEMS) {
        qentries_loading_ = false;
        qentries_error_ = "載入逾時";
        changes_ |= CH_QUEUE_ITEMS;
      }
      if (it->kind == Kind::ME) me_fallback_ = true;
      if (it->kind == Kind::PLAYLISTS) {
        playlists_loading_ = false;
        playlists_error_ = "載入逾時";
        changes_ |= CH_PLAYLISTS;
      }
      if (it->kind == Kind::TRACKS && it->id == tracks_req_id_) {
        // 不能呼叫 reset_tracks_()：它會從 pending_ 移除，這裡正在走訪 pending_
        tracks_req_id_.clear();
        tracks_loading_ = false;
        tracks_error_ = "載入逾時";
        changes_ |= CH_TRACKS;
      }
      // 命令逾時不重送：避免重複操作，由後續事件決定 UI 狀態
      it = pending_.erase(it);
    } else {
      ++it;
    }
  }
  if (me_fallback_) {  // 讀不到偏好：沿用舊排序直接載入
    me_fallback_ = false;
    request_playlists(0, refresh_limit_);
  }
}

void Protocol::start_sync_(uint32_t now_ms) {
  (void) now_ms;
  set_state_(ConnState::SYNCING);
  request_(Kind::PLAYERS_ALL, "players/all", [](JsonObject a) {
    a["return_unavailable"] = true;
    a["return_disabled"] = false;
  });
  request_(Kind::QUEUES_ALL, "player_queues/all", nullptr);
}

void Protocol::handle_text(const char *data, size_t len, uint32_t now_ms) {
  last_rx_ms_ = now_ms;
  now_ms_ = now_ms;
  stats_.rx_messages++;
  JsonDocument hdr = alloc_ ? JsonDocument(alloc_) : JsonDocument();
  DeserializationError err = deserializeJson(hdr, data, len, DeserializationOption::Filter(f_header_),
                                             DeserializationOption::NestingLimit(32));
  if (err) {
    stats_.rx_parse_errors++;
    last_error_ = std::string("json: ") + err.c_str();
    changes_ |= CH_ERROR;
    return;
  }

  // 1) server_info：連線後伺服器第一則訊息
  if (hdr["server_version"].is<const char *>()) {
    server_info_.server_id = str_or(hdr["server_id"]);
    server_info_.server_version = str_or(hdr["server_version"]);
    server_info_.schema_version = hdr["schema_version"] | 0;
    server_info_.min_supported_schema_version = hdr["min_supported_schema_version"] | 0;
    server_info_.onboard_done = hdr["onboard_done"] | false;
    schema_warning_ = server_info_.min_supported_schema_version > CLIENT_SCHEMA ||
                      server_info_.schema_version < 28;
    changes_ |= CH_CONN;
    if (token_.empty()) {
      set_state_(ConnState::NO_TOKEN);
      return;
    }
    set_state_(ConnState::AUTHENTICATING);
    const std::string tok = token_;
    request_(Kind::AUTH, "auth", [&tok](JsonObject a) { a["token"] = tok; });  // Token 不寫入任何 log
    return;
  }

  // 2) 事件
  if (hdr["event"].is<const char *>()) {
    stats_.rx_events++;
    std::string ev = str_or(hdr["event"]);
    std::string obj = str_or(hdr["object_id"]);
    handle_event_(ev.c_str(), obj.c_str(), data, len, now_ms);
    return;
  }

  // 3) 命令回應
  const char *id = hdr["message_id"].as<const char *>();
  std::string id_s = id ? id : "";
  if (!tracks_req_id_.empty() && id_s == tracks_req_id_) {
    // 曲目清單（含錯誤與分段）走串流解析器；面板上大多已在傳輸層解析好，不會到這裡
    TrackScanner sc(alloc_);
    sc.begin(tracks_req_id_);
    sc.feed(data, len);
    handle_track_chunk(sc.take(), now_ms);
    return;
  }
  if (hdr["error_code"].is<int>()) {
    int code = hdr["error_code"].as<int>();
    std::string details = str_or(hdr["details"]);
    if (id_s == "connection" && code == 503) {
      set_state_(ConnState::SETUP_REQUIRED);
      last_error_ = "Music Assistant 尚未完成初始設定";
      changes_ |= CH_ERROR;
      return;
    }
    if (id_is_stale_(id)) {
      stats_.rx_stale_dropped++;
      return;
    }
    Kind kind;
    if (!take_pending_(id_s, &kind)) {
      stats_.rx_unknown_id++;
      return;
    }
    last_error_ = details.empty() ? ("error " + std::to_string(code)) : details;
    changes_ |= CH_ERROR;
    if (kind == Kind::AUTH) {
      user_ = User();
      set_state_(ConnState::AUTH_FAILED);
    } else if (kind == Kind::COMMAND) {
      stats_.command_errors++;
    } else if (kind == Kind::QUEUE_ITEMS) {
      qentries_loading_ = false;
      qentries_error_ = last_error_;
      changes_ |= CH_QUEUE_ITEMS;
    } else if (kind == Kind::PLAYLISTS) {
      playlists_loading_ = false;
      playlists_error_ = last_error_;
      changes_ |= CH_PLAYLISTS;
    } else if (kind == Kind::ME) {
      request_playlists(0, refresh_limit_);
    }
    return;
  }

  if (id_is_stale_(id)) {
    stats_.rx_stale_dropped++;
    return;
  }
  bool partial = hdr["partial"] | false;
  Kind kind;
  if (partial) {
    // 面板的請求都帶 limit，正常不會分段；保守起見忽略分段（只取最後一則完整結果）
    return;
  }
  if (!take_pending_(id_s, &kind)) {
    stats_.rx_unknown_id++;
    return;
  }
  handle_result_(kind, data, len, now_ms);
}

void Protocol::handle_result_(Kind kind, const char *payload, size_t len, uint32_t now_ms) {
  if (kind == Kind::COMMAND) return;  // 命令結果以事件同步，不在此處理
  const JsonDocument &filter = kind == Kind::AUTH          ? f_auth_
                               : kind == Kind::PLAYERS_ALL ? f_players_
                               : kind == Kind::PLAYLISTS   ? f_playlists_
                               : kind == Kind::QUEUE_ITEMS ? f_qitems_
                               : kind == Kind::ME          ? f_me_
                                                           : f_queues_;
  JsonDocument doc = alloc_ ? JsonDocument(alloc_) : JsonDocument();
  DeserializationError err = deserializeJson(doc, payload, len, DeserializationOption::Filter(filter),
                                             DeserializationOption::NestingLimit(32));
  if (err) {
    stats_.rx_parse_errors++;
    last_error_ = std::string("json: ") + err.c_str();
    changes_ |= CH_ERROR;
    return;
  }
  switch (kind) {
    case Kind::AUTH: {
      if (!(doc["result"]["authenticated"] | false)) {
        set_state_(ConnState::AUTH_FAILED);
        last_error_ = "authentication rejected";
        changes_ |= CH_ERROR;
        return;
      }
      JsonObjectConst u = doc["result"]["user"];
      user_ = User();
      user_.user_id = str_or(u["user_id"]);
      user_.username = str_or(u["username"]);
      user_.display_name = str_or(u["display_name"]);
      user_.role = str_or(u["role"]);
      for (JsonVariantConst p : u["player_filter"].as<JsonArrayConst>()) {
        const char *s = p.as<const char *>();
        if (s) user_.player_filter.emplace_back(s);
      }
      user_.playlist_sort = str_or(u["preferences"][PLAYLIST_PREF_KEY]["sortBy"]);
      last_error_.clear();
      if (user_.user_id != last_user_id_) {
        // 換了使用者：舊使用者的播放清單不得殘留
        playlists_.clear();
        playlists_has_more_ = false;
        last_user_id_ = user_.user_id;
        changes_ |= CH_PLAYLISTS;
      }
      changes_ |= CH_USER;
      start_sync_(now_ms);
      return;
    }
    case Kind::PLAYERS_ALL: {
      std::vector<Player> players;
      for (JsonObjectConst o : doc["result"].as<JsonArrayConst>()) players.push_back(parse_player(o));
      model_.set_players(std::move(players));
      have_players_ = true;
      changes_ |= CH_PLAYERS;
      break;
    }
    case Kind::PLAYLISTS: {
      if (playlists_req_offset_ == 0) playlists_.clear();
      int n = 0;
      for (JsonObjectConst o : doc["result"].as<JsonArrayConst>()) {
        Playlist p;
        p.item_id = str_or(o["item_id"]);
        p.name = str_or(o["name"]);
        p.uri = str_or(o["uri"]);
        std::string domain = str_or(o["provider_mappings"][0]["provider_domain"]);
        if (domain.empty()) domain = str_or(o["provider"]);
        p.provider_label = provider_display_name(domain);
        for (JsonObjectConst img : o["metadata"]["images"].as<JsonArrayConst>()) {
          const char *t = img["type"].as<const char *>();
          if (t == nullptr || strcmp(t, "thumb") == 0) {
            p.image_proxy_id = str_or(img["proxy_id"]);
            break;
          }
        }
        if (!p.uri.empty()) playlists_.push_back(std::move(p));
        n++;
      }
      playlists_has_more_ = n >= playlists_req_limit_;
      playlists_loading_ = false;
      playlists_error_.clear();
      changes_ |= CH_PLAYLISTS;
      return;
    }
    case Kind::ME: {
      user_.playlist_sort = str_or(doc["result"]["preferences"][PLAYLIST_PREF_KEY]["sortBy"]);
      request_playlists(0, refresh_limit_);
      return;
    }
    case Kind::QUEUE_ITEMS: {
      if (qentries_req_offset_ == 0) qentries_.clear();
      int n = 0;
      for (JsonObjectConst o : doc["result"].as<JsonArrayConst>()) {
        QueueEntry e;
        e.queue_item_id = str_or(o["queue_item_id"]);
        e.title = str_or(o["media_item"]["name"]);
        std::string artists;
        for (JsonVariantConst a : o["media_item"]["artists"].as<JsonArrayConst>()) {
          const char *nm = a["name"].as<const char *>();
          if (nm == nullptr || !*nm) continue;
          if (!artists.empty()) artists += ", ";
          artists += nm;
        }
        e.artist = artists;
        if (e.title.empty()) e.title = str_or(o["name"]);  // 電台等沒有 media_item 的項目
        e.duration = o["duration"] | 0;
        qentries_.push_back(std::move(e));
        n++;
      }
      qentries_has_more_ = n >= qentries_req_limit_;
      qentries_loading_ = false;
      qentries_error_.clear();
      changes_ |= CH_QUEUE_ITEMS;
      return;
    }
    case Kind::QUEUES_ALL: {
      std::vector<Queue> queues;
      for (JsonObjectConst o : doc["result"].as<JsonArrayConst>()) queues.push_back(parse_queue(o));
      model_.set_queues(std::move(queues));
      have_queues_ = true;
      if (capture_inherited_) {
        capture_inherited_ = false;
        for (const auto &q : model_.queues())
          if (q.has_current && q.state != PlaybackState::PLAYING && !q.current.queue_item_id.empty())
            inherited_.emplace_back(q.queue_id, q.current.queue_item_id);
      }
      break;
    }
    default:
      break;
  }
  if (state_ == ConnState::SYNCING && have_players_ && have_queues_) set_state_(ConnState::ONLINE);
  refresh_now_playing_(now_ms, true);
}

void Protocol::handle_event_(const char *event, const char *object_id, const char *payload, size_t len,
                             uint32_t now_ms) {
  const bool is_player = strncmp(event, "player_", 7) == 0;
  const bool is_queue = strcmp(event, "queue_updated") == 0 || strcmp(event, "queue_added") == 0;
  const bool is_time = strcmp(event, "queue_time_updated") == 0;

  if (strcmp(event, "queue_items_updated") == 0) {
    if (object_id && np_.queue_id == object_id) changes_ |= CH_QUEUE_ITEMS;
    return;
  }
  if (strcmp(event, "player_removed") == 0) {
    if (object_id && model_.remove_player(object_id)) changes_ |= CH_PLAYERS;
    refresh_now_playing_(now_ms, false);
    return;
  }
  if (!is_player && !is_queue && !is_time) return;
  if (is_player && strcmp(event, "player_added") != 0 && strcmp(event, "player_updated") != 0) return;

  const JsonDocument &filter = is_time ? f_time_evt_ : (is_player ? f_player_evt_ : f_queue_evt_);
  JsonDocument doc = alloc_ ? JsonDocument(alloc_) : JsonDocument();
  DeserializationError err = deserializeJson(doc, payload, len, DeserializationOption::Filter(filter),
                                             DeserializationOption::NestingLimit(32));
  if (err) {
    stats_.rx_parse_errors++;
    return;
  }
  if (is_time) {
    if (object_id == nullptr || !doc["data"].is<double>()) return;
    double elapsed = doc["data"].as<double>();
    model_.set_queue_elapsed(object_id, elapsed);
    if (np_.queue_id == object_id) {
      anchor_elapsed_ = elapsed;
      anchor_ms_ = now_ms;
      changes_ |= CH_PROGRESS;
    }
    return;
  }
  JsonObjectConst d = doc["data"];
  if (d.isNull()) return;
  if (is_player) {
    if (model_.upsert_player(parse_player(d))) changes_ |= CH_PLAYERS;
  } else {
    Queue q = parse_queue(d);
    if (q.queue_id.empty() && object_id) q.queue_id = object_id;
    bool affects_progress = q.queue_id == np_.queue_id;
    model_.upsert_queue(q);
    if (affects_progress) {
      anchor_elapsed_ = q.elapsed_time;
      anchor_ms_ = now_ms;
      changes_ |= CH_PROGRESS;
    }
  }
  refresh_now_playing_(now_ms, false);
}

static bool same_np(const NowPlaying &a, const NowPlaying &b) {
  return a.player_id == b.player_id && a.player_name == b.player_name && a.queue_id == b.queue_id &&
         a.queue_items == b.queue_items &&
         a.state == b.state && a.track == b.track && a.shuffle == b.shuffle && a.repeat == b.repeat &&
         a.volume_level == b.volume_level && a.volume_muted == b.volume_muted && a.features == b.features &&
         a.player_available == b.player_available;
}

void Protocol::refresh_now_playing_(uint32_t now_ms, bool force_anchor) {
  NowPlaying np = model_.now_playing();
  // 上一位使用者留在佇列裡、沒在播放的歌：不顯示（開始播放或換歌後就恢復正常顯示）
  for (auto it = inherited_.begin(); it != inherited_.end(); ++it) {
    if (it->first != np.queue_id) continue;
    if (np.state == PlaybackState::PLAYING || np.track.queue_item_id != it->second) {
      inherited_.erase(it);
    } else {
      np.track = Track();
      np.queue_items = 0;
      np.state = PlaybackState::IDLE;
    }
    break;
  }
  bool queue_changed = np.queue_id != anchor_queue_id_;
  bool track_changed = np.track.queue_item_id != np_.track.queue_item_id || np.track.title != np_.track.title;
  if (!same_np(np, np_)) {
    np_ = std::move(np);
    changes_ |= CH_NOW_PLAYING;
  }
  if (force_anchor || queue_changed || track_changed) {
    const Queue *q = np_.queue_id.empty() ? nullptr : model_.find_queue(np_.queue_id);
    anchor_elapsed_ = q ? q->elapsed_time : 0;
    anchor_ms_ = now_ms;
    anchor_queue_id_ = np_.queue_id;
    changes_ |= CH_PROGRESS;
  }
}

// ---------------------------------------------------------------------------
// 控制命令
std::string Protocol::control_queue_id_() const {
  if (!np_.queue_id.empty()) return np_.queue_id;
  const Player *p = model_.find_player(np_.player_id);
  if (p == nullptr) return std::string();
  if (!p->synced_to.empty()) return p->synced_to;  // 群組成員：播到 leader
  return p->player_id;  // MA 中播放器自己的佇列 id = player_id
}

bool Protocol::cmd_play_pause() {
  if (np_.player_id.empty()) return false;
  if (!np_.queue_id.empty()) {
    std::string q = np_.queue_id;
    return !send_command("player_queues/play_pause", [&q](JsonObject a) { a["queue_id"] = q; }).empty();
  }
  std::string pid = np_.player_id;
  return !send_command("players/cmd/play_pause", [&pid](JsonObject a) { a["player_id"] = pid; }).empty();
}

bool Protocol::cmd_next() {
  if (np_.player_id.empty()) return false;
  if (!np_.queue_id.empty()) {
    std::string q = np_.queue_id;
    return !send_command("player_queues/next", [&q](JsonObject a) { a["queue_id"] = q; }).empty();
  }
  if (!(np_.features & FEAT_NEXT_PREVIOUS)) return false;
  std::string pid = np_.player_id;
  return !send_command("players/cmd/next", [&pid](JsonObject a) { a["player_id"] = pid; }).empty();
}

bool Protocol::cmd_previous() {
  if (np_.player_id.empty()) return false;
  if (!np_.queue_id.empty()) {
    std::string q = np_.queue_id;
    return !send_command("player_queues/previous", [&q](JsonObject a) { a["queue_id"] = q; }).empty();
  }
  if (!(np_.features & FEAT_NEXT_PREVIOUS)) return false;
  std::string pid = np_.player_id;
  return !send_command("players/cmd/previous", [&pid](JsonObject a) { a["player_id"] = pid; }).empty();
}

bool Protocol::cmd_volume_set(int level) {
  if (np_.player_id.empty()) return false;
  if (level < 0) level = 0;
  if (level > 100) level = 100;
  const Player *p = model_.find_player(np_.player_id);
  // 群組 leader（有成員）調整整組音量
  const bool group = p != nullptr && p->group_members.size() > 1 && p->synced_to.empty();
  if (!group && !(np_.features & FEAT_VOLUME_SET)) return false;
  std::string pid = np_.player_id;
  return !send_command(group ? "players/cmd/group_volume" : "players/cmd/volume_set", [&pid, level](JsonObject a) {
            a["player_id"] = pid;
            a["volume_level"] = level;
          }).empty();
}

bool Protocol::cmd_volume_mute(bool muted) {
  if (np_.player_id.empty() || !(np_.features & FEAT_VOLUME_MUTE)) return false;
  std::string pid = np_.player_id;
  return !send_command("players/cmd/volume_mute", [&pid, muted](JsonObject a) {
            a["player_id"] = pid;
            a["muted"] = muted;
          }).empty();
}

bool Protocol::cmd_shuffle(bool enabled) {
  if (np_.queue_id.empty()) return false;
  std::string q = np_.queue_id;
  return !send_command("player_queues/shuffle", [&q, enabled](JsonObject a) {
            a["queue_id"] = q;
            a["shuffle_enabled"] = enabled;
          }).empty();
}

bool Protocol::cmd_repeat(RepeatMode mode) {
  if (np_.queue_id.empty() || mode == RepeatMode::UNKNOWN) return false;
  std::string q = np_.queue_id;
  const char *m = repeat_mode_str(mode);
  return !send_command("player_queues/repeat", [&q, m](JsonObject a) {
            a["queue_id"] = q;
            a["repeat_mode"] = m;
          }).empty();
}

bool Protocol::cmd_seek(int position_s) {
  if (np_.queue_id.empty() || !(np_.features & FEAT_SEEK) || np_.track.duration <= 0) return false;
  if (position_s < 0) position_s = 0;
  if (position_s > np_.track.duration) position_s = np_.track.duration;
  std::string q = np_.queue_id;
  return !send_command("player_queues/seek", [&q, position_s](JsonObject a) {
            a["queue_id"] = q;
            a["position"] = position_s;
          }).empty();
}

bool Protocol::cmd_play_media(const std::string &uri, const char *option, const std::string &start_item) {
  std::string q = control_queue_id_();
  if (q.empty() || uri.empty()) return false;
  return !send_command("player_queues/play_media", [&q, &uri, option, &start_item](JsonObject a) {
            a["queue_id"] = q;
            a["media"] = uri;
            if (option) a["option"] = option;
            if (!start_item.empty()) a["start_item"] = start_item;
          }).empty();
}

bool Protocol::refresh_playlists(int limit) {
  if (state_ != ConnState::ONLINE) return false;
  refresh_limit_ = limit;
  playlists_loading_ = true;  // 讀偏好期間就顯示載入中
  changes_ |= CH_PLAYLISTS;
  std::string id = request_(Kind::ME, "auth/me", [](JsonObject) {});
  if (id.empty()) return request_playlists(0, limit);
  return true;
}

bool Protocol::request_queue_items(int offset, int limit) {
  if (state_ != ConnState::ONLINE || np_.queue_id.empty()) return false;
  if (limit < 1) limit = 20;
  if (limit > 50) limit = 50;  // 每首約 3.6 KB，50 首約 180 KB（接收上限 256 KB）
  if (offset == 0 || qentries_queue_ != np_.queue_id) {
    offset = 0;
    qentries_.clear();
  }
  qentries_queue_ = np_.queue_id;
  qentries_req_offset_ = offset;
  qentries_req_limit_ = limit;
  const std::string q = np_.queue_id;
  std::string id = request_(Kind::QUEUE_ITEMS, "player_queues/items", [&q, offset, limit](JsonObject a) {
    a["queue_id"] = q;
    a["limit"] = limit;
    a["offset"] = offset;
  });
  qentries_loading_ = !id.empty();
  qentries_error_ = id.empty() ? "送出失敗" : "";
  changes_ |= CH_QUEUE_ITEMS;
  return !id.empty();
}

bool Protocol::cmd_play_index(int index) {
  if (np_.queue_id.empty() || index < 0) return false;
  const std::string q = np_.queue_id;
  return !send_command("player_queues/play_index", [&q, index](JsonObject a) {
            a["queue_id"] = q;
            a["index"] = index;
          }).empty();
}

void Protocol::reset_tracks_() {
  if (!tracks_req_id_.empty()) {
    for (auto it = pending_.begin(); it != pending_.end(); ++it) {
      if (it->id == tracks_req_id_) {
        pending_.erase(it);
        break;
      }
    }
  }
  tracks_req_id_.clear();
  tracks_loading_ = false;
  changes_ |= CH_TRACKS;
}

bool Protocol::request_playlist_tracks(const Playlist &pl) {
  if (state_ != ConnState::ONLINE || pl.item_id.empty()) return false;
  reset_tracks_();
  tracks_.clear();
  tracks_error_.clear();
  tracks_playlist_ = pl;
  const std::string item = pl.item_id;
  std::string id = request_(Kind::TRACKS, "music/playlists/playlist_tracks", [&item](JsonObject a) {
    a["item_id"] = item;
    a["provider_instance_id_or_domain"] = "library";  // 清單來自音樂庫，由 MA 自己找對應的來源
  });
  if (id.empty()) {
    tracks_error_ = "送出失敗";
    return false;
  }
  tracks_req_id_ = id;
  tracks_loading_ = true;
  changes_ |= CH_TRACKS;
  return true;
}

void Protocol::handle_track_chunk(TrackChunk *chunk, uint32_t now_ms) {
  std::unique_ptr<TrackChunk> c(chunk);
  if (!c) return;
  last_rx_ms_ = now_ms;
  now_ms_ = now_ms;
  if (tracks_req_id_.empty() || c->message_id != tracks_req_id_) {
    stats_.rx_stale_dropped++;  // 已換清單、已逾時或舊 session
    return;
  }
  if (c->is_error) {
    std::string e = c->details.empty() ? ("error " + std::to_string(c->error_code)) : c->details;
    reset_tracks_();
    tracks_error_ = e;
    last_error_ = e;
    changes_ |= CH_ERROR;
    return;
  }
  tracks_.append(c->tracks);
  changes_ |= CH_TRACKS;
  if (c->partial) {
    for (auto &p : pending_)
      if (p.id == tracks_req_id_) p.sent_ms = now_ms;  // 還有後續：重新計時
    return;
  }
  reset_tracks_();  // 完成
}

bool Protocol::request_playlists(int offset, int limit) {
  if (state_ != ConnState::ONLINE) return false;
  if (limit < 1) limit = 20;
  if (limit > 100) limit = 100;
  playlists_req_offset_ = offset;
  playlists_req_limit_ = limit;
  playlists_loading_ = true;
  changes_ |= CH_PLAYLISTS;
  // 排序跟 MA 網頁上這位使用者選的一樣；沒選過就用伺服器預設（sort_name）
  const std::string sort = valid_sort_key(user_.playlist_sort) ? user_.playlist_sort : std::string();
  std::string id = request_(Kind::PLAYLISTS, "music/playlists/library_items", [offset, limit, &sort](JsonObject a) {
    a["limit"] = limit;
    a["offset"] = offset;
    if (!sort.empty()) a["order_by"] = sort;
  });
  if (id.empty()) playlists_loading_ = false;
  return !id.empty();
}

double Protocol::elapsed_now(uint32_t now_ms) const {
  double e = anchor_elapsed_;
  if (np_.state == PlaybackState::PLAYING) e += (double) (uint32_t) (now_ms - anchor_ms_) / 1000.0;
  if (np_.track.duration > 0 && e > np_.track.duration) e = np_.track.duration;
  if (e < 0) e = 0;
  return e;
}

}  // namespace ma
