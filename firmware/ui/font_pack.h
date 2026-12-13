#pragma once
// 字型包：從 flash 的 fontdata 分割區（tools/build_fontpack.py 產生）提供 LVGL 字型，
// 掛在編譯期字型的 fallback 上，補足簡中、日文漢字、韓文與罕用字。
// 優先用 mmap（經由 cache 讀取，不需關閉 cache）；mmap 失敗時退回 esp_partition_read。

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "esp_heap_caps.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "esphome/core/log.h"
#include "lvgl.h"

namespace ui {

class FontPack {
 public:
  static FontPack &get() {
    static FontPack fp;
    return fp;
  }

  // 開機時呼叫一次；回傳是否可用
  bool begin() {
    if (started_) return ok_;
    started_ = true;
    part_ = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, (esp_partition_subtype_t) 0x40, "fontdata");
    if (part_ == nullptr) return fail_("找不到 fontdata 分割區");
    uint8_t hdr[64];
    if (esp_partition_read(part_, 0, hdr, sizeof(hdr)) != ESP_OK) return fail_("讀取失敗");
    if (memcmp(hdr, "MAFP", 4) != 0) return fail_("尚未寫入字型包");
    uint16_t ver, count;
    uint32_t total, crc;
    memcpy(&ver, hdr + 4, 2);
    memcpy(&count, hdr + 6, 2);
    memcpy(&total, hdr + 8, 4);
    memcpy(&crc, hdr + 12, 4);
    if (ver != 1 || count == 0 || count > 4 || total > part_->size) return fail_("字型包格式不符");

    // 整包 mmap（約 11 MB）；失敗就用逐字讀取
    if (esp_partition_mmap(part_, 0, total, ESP_PARTITION_MMAP_DATA, (const void **) &map_, &map_handle_) != ESP_OK)
      map_ = nullptr;
    if (map_ != nullptr) {
      uint32_t c = esp_rom_crc32_le(0, map_ + 64, total - 64);
      if (c != crc) {
        esp_partition_munmap(map_handle_);
        map_ = nullptr;
        return fail_("字型包 CRC 錯誤");
      }
    }

    for (uint16_t i = 0; i < count; i++) {
      uint8_t t[32];
      if (esp_partition_read(part_, 64 + i * 32, t, sizeof(t)) != ESP_OK) return fail_("讀取字型表失敗");
      Font f{};
      memcpy(&f.size, t + 0, 2);
      f.bpp = t[2];
      int16_t line_h, base;
      memcpy(&line_h, t + 4, 2);
      memcpy(&base, t + 6, 2);
      memcpy(&f.count, t + 8, 4);
      uint32_t idx_off;
      memcpy(&idx_off, t + 12, 4);
      memcpy(&f.bitmap_off, t + 16, 4);
      // 索引複製到 PSRAM，查字不碰 flash
      f.index = (Entry *) heap_caps_malloc(f.count * sizeof(Entry), MALLOC_CAP_SPIRAM);
      if (f.index == nullptr) return fail_("PSRAM 不足");
      if (esp_partition_read(part_, idx_off, f.index, f.count * sizeof(Entry)) != ESP_OK) return fail_("讀取索引失敗");
      fonts_.push_back(f);
      glyphs_ += f.count;
      (void) line_h;
      (void) base;
    }
    // vector 不再變動後才設定 lv_font_t（dsc 指向元素）
    for (auto &f : fonts_) {
      f.lv.get_glyph_dsc = glyph_dsc_cb_;
      f.lv.get_glyph_bitmap = glyph_bitmap_cb_;
      f.lv.dsc = &f;
      f.lv.line_height = f.size * 3 / 2;
      f.lv.base_line = f.size / 3;
      f.lv.subpx = LV_FONT_SUBPX_NONE;
      f.lv.underline_position = -1;
      f.lv.underline_thickness = 1;
      f.lv.fallback = nullptr;
    }
    ok_ = true;
    status_ = std::to_string(glyphs_ / fonts_.size()) + " 字 × " + std::to_string(fonts_.size()) + " 種大小（" +
              (map_ ? "mmap" : "逐字讀取") + "）";
    ESP_LOGI("fontpack", "%s", status_.c_str());
    return true;
  }

  // 取得指定像素大小的字型；沒有就回 nullptr
  const lv_font_t *font(int size_px) const {
    for (const auto &f : fonts_)
      if (f.size == size_px) return &f.lv;
    return nullptr;
  }

  // 把字型包接在編譯期字型後面當 fallback
  bool attach(const lv_font_t *primary, int size_px) {
    const lv_font_t *fb = font(size_px);
    if (primary == nullptr || fb == nullptr) return false;
    const_cast<lv_font_t *>(primary)->fallback = fb;
    return true;
  }

  bool ok() const { return ok_; }
  const std::string &status() const { return status_; }

 private:
  struct __attribute__((packed)) Entry {
    uint32_t cp;
    uint32_t off;
    uint16_t adv_w;
    uint8_t box_w, box_h;
    int8_t ofs_x, ofs_y;
    uint16_t pad;
  };
  static_assert(sizeof(Entry) == 16, "Entry 大小必須是 16");

  struct Font {
    lv_font_t lv;
    uint16_t size;
    uint8_t bpp;
    uint32_t count;
    uint32_t bitmap_off;
    Entry *index;
  };

  const Entry *find_(const Font &f, uint32_t cp) const {
    uint32_t lo = 0, hi = f.count;
    while (lo < hi) {
      uint32_t mid = (lo + hi) / 2;
      if (f.index[mid].cp < cp)
        lo = mid + 1;
      else
        hi = mid;
    }
    return lo < f.count && f.index[lo].cp == cp ? &f.index[lo] : nullptr;
  }

  static bool glyph_dsc_cb_(const lv_font_t *font, lv_font_glyph_dsc_t *dsc, uint32_t letter, uint32_t) {
    const Font *f = (const Font *) font->dsc;
    const Entry *e = get().find_(*f, letter);
    if (e == nullptr) return false;
    dsc->adv_w = e->adv_w;
    dsc->box_w = e->box_w;
    dsc->box_h = e->box_h;
    dsc->ofs_x = e->ofs_x;
    dsc->ofs_y = e->ofs_y;
    dsc->bpp = f->bpp;
    dsc->is_placeholder = 0;
    return true;
  }

  static const uint8_t *glyph_bitmap_cb_(const lv_font_t *font, uint32_t letter) {
    FontPack &fp = get();
    const Font *f = (const Font *) font->dsc;
    const Entry *e = fp.find_(*f, letter);
    if (e == nullptr) return nullptr;
    uint32_t addr = f->bitmap_off + e->off;
    if (fp.map_ != nullptr) return fp.map_ + addr;
    // 逐字讀取：LVGL 取得點陣後立即繪製，單一緩衝即可
    uint32_t len = ((uint32_t) e->box_w * e->box_h * f->bpp + 7) / 8;
    if (len > sizeof(fp.buf_)) return nullptr;
    if (esp_partition_read(fp.part_, addr, fp.buf_, len) != ESP_OK) return nullptr;
    return fp.buf_;
  }

  bool fail_(const char *why) {
    status_ = why;
    ESP_LOGW("fontpack", "%s（簡中／韓文等會顯示為 □）", why);
    return false;
  }

  const esp_partition_t *part_{nullptr};
  const uint8_t *map_{nullptr};
  esp_partition_mmap_handle_t map_handle_{};
  std::vector<Font> fonts_;
  uint32_t glyphs_{0};
  bool started_{false}, ok_{false};
  std::string status_{"未初始化"};
  uint8_t buf_[2048];
};

}  // namespace ui
