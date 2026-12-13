#include "ma_model.h"

#include <cstring>

namespace ma {

PlaybackState parse_playback_state(const char *s) {
  if (s == nullptr) return PlaybackState::UNKNOWN;
  if (strcmp(s, "playing") == 0) return PlaybackState::PLAYING;
  if (strcmp(s, "paused") == 0) return PlaybackState::PAUSED;
  if (strcmp(s, "idle") == 0) return PlaybackState::IDLE;
  return PlaybackState::UNKNOWN;
}

RepeatMode parse_repeat_mode(const char *s) {
  if (s == nullptr) return RepeatMode::UNKNOWN;
  if (strcmp(s, "off") == 0) return RepeatMode::OFF;
  if (strcmp(s, "one") == 0) return RepeatMode::ONE;
  if (strcmp(s, "all") == 0) return RepeatMode::ALL;
  return RepeatMode::UNKNOWN;
}

uint32_t parse_feature(const char *s) {
  if (s == nullptr) return 0;
  struct Map {
    const char *name;
    uint32_t bit;
  };
  static const Map MAP[] = {
      {"volume_set", FEAT_VOLUME_SET}, {"volume_mute", FEAT_VOLUME_MUTE},       {"pause", FEAT_PAUSE},
      {"seek", FEAT_SEEK},             {"next_previous", FEAT_NEXT_PREVIOUS}, {"set_members", FEAT_SET_MEMBERS},
      {"power", FEAT_POWER},
  };
  for (const auto &m : MAP)
    if (strcmp(s, m.name) == 0) return m.bit;
  return 0;
}

const char *playback_state_str(PlaybackState s) {
  switch (s) {
    case PlaybackState::PLAYING:
      return "playing";
    case PlaybackState::PAUSED:
      return "paused";
    case PlaybackState::IDLE:
      return "idle";
    default:
      return "unknown";
  }
}

const char *repeat_mode_str(RepeatMode m) {
  switch (m) {
    case RepeatMode::OFF:
      return "off";
    case RepeatMode::ONE:
      return "one";
    case RepeatMode::ALL:
      return "all";
    default:
      return "unknown";
  }
}

std::string provider_display_name(const std::string &domain) {
  struct Map {
    const char *domain;
    const char *label;
  };
  static const Map MAP[] = {
      {"apple_music", "Apple Music"}, {"ytmusic", "YouTube Music"}, {"spotify", "Spotify"},
      {"tidal", "Tidal"},             {"qobuz", "Qobuz"},           {"deezer", "Deezer"},
      {"soundcloud", "SoundCloud"},   {"plex", "Plex"},             {"jellyfin", "Jellyfin"},
      {"subsonic", "Subsonic"},       {"filesystem_local", "本機檔案"}, {"filesystem_smb", "網路芳鄰"},
      {"library", "MA 音樂庫"},       {"builtin", "MA 音樂庫"},
  };
  for (const auto &m : MAP)
    if (domain == m.domain) return m.label;
  return domain;
}

static bool same_player(const Player &a, const Player &b) {
  return a.player_id == b.player_id && a.name == b.name && a.available == b.available && a.enabled == b.enabled &&
         a.hide_in_ui == b.hide_in_ui && a.state == b.state && a.volume_level == b.volume_level &&
         a.volume_muted == b.volume_muted && a.features == b.features && a.active_source == b.active_source &&
         a.synced_to == b.synced_to && a.group_members == b.group_members && a.media_title == b.media_title &&
         a.media_artist == b.media_artist && a.media_image_url == b.media_image_url &&
         a.media_duration == b.media_duration;
}

static bool same_queue(const Queue &a, const Queue &b) {
  return a.queue_id == b.queue_id && a.display_name == b.display_name && a.active == b.active &&
         a.available == b.available && a.items == b.items && a.shuffle_enabled == b.shuffle_enabled &&
         a.repeat_mode == b.repeat_mode && a.current_index == b.current_index && a.state == b.state &&
         a.elapsed_time == b.elapsed_time && a.has_current == b.has_current && a.current == b.current;
}

void Model::clear() {
  players_.clear();
  queues_.clear();
}

void Model::set_players(std::vector<Player> players) { players_ = std::move(players); }
void Model::set_queues(std::vector<Queue> queues) { queues_ = std::move(queues); }

bool Model::upsert_player(const Player &p) {
  for (auto &x : players_) {
    if (x.player_id == p.player_id) {
      if (same_player(x, p)) return false;
      x = p;
      return true;
    }
  }
  players_.push_back(p);
  return true;
}

bool Model::remove_player(const std::string &id) {
  for (auto it = players_.begin(); it != players_.end(); ++it) {
    if (it->player_id == id) {
      players_.erase(it);
      return true;
    }
  }
  return false;
}

bool Model::upsert_queue(const Queue &q) {
  for (auto &x : queues_) {
    if (x.queue_id == q.queue_id) {
      if (same_queue(x, q)) return false;
      x = q;
      return true;
    }
  }
  queues_.push_back(q);
  return true;
}

bool Model::set_queue_elapsed(const std::string &queue_id, double elapsed) {
  for (auto &x : queues_) {
    if (x.queue_id == queue_id) {
      if (x.elapsed_time == elapsed) return false;
      x.elapsed_time = elapsed;
      return true;
    }
  }
  return false;
}

const Player *Model::find_player(const std::string &id) const {
  for (const auto &p : players_)
    if (p.player_id == id) return &p;
  return nullptr;
}

const Queue *Model::find_queue(const std::string &id) const {
  for (const auto &q : queues_)
    if (q.queue_id == id) return &q;
  return nullptr;
}

std::string Model::selected_player_id() const {
  if (preferred_player_ == NO_PLAYER) return std::string();  // 切換使用者後：等使用者自己選
  if (!preferred_player_.empty()) return preferred_player_;  // 即使離線也保留選擇
  // 自動：播放中 > 佇列裡有歌 > 第一台可用（空佇列按播放不會有反應，所以排後面）
  const Player *first_available = nullptr, *with_queue = nullptr;
  for (const auto &p : players_) {
    if (!p.enabled || p.hide_in_ui || !p.synced_to.empty()) continue;
    if (!p.available) continue;
    if (p.state == PlaybackState::PLAYING) return p.player_id;
    if (with_queue == nullptr) {
      std::string qid = resolve_queue_id(p.player_id);
      const Queue *q = qid.empty() ? nullptr : find_queue(qid);
      if (q != nullptr && (q->items > 0 || q->has_current)) with_queue = &p;
    }
    if (first_available == nullptr) first_available = &p;
  }
  if (with_queue != nullptr) return with_queue->player_id;
  return first_available ? first_available->player_id : std::string();
}

std::string Model::resolve_queue_id(const std::string &player_id) const {
  const Player *p = find_player(player_id);
  if (p == nullptr) return find_queue(player_id) ? player_id : std::string();
  // 群組成員：控制 leader 的佇列
  if (!p->synced_to.empty() && p->synced_to != p->player_id) {
    const Player *leader = find_player(p->synced_to);
    if (leader != nullptr) p = leader;
  }
  if (!p->active_source.empty() && find_queue(p->active_source) != nullptr) return p->active_source;
  // active_source 指向非 MA 佇列（外部來源，例如播放器自己的串流）時，不回傳佇列
  if (!p->active_source.empty() && p->active_source != p->player_id) return std::string();
  return find_queue(p->player_id) ? p->player_id : std::string();
}

NowPlaying Model::now_playing() const {
  NowPlaying np;
  np.player_id = selected_player_id();
  const Player *p = find_player(np.player_id);
  if (p == nullptr) return np;
  np.player_name = p->name;
  np.player_available = p->available;
  np.volume_level = p->volume_level;
  np.volume_muted = p->volume_muted;
  np.features = p->features;
  np.state = p->state;
  np.queue_id = resolve_queue_id(p->player_id);
  const Queue *q = np.queue_id.empty() ? nullptr : find_queue(np.queue_id);
  if (q != nullptr) np.queue_items = q->items;
  if (q != nullptr && q->has_current) {
    np.track = q->current;
    np.shuffle = q->shuffle_enabled;
    np.repeat = q->repeat_mode;
    if (q->state != PlaybackState::UNKNOWN) np.state = q->state;
  } else {
    // 外部來源：用播放器的 current_media
    np.track.title = p->media_title;
    np.track.artist = p->media_artist;
    np.track.duration = p->media_duration;
    np.track.image_path = p->media_image_url;
    if (q != nullptr) {
      np.shuffle = q->shuffle_enabled;
      np.repeat = q->repeat_mode;
    }
  }
  return np;
}

}  // namespace ma
