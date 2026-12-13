#pragma once
// Music Assistant 狀態模型：純 C++，不依賴 ESPHome／ESP-IDF／LVGL，可在主機端單元測試。
// 只保存面板需要的精簡欄位（由 MaProtocol 依 JSON filter 解析後填入）。

#include <cstdint>
#include <string>
#include <vector>

namespace ma {

enum class PlaybackState : uint8_t { UNKNOWN, IDLE, PAUSED, PLAYING };
enum class RepeatMode : uint8_t { UNKNOWN, OFF, ONE, ALL };

// PlayerFeature（只列面板會用到的）
enum PlayerFeature : uint32_t {
  FEAT_VOLUME_SET = 1u << 0,
  FEAT_VOLUME_MUTE = 1u << 1,
  FEAT_PAUSE = 1u << 2,
  FEAT_SEEK = 1u << 3,
  FEAT_NEXT_PREVIOUS = 1u << 4,
  FEAT_SET_MEMBERS = 1u << 5,
  FEAT_POWER = 1u << 6,
};

PlaybackState parse_playback_state(const char *s);
RepeatMode parse_repeat_mode(const char *s);
uint32_t parse_feature(const char *s);
const char *playback_state_str(PlaybackState s);
const char *repeat_mode_str(RepeatMode m);

struct Player {
  std::string player_id;
  std::string name;
  bool available{false};
  bool enabled{true};
  bool hide_in_ui{false};
  PlaybackState state{PlaybackState::UNKNOWN};
  int volume_level{-1};  // -1 = 未知／不支援
  bool volume_muted{false};
  uint32_t features{0};
  std::string active_source;  // 目前來源；自己的佇列時通常等於 player_id
  std::string synced_to;      // 被同步到別的播放器（群組成員）時為 leader id
  std::vector<std::string> group_members;
  // 外部來源（非 MA 佇列）時的媒體資訊
  std::string media_title, media_artist, media_image_url;
  int media_duration{0};
  bool has(PlayerFeature f) const { return (features & f) != 0; }
};

struct Track {
  std::string queue_item_id;
  std::string title;
  std::string artist;
  std::string album;
  int duration{0};  // 秒；0 = 未知（例如電台）
  std::string image_proxy_id;
  std::string image_path;
  std::string image_provider;
  bool empty() const { return queue_item_id.empty() && title.empty(); }
  bool operator==(const Track &o) const {
    return queue_item_id == o.queue_item_id && title == o.title && artist == o.artist && album == o.album &&
           duration == o.duration && image_proxy_id == o.image_proxy_id && image_path == o.image_path;
  }
  bool operator!=(const Track &o) const { return !(*this == o); }
};

struct Queue {
  std::string queue_id;
  std::string display_name;
  bool active{false};
  bool available{false};
  int items{0};
  bool shuffle_enabled{false};
  RepeatMode repeat_mode{RepeatMode::UNKNOWN};
  int current_index{-1};
  PlaybackState state{PlaybackState::UNKNOWN};
  double elapsed_time{0};
  Track current;
  bool has_current{false};
};

struct Playlist {
  std::string item_id;
  std::string name;
  std::string uri;             // 例：library://playlist/12，play_media 直接使用
  std::string provider_label;  // 顯示用來源名稱（Apple Music／YouTube Music…）
  std::string image_proxy_id;
};

// 佇列裡的一首（player_queues/items）
struct QueueEntry {
  std::string queue_item_id;
  std::string title;
  std::string artist;
  int duration{0};
};

// provider domain → 顯示名稱
std::string provider_display_name(const std::string &domain);

struct User {
  std::string user_id;
  std::string username;
  std::string display_name;
  std::string role;
  std::vector<std::string> player_filter;  // 空 = 不限制
  std::string playlist_sort;               // MA 網頁「播放清單」頁的排序（使用者偏好），空 = 預設
  const std::string &shown_name() const { return display_name.empty() ? username : display_name; }
};

struct ServerInfo {
  std::string server_id;
  std::string server_version;
  int schema_version{0};
  int min_supported_schema_version{0};
  bool onboard_done{false};
};

// 面板目前顯示的「正在播放」，由 player + 其 active queue 推導
struct NowPlaying {
  std::string player_id;
  std::string player_name;
  std::string queue_id;  // 空 = 外部來源（無 MA 佇列可控制）
  int queue_items{0};    // 佇列曲目數；0 且沒有目前曲目 = 空佇列，按播放不會有反應
  PlaybackState state{PlaybackState::UNKNOWN};
  Track track;
  bool shuffle{false};
  RepeatMode repeat{RepeatMode::UNKNOWN};
  int volume_level{-1};
  bool volume_muted{false};
  uint32_t features{0};
  bool player_available{false};
};

class Model {
 public:
  void clear();

  // 以快照取代（players/all、player_queues/all 回應）
  void set_players(std::vector<Player> players);
  void set_queues(std::vector<Queue> queues);
  // 事件更新：回傳 true 表示有變動
  bool upsert_player(const Player &p);
  bool remove_player(const std::string &id);
  bool upsert_queue(const Queue &q);
  bool set_queue_elapsed(const std::string &queue_id, double elapsed);

  const std::vector<Player> &players() const { return players_; }
  const std::vector<Queue> &queues() const { return queues_; }
  const Player *find_player(const std::string &id) const;
  const Queue *find_queue(const std::string &id) const;

  // 選定播放器；空字串 = 自動（優先正在播放的，其次第一個可用）；NO_PLAYER = 不選（切換使用者後）
  static constexpr const char *NO_PLAYER = "-";
  void set_preferred_player(const std::string &id) { preferred_player_ = id; }
  const std::string &preferred_player() const { return preferred_player_; }
  // 實際控制目標（考慮自動選擇）
  std::string selected_player_id() const;
  // 播放器實際播放的佇列 id：同步成員跟隨 leader，active_source 指向存在的佇列時用之
  std::string resolve_queue_id(const std::string &player_id) const;
  NowPlaying now_playing() const;

 private:
  std::vector<Player> players_;
  std::vector<Queue> queues_;
  std::string preferred_player_;
};

}  // namespace ma
