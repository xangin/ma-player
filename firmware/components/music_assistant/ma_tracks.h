#pragma once
// 播放清單曲目：精簡儲存＋串流解析。
//
// MA 的 music/playlists/playlist_tracks 不分頁，每首約 3.7 KB（含 metadata），500 首就約 1.9 MB，
// 每 500 首送一則 partial 訊息。面板不能把整則訊息組起來再用 ArduinoJson 解析，
// 所以這裡用逐位元組的狀態機，只抓每首的 name、uri、duration、artists[].name，
// 記憶體只跟「抓到的文字」成正比。純 C++，可在主機端測試。

#include <ArduinoJson.h>

#include <cstddef>
#include <cstdint>
#include <string>

namespace ma {

// 以 ArduinoJson::Allocator 配置（面板上是 PSRAM）的可成長位元組緩衝
class ByteBuf {
 public:
  explicit ByteBuf(ArduinoJson::Allocator *a = nullptr) : alloc_(a) {}
  ~ByteBuf() { reset(); }
  ByteBuf(const ByteBuf &) = delete;
  ByteBuf &operator=(const ByteBuf &) = delete;
  void set_allocator(ArduinoJson::Allocator *a) { alloc_ = a; }
  bool append(const void *p, size_t n);
  void clear() { len_ = 0; }
  void reset();
  size_t size() const { return len_; }
  const uint8_t *data() const { return p_; }
  uint8_t *data() { return p_; }

 private:
  ArduinoJson::Allocator *a_() const;
  ArduinoJson::Allocator *alloc_;
  uint8_t *p_{nullptr};
  size_t len_{0}, cap_{0};
};

class TrackList {
 public:
  static constexpr size_t MAX_TRACKS = 2000;  // 超過只計數不儲存
  static constexpr size_t MAX_FIELD = 200;    // 每個欄位最多保留的位元組（UTF-8 邊界截斷）

  explicit TrackList(ArduinoJson::Allocator *a = nullptr) : text_(a), recs_(a) {}
  void set_allocator(ArduinoJson::Allocator *a) {
    text_.set_allocator(a);
    recs_.set_allocator(a);
  }
  void clear();
  // 新增一首；超過上限時只增加 total。回傳是否有儲存
  bool add(const std::string &title, const std::string &artist, const std::string &uri, int duration);
  // 把另一份清單接在後面
  void append(const TrackList &o);

  size_t size() const { return recs_.size() / sizeof(Rec); }
  size_t total() const { return total_; }  // 含未儲存的
  int total_duration() const { return total_duration_; }
  const char *title(size_t i) const { return str_(rec_(i).title); }
  const char *artist(size_t i) const { return str_(rec_(i).artist); }
  const char *uri(size_t i) const { return str_(rec_(i).uri); }
  int duration(size_t i) const { return rec_(i).duration; }

 private:
  struct Rec {
    uint32_t title, artist, uri;
    int32_t duration;
  };
  const Rec &rec_(size_t i) const { return reinterpret_cast<const Rec *>(recs_.data())[i]; }
  const char *str_(uint32_t off) const { return reinterpret_cast<const char *>(text_.data()) + off; }
  bool put_str_(const std::string &s, uint32_t *off);
  ByteBuf text_, recs_;
  size_t total_{0};
  int total_duration_{0};
};

// 一則 playlist_tracks 回應（或其中一段 partial）的解析結果
struct TrackChunk {
  explicit TrackChunk(ArduinoJson::Allocator *a = nullptr) : tracks(a) {}
  std::string message_id;
  bool partial{false};
  bool is_error{false};
  int error_code{0};
  std::string details;
  TrackList tracks;
};

// 串流解析器：begin() → feed() 若干次 → 結束後讀 chunk()。
// expected_id 非空時，一旦讀到不同的 message_id 就停止收集（省 CPU 與記憶體）。
class TrackScanner {
 public:
  explicit TrackScanner(ArduinoJson::Allocator *a = nullptr) : alloc_(a) {}
  ~TrackScanner();
  void set_allocator(ArduinoJson::Allocator *a) { alloc_ = a; }
  void begin(const std::string &expected_id);
  void feed(const char *data, size_t len);
  // 這則訊息是否是我們要的回應（message_id 相符、JSON 結構正常）
  bool matched() const;
  // 取走結果（呼叫端負責 delete）；之後需重新 begin()
  TrackChunk *take();

 private:
  enum class St : uint8_t { VALUE, OBJ_KEY_OR_END, COLON, AFTER, STR, STR_ESC, STR_U, NUM, LIT, DONE, FAIL };
  enum Key : uint8_t {
    K_OTHER, K_STOP, K_MESSAGE_ID, K_PARTIAL, K_ERROR_CODE, K_DETAILS, K_RESULT, K_NAME, K_URI, K_DURATION, K_ARTISTS
  };
  struct Frame {
    bool is_obj;
    Key key;  // 物件中目前的鍵
  };
  static constexpr int MAX_DEPTH = 24;

  void on_char_(char c);
  void begin_value_(char c);
  void end_value_();                   // 一個值結束後的路徑處理
  void on_scalar_(const std::string &v, bool is_string);  // 字串／數字／字面值
  Key classify_key_(const std::string &k) const;
  Key cur_key_() const { return depth_ > 0 ? stack_[depth_ - 1].key : K_OTHER; }
  void push_(bool is_obj);
  void pop_();
  void cap_append_(const char *s, size_t n);
  void cap_append_cp_(uint32_t cp);
  bool want_capture_() const;

  ArduinoJson::Allocator *alloc_;
  TrackChunk *chunk_{nullptr};
  std::string expected_;
  bool id_seen_{false}, id_ok_{false}, skip_{false};

  St st_{St::VALUE};
  Frame stack_[MAX_DEPTH];
  int depth_{0};
  bool str_is_key_{false};
  bool capture_{false};
  std::string cap_;  // 目前字串／數字內容（只在需要時收集）
  uint32_t u_val_{0}, u_hi_{0};
  int u_n_{0};
  char lit_first_{0};

  // 目前這首
  bool in_track_{false};
  std::string t_title_, t_uri_, t_artist_;
  int t_dur_{0};
  int artist_count_{0};
};

}  // namespace ma
