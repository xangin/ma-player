#include "ma_tracks.h"

#include <cstdlib>
#include <cstring>

namespace ma {

// 截掉字串尾端不完整的 UTF-8 序列（長度上限截斷後使用）
static void utf8_trim_tail(std::string &s) {
  size_t n = s.size();
  if (n == 0) return;
  size_t i = n;
  int back = 0;
  while (i > 0 && back < 4) {
    uint8_t c = (uint8_t) s[i - 1];
    back++;
    if ((c & 0xC0) != 0x80) {  // 找到起始位元組
      size_t need = c < 0x80 ? 1 : (c & 0xE0) == 0xC0 ? 2 : (c & 0xF0) == 0xE0 ? 3 : (c & 0xF8) == 0xF0 ? 4 : 1;
      if ((size_t) back < need) s.resize(i - 1);
      return;
    }
    i--;
  }
}

// ---------------------------------------------------------------------------
ArduinoJson::Allocator *ByteBuf::a_() const {
  return alloc_ ? alloc_ : ArduinoJson::detail::DefaultAllocator::instance();
}

bool ByteBuf::append(const void *p, size_t n) {
  if (len_ + n > cap_) {
    size_t cap = cap_ ? cap_ : 4096;
    while (cap < len_ + n) cap *= 2;
    void *np = p_ ? a_()->reallocate(p_, cap) : a_()->allocate(cap);
    if (np == nullptr) return false;
    p_ = static_cast<uint8_t *>(np);
    cap_ = cap;
  }
  if (n) memcpy(p_ + len_, p, n);
  len_ += n;
  return true;
}

void ByteBuf::reset() {
  if (p_) a_()->deallocate(p_);
  p_ = nullptr;
  len_ = cap_ = 0;
}

// ---------------------------------------------------------------------------
void TrackList::clear() {
  text_.reset();
  recs_.reset();
  total_ = 0;
  total_duration_ = 0;
}

bool TrackList::put_str_(const std::string &s0, uint32_t *off) {
  std::string s = s0;
  if (s.size() > MAX_FIELD) {
    s.resize(MAX_FIELD);
    utf8_trim_tail(s);
  }
  *off = (uint32_t) text_.size();
  return text_.append(s.c_str(), s.size() + 1);
}

bool TrackList::add(const std::string &title, const std::string &artist, const std::string &uri, int duration) {
  total_++;
  if (duration > 0) total_duration_ += duration;
  if (size() >= MAX_TRACKS) return false;
  Rec r{};
  r.duration = duration > 0 ? duration : 0;
  if (!put_str_(title, &r.title) || !put_str_(artist, &r.artist) || !put_str_(uri, &r.uri)) return false;
  return recs_.append(&r, sizeof(r));
}

void TrackList::append(const TrackList &o) {
  int stored_dur = 0;
  for (size_t i = 0; i < o.size(); i++) {
    add(o.title(i), o.artist(i), o.uri(i), o.duration(i));
    stored_dur += o.duration(i);
  }
  total_ += o.total_ - o.size();
  total_duration_ += o.total_duration_ - stored_dur;
}

// ---------------------------------------------------------------------------
TrackScanner::~TrackScanner() { delete chunk_; }

void TrackScanner::begin(const std::string &expected_id) {
  delete chunk_;
  chunk_ = new TrackChunk(alloc_);
  expected_ = expected_id;
  id_seen_ = id_ok_ = skip_ = false;
  st_ = St::VALUE;
  depth_ = 0;
  str_is_key_ = capture_ = false;
  cap_.clear();
  u_val_ = u_hi_ = 0;
  u_n_ = 0;
  in_track_ = false;
}

bool TrackScanner::matched() const { return chunk_ != nullptr && id_seen_ && id_ok_; }

TrackChunk *TrackScanner::take() {
  TrackChunk *c = chunk_;
  chunk_ = nullptr;
  if (c != nullptr && st_ != St::DONE && !c->is_error) {
    // 訊息沒有完整結束（截斷或格式錯誤）：當成錯誤交給上層
    c->is_error = true;
    c->details = "track list parse error";
  }
  return c;
}

void TrackScanner::feed(const char *data, size_t len) {
  if (chunk_ == nullptr) return;
  for (size_t i = 0; i < len; i++) {
    if (st_ == St::DONE || st_ == St::FAIL) return;
    on_char_(data[i]);
  }
}

static bool is_ws(char c) { return c == ' ' || c == '\n' || c == '\r' || c == '\t'; }

void TrackScanner::push_(bool is_obj) {
  if (depth_ >= MAX_DEPTH) {
    st_ = St::FAIL;
    return;
  }
  stack_[depth_++] = Frame{is_obj, K_OTHER};
}

void TrackScanner::pop_() {
  // 關閉的是一首歌的物件 → 存起來
  const bool track_obj = depth_ == 3 && stack_[2].is_obj && !stack_[1].is_obj && stack_[0].key == K_RESULT;
  if (track_obj && in_track_ && !skip_) {
    chunk_->tracks.add(t_title_, t_artist_, t_uri_, t_dur_);
    in_track_ = false;
  }
  depth_--;
}

TrackScanner::Key TrackScanner::classify_key_(const std::string &k) const {
  if (depth_ == 1) {
    if (k == "message_id") return K_MESSAGE_ID;
    if (k == "partial") return K_PARTIAL;
    if (k == "error_code") return K_ERROR_CODE;
    if (k == "details") return K_DETAILS;
    if (k == "result") return K_RESULT;
    if (k == "event" || k == "server_version") return K_STOP;  // 事件／server info：不是我們要的
    return K_OTHER;
  }
  if (depth_ == 3 && stack_[0].key == K_RESULT && !stack_[1].is_obj) {
    if (k == "name") return K_NAME;
    if (k == "uri") return K_URI;
    if (k == "duration") return K_DURATION;
    if (k == "artists") return K_ARTISTS;
    return K_OTHER;
  }
  if (depth_ == 5 && stack_[0].key == K_RESULT && !stack_[1].is_obj && stack_[2].key == K_ARTISTS &&
      !stack_[3].is_obj && k == "name")
    return K_NAME;
  return K_OTHER;
}

bool TrackScanner::want_capture_() const {
  if (depth_ == 0 || !stack_[depth_ - 1].is_obj) return false;
  Key k = stack_[depth_ - 1].key;
  if (depth_ == 1) return k == K_MESSAGE_ID || k == K_PARTIAL || k == K_ERROR_CODE || k == K_DETAILS;
  if (skip_) return false;
  if (depth_ == 3) return k == K_NAME || k == K_URI || k == K_DURATION;
  if (depth_ == 5) return k == K_NAME && artist_count_ < 3;
  return false;
}

void TrackScanner::cap_append_(const char *s, size_t n) {
  const size_t lim = str_is_key_ ? 32 : TrackList::MAX_FIELD + 4;
  if (cap_.size() + n <= lim) cap_.append(s, n);
}

void TrackScanner::cap_append_cp_(uint32_t cp) {
  char b[4];
  size_t n;
  if (cp < 0x80) {
    b[0] = (char) cp;
    n = 1;
  } else if (cp < 0x800) {
    b[0] = (char) (0xC0 | (cp >> 6));
    b[1] = (char) (0x80 | (cp & 0x3F));
    n = 2;
  } else if (cp < 0x10000) {
    b[0] = (char) (0xE0 | (cp >> 12));
    b[1] = (char) (0x80 | ((cp >> 6) & 0x3F));
    b[2] = (char) (0x80 | (cp & 0x3F));
    n = 3;
  } else {
    b[0] = (char) (0xF0 | (cp >> 18));
    b[1] = (char) (0x80 | ((cp >> 12) & 0x3F));
    b[2] = (char) (0x80 | ((cp >> 6) & 0x3F));
    b[3] = (char) (0x80 | (cp & 0x3F));
    n = 4;
  }
  cap_append_(b, n);
}

void TrackScanner::end_value_() { st_ = depth_ == 0 ? St::DONE : St::AFTER; }

void TrackScanner::on_scalar_(const std::string &v0, bool is_string) {
  (void) is_string;
  if (depth_ == 0 || !stack_[depth_ - 1].is_obj) return;
  std::string v = v0;
  utf8_trim_tail(v);
  Key k = stack_[depth_ - 1].key;
  if (depth_ == 1) {
    switch (k) {
      case K_MESSAGE_ID:
        chunk_->message_id = v;
        id_seen_ = true;
        id_ok_ = expected_.empty() || v == expected_;
        if (!id_ok_) {
          skip_ = true;
          st_ = St::DONE;  // 不是我們等的回應：後面不用再看
        }
        break;
      case K_PARTIAL:
        chunk_->partial = !v.empty() && v[0] == 't';
        break;
      case K_ERROR_CODE:
        chunk_->is_error = true;
        chunk_->error_code = atoi(v.c_str());
        break;
      case K_DETAILS:
        chunk_->details = v;
        break;
      default:
        break;
    }
    return;
  }
  if (skip_) return;
  if (depth_ == 3) {
    if (k == K_NAME) t_title_ = v;
    else if (k == K_URI) t_uri_ = v;
    else if (k == K_DURATION) t_dur_ = (int) atof(v.c_str());
  } else if (depth_ == 5 && k == K_NAME && artist_count_ < 3) {
    if (!t_artist_.empty()) t_artist_ += ", ";
    t_artist_ += v;
    artist_count_++;
  }
}

void TrackScanner::begin_value_(char c) {
  if (c == '{') {
    // 結果陣列裡的新元素 = 一首歌
    if (depth_ == 2 && !stack_[1].is_obj && stack_[0].key == K_RESULT) {
      in_track_ = true;
      t_title_.clear();
      t_uri_.clear();
      t_artist_.clear();
      t_dur_ = 0;
      artist_count_ = 0;
    }
    push_(true);
    if (st_ != St::FAIL) st_ = St::OBJ_KEY_OR_END;
  } else if (c == '[') {
    push_(false);
    if (st_ != St::FAIL) st_ = St::VALUE;
  } else if (c == '"') {
    str_is_key_ = false;
    capture_ = want_capture_();
    cap_.clear();
    u_hi_ = 0;
    st_ = St::STR;
  } else if (c == '-' || (c >= '0' && c <= '9')) {
    capture_ = want_capture_();
    cap_.assign(1, c);
    st_ = St::NUM;
  } else if (c == 't' || c == 'f' || c == 'n') {
    lit_first_ = c;
    st_ = St::LIT;
  } else {
    st_ = St::FAIL;
  }
}

void TrackScanner::on_char_(char c) {
  switch (st_) {
    case St::VALUE:
      if (is_ws(c)) return;
      if (c == ']' && depth_ > 0 && !stack_[depth_ - 1].is_obj) {  // 空陣列
        pop_();
        end_value_();
        return;
      }
      begin_value_(c);
      return;

    case St::OBJ_KEY_OR_END:
      if (is_ws(c)) return;
      if (c == '"') {
        str_is_key_ = true;
        capture_ = true;
        cap_.clear();
        u_hi_ = 0;
        st_ = St::STR;
      } else if (c == '}') {
        pop_();
        end_value_();
      } else {
        st_ = St::FAIL;
      }
      return;

    case St::COLON:
      if (is_ws(c)) return;
      st_ = c == ':' ? St::VALUE : St::FAIL;
      return;

    case St::AFTER:
      if (is_ws(c)) return;
      if (depth_ == 0) {
        st_ = St::FAIL;
        return;
      }
      if (c == ',') {
        st_ = stack_[depth_ - 1].is_obj ? St::OBJ_KEY_OR_END : St::VALUE;
      } else if (c == '}' && stack_[depth_ - 1].is_obj) {
        pop_();
        end_value_();
      } else if (c == ']' && !stack_[depth_ - 1].is_obj) {
        pop_();
        end_value_();
      } else {
        st_ = St::FAIL;
      }
      return;

    case St::STR:
      if (c == '"') {
        if (u_hi_) {
          if (capture_) cap_append_cp_(0xFFFD);
          u_hi_ = 0;
        }
        if (str_is_key_) {
          Key k = classify_key_(cap_);
          stack_[depth_ - 1].key = k;
          if (k == K_STOP) {
            st_ = St::DONE;
            return;
          }
          st_ = St::COLON;
        } else {
          if (capture_) on_scalar_(cap_, true);
          if (st_ == St::STR) end_value_();
        }
        return;
      }
      if (c == '\\') {
        st_ = St::STR_ESC;
        return;
      }
      if (u_hi_) {  // 高位代理後面沒有接低位
        if (capture_) cap_append_cp_(0xFFFD);
        u_hi_ = 0;
      }
      if (capture_) cap_append_(&c, 1);
      return;

    case St::STR_ESC: {
      st_ = St::STR;
      char out = 0;
      switch (c) {
        case '"': out = '"'; break;
        case '\\': out = '\\'; break;
        case '/': out = '/'; break;
        case 'b': case 'f': case 'n': case 'r': case 't': out = ' '; break;
        case 'u':
          u_val_ = 0;
          u_n_ = 0;
          st_ = St::STR_U;
          return;
        default: out = c; break;
      }
      if (u_hi_) {
        if (capture_) cap_append_cp_(0xFFFD);
        u_hi_ = 0;
      }
      if (capture_) cap_append_(&out, 1);
      return;
    }

    case St::STR_U: {
      int v;
      if (c >= '0' && c <= '9') v = c - '0';
      else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
      else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
      else {
        st_ = St::FAIL;
        return;
      }
      u_val_ = (u_val_ << 4) | (uint32_t) v;
      if (++u_n_ < 4) return;
      st_ = St::STR;
      if (u_val_ >= 0xD800 && u_val_ <= 0xDBFF) {
        if (u_hi_ && capture_) cap_append_cp_(0xFFFD);
        u_hi_ = u_val_;
      } else if (u_val_ >= 0xDC00 && u_val_ <= 0xDFFF) {
        if (capture_) cap_append_cp_(u_hi_ ? 0x10000 + ((u_hi_ - 0xD800) << 10) + (u_val_ - 0xDC00) : 0xFFFD);
        u_hi_ = 0;
      } else {
        if (u_hi_ && capture_) cap_append_cp_(0xFFFD);
        u_hi_ = 0;
        if (capture_) cap_append_cp_(u_val_ < 0x20 ? ' ' : u_val_);
      }
      return;
    }

    case St::NUM:
      if ((c >= '0' && c <= '9') || c == '.' || c == 'e' || c == 'E' || c == '+' || c == '-') {
        if (capture_ && cap_.size() < 24) cap_ += c;
        return;
      }
      if (capture_) on_scalar_(cap_, false);
      if (st_ != St::NUM) return;  // on_scalar_ 已決定停止
      end_value_();
      on_char_(c);
      return;

    case St::LIT:
      if (c >= 'a' && c <= 'z') return;
      if (want_capture_()) on_scalar_(std::string(1, lit_first_), false);
      if (st_ != St::LIT) return;
      end_value_();
      on_char_(c);
      return;

    case St::DONE:
    case St::FAIL:
      return;
  }
}

}  // namespace ma
