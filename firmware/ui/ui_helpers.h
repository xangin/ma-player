#pragma once
// UI 輔助：只吃 MusicAssistant 元件提供的精簡資料，不碰 JSON。
// 由 ma-player.yaml 的 esphome.includes 引入，於 LVGL 同一執行緒（ESPHome loop）使用。

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

#include "esphome/components/lvgl/lvgl_esphome.h"
#include "esphome/components/music_assistant/ma_component.h"
#include "esphome/components/online_image/online_image.h"
#include "font_pack.h"
#include "screenshot.h"

#include <vector>

namespace ui {

// ---- 文字 --------------------------------------------------------------
inline std::string fmt_time(int s) {
  if (s < 0) s = 0;
  char b[16];
  if (s >= 3600)
    snprintf(b, sizeof(b), "%d:%02d:%02d", s / 3600, (s / 60) % 60, s % 60);
  else
    snprintf(b, sizeof(b), "%d:%02d", s / 60, s % 60);
  return b;
}

// 字型缺字的總計數（診斷用）
inline uint32_t &missing_glyphs() {
  static uint32_t n = 0;
  return n;
}

// 字型（含 fallback 字型包）裡有沒有這個字
inline bool has_glyph(const lv_font_t *font, uint32_t cp) {
  lv_font_glyph_dsc_t d;
  for (const lv_font_t *f = font; f != nullptr; f = f->fallback) {
    memset(&d, 0, sizeof(d));
    if (f->get_glyph_dsc(f, &d, cp, 0) && !d.is_placeholder) return true;
  }
  return false;
}

// 把字型裡沒有的字換成「□」，避免 LVGL 畫成空白造成字距錯亂；無法解碼的 UTF-8 也換掉
inline std::string fit_text(const std::string &in, esphome::lvgl::FontEngine *fe) {
  static const char *const BOX = "\xE2\x96\xA1";  // U+25A1 □
  std::string out;
  out.reserve(in.size());
  size_t i = 0;
  while (i < in.size()) {
    uint8_t c = (uint8_t) in[i];
    uint32_t cp;
    size_t n;
    if (c < 0x80) {
      cp = c;
      n = 1;
    } else if ((c & 0xE0) == 0xC0) {
      cp = c & 0x1F;
      n = 2;
    } else if ((c & 0xF0) == 0xE0) {
      cp = c & 0x0F;
      n = 3;
    } else if ((c & 0xF8) == 0xF0) {
      cp = c & 0x07;
      n = 4;
    } else {
      out += BOX;
      i++;
      continue;
    }
    if (i + n > in.size()) {
      out += BOX;
      break;
    }
    bool ok = true;
    for (size_t k = 1; k < n; k++) {
      uint8_t cc = (uint8_t) in[i + k];
      if ((cc & 0xC0) != 0x80) {
        ok = false;
        break;
      }
      cp = (cp << 6) | (cc & 0x3F);
    }
    if (!ok) {
      out += BOX;
      i++;
      continue;
    }
    if (cp == '\n') {
      out += '\n';  // 多行文字保留換行
    } else if (cp < 0x20) {
      out += ' ';  // 其他控制字元
    } else if (fe != nullptr && !has_glyph(fe->get_lv_font(), cp)) {
      out += BOX;
      missing_glyphs()++;
    } else {
      out.append(in, i, n);
    }
    i += n;
  }
  return out;
}

inline void set_label(lv_obj_t *lbl, const std::string &text, esphome::lvgl::FontEngine *fe) {
  std::string t = fit_text(text, fe);
  const char *cur = lv_label_get_text(lbl);
  if (cur == nullptr || t != cur) lv_label_set_text(lbl, t.c_str());  // 相同不重設，避免跑馬燈重頭
}

// LONG_DOT 只有在高度固定時才會截成「…」；高度自動時 LVGL 會換行，長文字就壓到下方元件。
// 所以單行文字一律把高度設成字型行高。
inline void single_line(lv_obj_t *lbl) {
  const lv_font_t *f = lv_obj_get_style_text_font(lbl, LV_PART_MAIN);
  lv_label_set_long_mode(lbl, LV_LABEL_LONG_DOT);
  lv_obj_set_height(lbl, lv_font_get_line_height(f));
}

inline void show(lv_obj_t *o, bool visible) {
  if (visible)
    lv_obj_clear_flag(o, LV_OBJ_FLAG_HIDDEN);
  else
    lv_obj_add_flag(o, LV_OBJ_FLAG_HIDDEN);
}

inline void enable(lv_obj_t *o, bool en) {
  if (en)
    lv_obj_clear_state(o, LV_STATE_DISABLED);
  else
    lv_obj_add_state(o, LV_STATE_DISABLED);
}

// ---- 封面 ---------------------------------------------------------------
// ESPHome online_image 下載中呼叫 update() 會被忽略，所以自己記「想要的網址」與「下載中的網址」，
// 下載完成時若已換歌就丟棄並重下；沒有封面或失敗時顯示預設圖示，絕不顯示上一首的封面。
class CoverSlot {
 public:
  void bind(esphome::online_image::OnlineImage *img, lv_obj_t *widget, lv_obj_t *placeholder) {
    img_ = img;
    widget_ = widget;
    ph_ = placeholder;
  }
  void want(const std::string &url) {
    if (url == desired_) return;
    desired_ = url;
    retries_ = 0;
    if (url != shown_) {
      show(widget_, false);  // 換歌立刻收掉舊封面
      show(ph_, true);
      shown_.clear();
    }
    kick_();
  }
  // online_image 先呼叫完成／失敗回呼、之後才釋放連線；此時再 update() 會被忽略
  // （"Image already being updated"），所以回呼裡不開始下一張，交給 tick()。
  void on_finished() {
    busy_ = false;
    if (inflight_ == desired_ && !desired_.empty()) {
      lv_img_set_src(widget_, (esphome::image::Image *) img_);
      show(widget_, true);
      show(ph_, false);
      shown_ = desired_;
    }
  }
  void on_error() {
    busy_ = false;
    if (++retries_ > 2) failed_ = inflight_;  // 同一網址最多重試 2 次，之後維持預設圖示
  }
  // 每秒呼叫：補上被延後的下載；下載卡住（連線斷了卻沒有回呼）時中止重來
  void tick(uint32_t now) {
    if (busy_ && now - started_ms_ > 20000) {
      show(widget_, false);  // release() 會釋放影像緩衝，先別讓畫面再引用它
      show(ph_, true);
      shown_.clear();
      img_->release();
      busy_ = false;
      if (++retries_ > 2) failed_ = inflight_;
    }
    kick_();
  }

 private:
  void kick_() {
    if (busy_ || img_ == nullptr) return;
    if (desired_.empty() || desired_ == shown_ || desired_ == failed_) return;
    img_->set_url(desired_);
    inflight_ = desired_;
    busy_ = true;
    started_ms_ = esphome::millis();
    img_->update();
  }
  esphome::online_image::OnlineImage *img_{nullptr};
  lv_obj_t *widget_{nullptr}, *ph_{nullptr};
  std::string desired_, inflight_, shown_, failed_;
  bool busy_{false};
  uint32_t started_ms_{0};
  int retries_{0};
};

inline CoverSlot &cover_now() {
  static CoverSlot s;
  return s;
}
inline CoverSlot &cover_ctrl() {
  static CoverSlot s;
  return s;
}

// ---- 列表（播放清單、播放器共用）------------------------------------------
// 設計稿 04：左側 56×56 圓角色塊＋圖示、主文字（白）＋副文字（灰）、右側圖示
inline uint32_t item_color(const std::string &id) {
  static const uint32_t PALETTE[] = {0x8E3B4C, 0x3B4E6B, 0x5B4887, 0x3F6B57, 0x7A5A2E, 0x2E6B7A};
  uint32_t h = 2166136261u;
  for (char c : id) h = (h ^ (uint8_t) c) * 16777619u;
  return PALETTE[h % (sizeof(PALETTE) / sizeof(PALETTE[0]))];
}

enum ListKind : int { LIST_PLAYLISTS = 0, LIST_PLAYERS = 1, LIST_USERS = 2, LIST_TRACKS = 3, LIST_QUEUE = 4 };
// 列的 user_data：(索引+1)*8 + 種類；尾端列索引為 -1
constexpr int TAIL_INDEX = -1;  // 列表尾端的「載入更多／重試」

// 列被點擊時呼叫（由 YAML on_boot 設定）：參數為列索引，TAIL_INDEX 表示尾端列
inline std::function<void(int)> &on_row_click(int kind) {
  static std::function<void(int)> f[8];
  return f[kind];
}

inline void row_event_cb_(lv_event_t *e) {
  intptr_t v = (intptr_t) lv_event_get_user_data(e);
  int kind = (int) (v & 7);
  int idx = (int) (v >> 3) - 1;
  if (on_row_click(kind)) on_row_click(kind)(idx);
}

struct Row {
  std::string key;  // 決定色塊顏色
  std::string title;
  std::string subtitle;
  const char *icon;      // 色塊內圖示（MDI UTF-8）
  const char *trailing;  // 右側圖示
  bool highlight{false};
  bool dim{false};
};

inline lv_obj_t *make_label_(lv_obj_t *parent, const lv_font_t *font, uint32_t color) {
  lv_obj_t *l = lv_label_create(parent);
  lv_obj_set_style_text_font(l, font, 0);
  lv_obj_set_style_text_color(l, lv_color_hex(color), 0);
  return l;
}

inline void build_rows(lv_obj_t *list, int kind, const std::vector<Row> &rows, const char *tail, bool tail_clickable,
                       esphome::lvgl::FontEngine *body_fe, esphome::lvgl::FontEngine *icon_fe);

// 重建列表但保留捲動位置（例如「載入更多」後不跳回最上面）
inline void keep_scroll_(lv_obj_t *list, lv_coord_t y) {
  lv_obj_update_layout(list);
  lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
  lv_coord_t max = lv_obj_get_scroll_bottom(list);
  lv_obj_scroll_to_y(list, y < max ? y : (max > 0 ? max : 0), LV_ANIM_OFF);
}

// ---- 列表翻頁按鈕（取代手指捲動，避免捲動時誤觸）--------------------------------
struct ListNav {
  lv_obj_t *list{nullptr}, *up{nullptr}, *down{nullptr};
  std::function<bool()> has_more;   // 還有下一頁可載入
  std::function<void()> load_more;  // 到底後再按「下」：載入更多
};
inline ListNav &playlist_nav() {
  static ListNav n;
  return n;
}
inline ListNav &players_nav() {
  static ListNav n;
  return n;
}
inline void nav_update(ListNav &n) {
  if (n.list == nullptr) return;
  lv_obj_update_layout(n.list);
  enable(n.up, lv_obj_get_scroll_y(n.list) > 0);
  enable(n.down, lv_obj_get_scroll_bottom(n.list) > 0 || (n.has_more && n.has_more()));
}
inline void nav_scroll_end_cb_(lv_event_t *e) { nav_update(*(ListNav *) lv_event_get_user_data(e)); }
inline void nav_bind(ListNav &n, lv_obj_t *list, lv_obj_t *up, lv_obj_t *down) {
  n.list = list;
  n.up = up;
  n.down = down;
  lv_obj_clear_flag(list, LV_OBJ_FLAG_SCROLLABLE);  // 只能用按鈕翻頁
  lv_obj_add_event_cb(list, nav_scroll_end_cb_, LV_EVENT_SCROLL_END, &n);
}
// dir：-1 上一頁、+1 下一頁；一次捲 step 像素（整數列）
inline void nav_page(ListNav &n, int dir, int step) {
  if (n.list == nullptr) return;
  lv_obj_update_layout(n.list);
  const lv_coord_t y = lv_obj_get_scroll_y(n.list);
  const lv_coord_t bottom = lv_obj_get_scroll_bottom(n.list);
  if (dir > 0 && bottom <= 0) {
    if (n.has_more && n.has_more() && n.load_more) n.load_more();
    return;
  }
  lv_coord_t target = dir > 0 ? y + (step < bottom ? step : bottom) : (y > step ? y - step : 0);
  lv_obj_scroll_to_y(n.list, target, LV_ANIM_ON);
}

inline void build_rows(lv_obj_t *list, int kind, const std::vector<Row> &rows, const char *tail, bool tail_clickable,
                       esphome::lvgl::FontEngine *body_fe, esphome::lvgl::FontEngine *icon_fe) {
  const lv_coord_t keep_y = lv_obj_get_scroll_y(list);
  lv_obj_clean(list);
  const lv_font_t *body = body_fe->get_lv_font();
  const lv_font_t *icon = icon_fe->get_lv_font();
  constexpr int ROW_PITCH = 84;  // 列高 80 + 間距 4（不用 flex，ESPHome 未必編入）
  for (size_t i = 0; i < rows.size(); i++) {
    const Row &r = rows[i];
    lv_obj_t *row = lv_obj_create(list);
    lv_obj_remove_style_all(row);
    lv_obj_set_size(row, 448, 80);
    lv_obj_set_pos(row, 0, (int) i * ROW_PITCH);
    lv_obj_set_style_radius(row, 12, 0);
    lv_obj_set_style_bg_color(row, lv_color_hex(0x1B2230), 0);
    lv_obj_set_style_bg_opa(row, r.highlight ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
    lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
    lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_event_cb(row, row_event_cb_, LV_EVENT_SHORT_CLICKED, (void *) (intptr_t) (((int) i + 1) * 8 + kind));

    lv_obj_t *sq = lv_obj_create(row);
    lv_obj_remove_style_all(sq);
    lv_obj_set_size(sq, 56, 56);
    lv_obj_align(sq, LV_ALIGN_LEFT_MID, 8, 0);
    lv_obj_set_style_radius(sq, 12, 0);
    lv_obj_set_style_bg_color(sq, lv_color_hex(r.dim ? 0x3A3F4A : item_color(r.key)), 0);
    lv_obj_set_style_bg_opa(sq, LV_OPA_COVER, 0);
    lv_obj_clear_flag(sq, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *ic = make_label_(sq, icon, 0xFFFFFF);
    lv_label_set_text(ic, r.icon);
    lv_obj_center(ic);

    lv_obj_t *t = make_label_(row, body, r.dim ? 0x9AA0AA : 0xFFFFFF);
    lv_obj_set_width(t, 300);
    single_line(t);
    lv_label_set_text(t, fit_text(r.title, body_fe).c_str());
    if (r.subtitle.empty()) {
      lv_obj_align(t, LV_ALIGN_LEFT_MID, 80, 0);  // 沒有副標：主文字垂直置中
    } else {
      // 列高 80：主文字 22px（行高約 32）在上、副文字在下，不重疊
      lv_obj_align(t, LV_ALIGN_TOP_LEFT, 80, 7);
      lv_obj_t *st = make_label_(row, body, 0x9AA0AA);
      lv_obj_set_width(st, 300);
      single_line(st);
      lv_label_set_text(st, fit_text(r.subtitle, body_fe).c_str());
      lv_obj_align(st, LV_ALIGN_TOP_LEFT, 80, 41);
    }

    if (r.trailing != nullptr) {
      lv_obj_t *tr = make_label_(row, icon, r.highlight ? 0x8AB4F8 : 0x9AA0AA);
      lv_label_set_text(tr, r.trailing);
      lv_obj_align(tr, LV_ALIGN_RIGHT_MID, -8, 0);
    }
  }
  if (tail != nullptr) {
    lv_obj_t *t = lv_obj_create(list);
    lv_obj_remove_style_all(t);
    lv_obj_set_size(t, 448, 64);
    lv_obj_set_pos(t, 0, (int) rows.size() * ROW_PITCH);
    lv_obj_t *l = make_label_(t, body, tail_clickable ? 0x8AB4F8 : 0x9AA0AA);
    lv_label_set_text(l, tail);
    lv_obj_center(l);
    if (tail_clickable) {
      lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
      lv_obj_add_event_cb(t, row_event_cb_, LV_EVENT_SHORT_CLICKED, (void *) (intptr_t) kind);  // idx = -1
    }
  }
  keep_scroll_(list, keep_y);
  if (playlist_nav().list == list) nav_update(playlist_nav());
  if (players_nav().list == list) nav_update(players_nav());
}

static const char *const ICON_NOTE = "\U000F0388";
static const char *const ICON_SPEAKER = "\U000F04C3";
static const char *const ICON_CHEVRON = "\U000F0142";
static const char *const ICON_CHECK = "\U000F012C";
static const char *const ICON_ACCOUNT = "\U000F0B55";

inline void build_playlists(lv_obj_t *list, esphome::music_assistant::MusicAssistant *ma,
                            esphome::lvgl::FontEngine *body, esphome::lvgl::FontEngine *icon) {
  std::vector<Row> rows;
  for (size_t i = 0; i < ma->playlist_count(); i++) {
    const ma::Playlist *p = ma->playlist(i);
    rows.push_back(Row{p->item_id, p->name, "", ICON_NOTE, ICON_CHEVRON});  // 不顯示來源
  }
  const char *tail = nullptr;
  bool click = false;
  if (ma->playlists_loading()) {
    tail = "載入中…";
  } else if (!ma->playlists_error().empty()) {
    tail = "載入失敗，點此重試";
    click = true;
  } else if (ma->playlists_has_more()) {
    tail = "載入更多";
    click = true;
  } else if (rows.empty()) {
    tail = ma->is_online() ? "這位使用者沒有可用的播放清單" : "離線中，無法載入";
  }
  build_rows(list, LIST_PLAYLISTS, rows, tail, click, body, icon);
}

inline void build_players(lv_obj_t *list, esphome::music_assistant::MusicAssistant *ma,
                          esphome::lvgl::FontEngine *body, esphome::lvgl::FontEngine *icon) {
  std::vector<Row> rows;
  const std::string sel = ma->now_playing().player_id;
  for (const ma::Player *p : ma->visible_players()) {
    std::string sub;
    if (!p->available)
      sub = "離線";
    else if (p->state == ma::PlaybackState::PLAYING)
      sub = "播放中";
    else if (p->state == ma::PlaybackState::PAUSED)
      sub = "已暫停";
    else
      sub = "可用";
    Row r{p->player_id, p->name, sub, ICON_SPEAKER, p->player_id == sel ? ICON_CHECK : nullptr};
    r.highlight = p->player_id == sel;
    r.dim = !p->available;
    rows.push_back(r);
  }
  const char *tail = rows.empty() ? (ma->is_online() ? "沒有可控制的播放器" : "離線中") : nullptr;
  build_rows(list, LIST_PLAYERS, rows, tail, false, body, icon);
}

inline void build_users(lv_obj_t *list, esphome::music_assistant::MusicAssistant *ma,
                        esphome::lvgl::FontEngine *body, esphome::lvgl::FontEngine *icon) {
  std::vector<Row> rows;
  for (size_t i = 0; i < ma->user_count(); i++) {
    bool cur = i == ma->active_user();
    std::string sub = cur ? (ma->is_online() ? std::string("目前使用者") : ma->status_text()) : std::string("點一下切換");
    Row r{ma->user_label(i), ma->user_label(i), sub, ICON_ACCOUNT, cur ? ICON_CHECK : nullptr};
    r.highlight = cur;
    rows.push_back(r);
  }
  build_rows(list, LIST_USERS, rows, nullptr, false, body, icon);
}

// ---- 提示訊息（toast）-----------------------------------------------------
struct Toast {
  lv_obj_t *box{nullptr}, *label{nullptr};
  uint32_t until{0};
};
inline Toast &toast() {
  static Toast t;
  return t;
}
inline void show_toast(const std::string &msg, esphome::lvgl::FontEngine *fe, uint32_t ms = 4000) {
  Toast &t = toast();
  if (t.box == nullptr) return;
  lv_label_set_text(t.label, fit_text(msg, fe).c_str());
  // 放到目前畫面最上層
  lv_obj_set_parent(t.box, lv_layer_top());
  show(t.box, true);
  t.until = esphome::millis() + ms;
}
inline void toast_tick() {
  Toast &t = toast();
  if (t.box != nullptr && t.until != 0 && (int32_t) (esphome::millis() - t.until) >= 0) {
    show(t.box, false);
    t.until = 0;
  }
}

// MA 錯誤訊息轉成看得懂的中文
inline std::string friendly_error(const std::string &e) {
  if (e.find("Login failed") != std::string::npos || e.find("credentials") != std::string::npos)
    return "串流服務登入失效，請到 MA 重新登入該服務";
  if (e.find("could not be found") != std::string::npos) return "MA 找不到這首歌（可能已失效），請改選播放清單";
  if (e.find("not allowed") != std::string::npos || e.find("permission") != std::string::npos)
    return "這位使用者沒有控制權限";
  if (e.find("timeout") != std::string::npos) return "MA 沒有回應，請稍後再試";
  return "MA 回報錯誤：" + e;
}

// ---- 播放清單內頁：曲目列表（逐步建立，長清單不一次建幾百列）---------------------
struct TrackView {
  int shown{0};  // 已建立的列數
  int want{0};   // 想顯示的列數（「顯示更多」會增加）
  lv_obj_t *tail{nullptr};
};
inline TrackView &track_view() {
  static TrackView v;
  return v;
}
constexpr int TRACK_PAGE = 40;
constexpr int TRACK_PITCH = 72;

inline std::string fmt_total(int s) {
  if (s <= 0) return std::string();
  int m = (s + 30) / 60;
  if (m < 60) return std::to_string(m) + " 分鐘";
  return std::to_string(m / 60) + " 小時 " + std::to_string(m % 60) + " 分";
}

// 副標：「N 首 · 約 X 小時 Y 分」／載入中／錯誤
inline std::string tracks_subtitle(esphome::music_assistant::MusicAssistant *ma) {
  const auto &tl = ma->tracks();
  if (tl.total() == 0) {
    if (ma->tracks_loading()) return "載入中…";
    if (!ma->tracks_error().empty()) return "無法載入曲目";
    return "沒有歌曲";
  }
  std::string s = std::to_string(tl.total()) + " 首";
  std::string d = fmt_total(tl.total_duration());
  if (!d.empty()) s += " · 約 " + d;
  if (ma->tracks_loading()) s += " · 載入中…";
  return s;
}

// 歌曲列（清單內頁、佇列共用）：序號、歌名＋歌手、右側時長
inline void song_row_(lv_obj_t *list, int i, int y, const char *title, const char *artist, int duration, bool current,
                      int kind, esphome::lvgl::FontEngine *body_fe) {
  const lv_font_t *body = body_fe->get_lv_font();
  lv_obj_t *row = lv_obj_create(list);
  lv_obj_remove_style_all(row);
  lv_obj_set_size(row, 448, TRACK_PITCH - 2);
  lv_obj_set_pos(row, 0, y);
  lv_obj_set_style_radius(row, 12, 0);
  lv_obj_set_style_bg_color(row, lv_color_hex(0x1B2230), 0);
  lv_obj_set_style_bg_opa(row, current ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
  lv_obj_set_style_bg_opa(row, LV_OPA_COVER, LV_STATE_PRESSED);
  lv_obj_add_flag(row, LV_OBJ_FLAG_CLICKABLE);
  lv_obj_clear_flag(row, LV_OBJ_FLAG_SCROLLABLE);
  lv_obj_add_event_cb(row, row_event_cb_, LV_EVENT_SHORT_CLICKED, (void *) (intptr_t) ((i + 1) * 8 + kind));

  lv_obj_t *n = make_label_(row, body, current ? 0x8AB4F8 : 0x6B7280);
  lv_obj_set_width(n, 44);
  lv_obj_set_style_text_align(n, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_text(n, std::to_string(i + 1).c_str());
  lv_obj_align(n, LV_ALIGN_LEFT_MID, 2, 0);

  lv_obj_t *t = make_label_(row, body, current ? 0x8AB4F8 : 0xFFFFFF);
  lv_obj_set_width(t, 300);
  single_line(t);
  lv_label_set_text(t, fit_text(title, body_fe).c_str());
  lv_obj_align(t, LV_ALIGN_TOP_LEFT, 54, 3);

  lv_obj_t *a = make_label_(row, body, 0x9AA0AA);
  lv_obj_set_width(a, 300);
  single_line(a);
  lv_label_set_text(a, fit_text(artist, body_fe).c_str());
  lv_obj_align(a, LV_ALIGN_TOP_LEFT, 54, 35);

  if (duration > 0) {
    lv_obj_t *d = make_label_(row, body, 0x9AA0AA);
    lv_label_set_text(d, fmt_time(duration).c_str());
    lv_obj_align(d, LV_ALIGN_RIGHT_MID, -10, 0);
  }
}

// 列表尾端的提示列（可點：重試／載入更多）
inline lv_obj_t *tail_row_(lv_obj_t *list, int y, const std::string &text, bool click, int kind,
                           esphome::lvgl::FontEngine *body_fe) {
  lv_obj_t *t = lv_obj_create(list);
  lv_obj_remove_style_all(t);
  lv_obj_set_size(t, 448, 64);
  lv_obj_set_pos(t, 0, y);
  lv_obj_t *l = make_label_(t, body_fe->get_lv_font(), click ? 0x8AB4F8 : 0x9AA0AA);
  lv_obj_set_width(l, 430);
  lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
  lv_label_set_long_mode(l, LV_LABEL_LONG_WRAP);
  lv_label_set_text(l, fit_text(text, body_fe).c_str());
  lv_obj_center(l);
  if (click) {
    lv_obj_add_flag(t, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(t, row_event_cb_, LV_EVENT_SHORT_CLICKED, (void *) (intptr_t) kind);  // idx = -1
  }
  return t;
}

// ---- 佇列頁 ----
inline ListNav &queue_nav() {
  static ListNav n;
  return n;
}
inline void build_queue(lv_obj_t *list, esphome::music_assistant::MusicAssistant *ma,
                        esphome::lvgl::FontEngine *body_fe) {
  const lv_coord_t keep_y = lv_obj_get_scroll_y(list);
  lv_obj_clean(list);
  const auto &q = ma->queue_entries();
  const std::string &cur = ma->now_playing().track.queue_item_id;
  for (size_t i = 0; i < q.size(); i++)
    song_row_(list, (int) i, (int) i * TRACK_PITCH, q[i].title.c_str(), q[i].artist.c_str(), q[i].duration,
              !cur.empty() && q[i].queue_item_id == cur, LIST_QUEUE, body_fe);
  std::string tail;
  bool click = false;
  if (ma->queue_loading()) {
    tail = "載入中…";
  } else if (!ma->queue_error().empty()) {
    tail = "載入失敗，點此重試";
    click = true;
  } else if (ma->queue_has_more()) {
    tail = "載入更多";
    click = true;
  } else if (q.empty()) {
    tail = !ma->is_online() ? std::string("離線中") : !ma->has_queue() ? std::string("這個播放器沒有佇列")
                                                                       : std::string("佇列是空的");
  }
  if (!tail.empty()) tail_row_(list, (int) q.size() * TRACK_PITCH, tail, click, LIST_QUEUE, body_fe);
  keep_scroll_(list, keep_y);
  nav_update(queue_nav());
}

inline void tracks_reset(lv_obj_t *list) {
  TrackView &v = track_view();
  lv_obj_clean(list);
  lv_obj_scroll_to_y(list, 0, LV_ANIM_OFF);
  v.shown = 0;
  v.want = TRACK_PAGE;
  v.tail = nullptr;
}

// 依目前資料補建列（不重建已存在的列，捲動位置不變）
inline void tracks_render(lv_obj_t *list, esphome::music_assistant::MusicAssistant *ma,
                          esphome::lvgl::FontEngine *body_fe) {
  TrackView &v = track_view();
  const auto &tl = ma->tracks();
  const lv_font_t *body = body_fe->get_lv_font();
  if (v.tail != nullptr) {
    lv_obj_del(v.tail);
    v.tail = nullptr;
  }
  if ((int) tl.size() < v.shown) {  // 清單被換掉了
    lv_obj_clean(list);
    v.shown = 0;
  }
  const int target = std::min<int>(v.want, (int) tl.size());
  for (int i = v.shown; i < target; i++)
    song_row_(list, i, i * TRACK_PITCH, tl.title(i), tl.artist(i), tl.duration(i), false, LIST_TRACKS, body_fe);
  v.shown = target;

  std::string tail;
  bool click = false;
  if (ma->tracks_loading()) {
    tail = "載入中…";
  } else if (!ma->tracks_error().empty()) {
    tail = friendly_error(ma->tracks_error()) + "，點此重試";
    if (ma->tracks_error() == "載入逾時") tail = "載入逾時，點此重試";
    click = true;
  } else if (v.shown < (int) tl.size()) {
    tail = "顯示更多（還有 " + std::to_string(tl.size() - v.shown) + " 首）";
    click = true;
  } else if (tl.total() > tl.size()) {
    tail = "只列出前 " + std::to_string(tl.size()) + " 首（播放時會包含全部）";
  } else if (tl.size() == 0) {
    tail = ma->is_online() ? "這個清單沒有歌曲" : "離線中，無法載入";
  }
  if (!tail.empty()) v.tail = tail_row_(list, v.shown * TRACK_PITCH, tail, click, LIST_TRACKS, body_fe);
}

// ---- 開始播放後的載入遮罩：擋住操作，直到 MA 回報新曲目開始播放 ----------------------
struct Busy {
  lv_obj_t *box{nullptr};
  bool active{false};
  uint32_t t0{0};
  std::string base_item;  // 開始前的 queue item：換成新的才算開始
  bool seen_stop{false};  // 中途出現過非播放狀態（同一首重播的情況）
  uint32_t base_errors{0};
};
inline Busy &busy() {
  static Busy b;
  return b;
}
inline void busy_start(esphome::music_assistant::MusicAssistant *ma) {
  Busy &b = busy();
  if (b.box == nullptr) return;
  b.active = true;
  b.t0 = esphome::millis();
  b.base_item = ma->now_playing().track.queue_item_id;
  b.seen_stop = false;
  b.base_errors = ma->command_error_count();
  lv_obj_move_foreground(b.box);
  show(b.box, true);
}
inline void busy_stop() {
  Busy &b = busy();
  b.active = false;
  if (b.box) show(b.box, false);
}
// 每 50 ms 呼叫：0 = 沒事；1 = 已開始播放；2 = 逾時；3 = MA 回報錯誤（提示由錯誤監看負責）
inline int busy_tick(esphome::music_assistant::MusicAssistant *ma) {
  Busy &b = busy();
  if (!b.active) return 0;
  const uint32_t el = esphome::millis() - b.t0;
  if (ma->command_error_count() != b.base_errors) {
    busy_stop();
    return 3;
  }
  const auto &np = ma->now_playing();
  if (np.state != ma::PlaybackState::PLAYING) b.seen_stop = true;
  const bool started = np.state == ma::PlaybackState::PLAYING && !np.track.title.empty() &&
                       (np.track.queue_item_id != b.base_item || b.seen_stop);
  if (started && el >= 600) {
    busy_stop();
    return 1;
  }
  if (el > 25000) {
    busy_stop();
    return 2;
  }
  return 0;
}

}  // namespace ui
