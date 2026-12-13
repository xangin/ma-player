#pragma once
// 截圖：GET /screenshot?page=<0..6>[&act=<動作>&arg=<N>] → 480×480 24-bit BMP（區網診斷用，無密碼）。
// act 是診斷用動作（例如 user＝切換使用者、open＝開啟第 N 個播放清單），先執行、等資料到齊再換頁截圖。
// 最上層（提示訊息、載入遮罩）會疊合進截圖。
// HTTP 處理在 httpd 任務；擷取畫面一定要在 LVGL 執行緒（ESPHome loop），所以用旗標＋semaphore 交接：
//   handler 設定請求 → loop 的 service() 換頁、等一個畫面週期、lv_snapshot → 通知 handler 回傳。

#include <atomic>
#include <cstring>
#include <functional>
#include <string>

#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esphome/components/web_server_base/web_server_base.h"
#include "esphome/core/hal.h"
#include "esphome/core/log.h"
#include "lvgl.h"

namespace ui {

class Screenshot : public esphome::web_server_idf::AsyncWebHandler {
 public:
  static Screenshot &get() {
    static Screenshot s;
    return s;
  }

  // page_cb：切換到指定頁面，回傳是否有該頁
  // act_cb：診斷動作，回傳要等幾毫秒再截圖（0 = 不認得這個動作）
  void begin(std::function<bool(int)> page_cb, std::function<uint32_t(const std::string &, int)> act_cb = nullptr) {
    page_cb_ = std::move(page_cb);
    act_cb_ = std::move(act_cb);
    done_ = xSemaphoreCreateBinary();
    if (esphome::web_server_base::global_web_server_base != nullptr)
      esphome::web_server_base::global_web_server_base->add_handler(this);
  }

  bool canHandle(esphome::web_server_idf::AsyncWebServerRequest *request) const override {
    return request->method() == HTTP_GET && request->url() == "/screenshot";
  }

  void handleRequest(esphome::web_server_idf::AsyncWebServerRequest *request) override {
    if (busy_.exchange(true)) {
      request->send(503, "text/plain", "busy");
      return;
    }
    want_page_ = request->hasParam("page") ? atoi(request->arg("page").c_str()) : -1;
    act_ = request->hasParam("act") ? request->arg("act") : std::string();
    if (request->hasParam("user")) {  // 舊參數：?user=N
      act_ = "user";
      act_arg_ = atoi(request->arg("user").c_str());
    } else {
      act_arg_ = request->hasParam("arg") ? atoi(request->arg("arg").c_str()) : 0;
    }
    xSemaphoreTake(done_, 0);
    stage_ = 1;  // 交給 loop
    bool ok = xSemaphoreTake(done_, pdMS_TO_TICKS(15000)) == pdTRUE && bmp_len_ > 0;
    if (ok) {
      auto *res = request->beginResponse(200, "image/bmp", bmp_, bmp_len_);
      request->send(res);
    } else {
      stage_ = 0;
      request->send(500, "text/plain", "snapshot failed");
    }
    busy_ = false;
  }

  // 在 ESPHome loop 呼叫（interval 50ms）
  void service() {
    if (stage_ == 0) return;
    const uint32_t now = esphome::millis();
    if (stage_ == 1) {  // 診斷動作（切換使用者要等重新登入、開清單要等曲目）
      wait_ = (!act_.empty() && act_cb_) ? act_cb_(act_, act_arg_) : 0;
      stage_ = 2;
      t0_ = now;
      return;
    }
    if (stage_ == 2) {
      if (now - t0_ < wait_) return;
      if (want_page_ >= 0 && page_cb_) page_cb_(want_page_);
      stage_ = 3;
      t0_ = now;
      return;
    }
    if (now - t0_ < 500) return;  // 讓換頁、on_load 與版面更新完成
    stage_ = 0;
    bmp_len_ = capture_();
    xSemaphoreGive(done_);
  }

 private:
  // 最上層（透明背景）的快照，疊合到畫面上
  void blend_top_(lv_color_t *px, int w, int h) {
    lv_obj_t *top = lv_layer_top();
    bool any = false;
    for (uint32_t i = 0; i < lv_obj_get_child_cnt(top); i++)
      if (!lv_obj_has_flag(lv_obj_get_child(top, i), LV_OBJ_FLAG_HIDDEN)) any = true;
    if (!any) return;
    lv_obj_update_layout(top);
    const uint32_t need = lv_snapshot_buf_size_needed(top, LV_IMG_CF_TRUE_COLOR_ALPHA);
    uint8_t *buf = (uint8_t *) heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
    if (buf == nullptr) return;
    lv_img_dsc_t d;
    if (lv_snapshot_take_to_buf(top, LV_IMG_CF_TRUE_COLOR_ALPHA, &d, buf, need) == LV_RES_OK &&
        (int) d.header.w == w && (int) d.header.h == h) {
      const int bpp = LV_IMG_PX_SIZE_ALPHA_BYTE;
      for (size_t i = 0; i < (size_t) w * h; i++) {
        const uint8_t *p = d.data + i * bpp;
        uint8_t a = p[bpp - 1];
        if (a == 0) continue;
        lv_color_t c;
        memcpy(&c, p, sizeof(c));
        px[i] = lv_color_mix(c, px[i], a);
      }
    }
    heap_caps_free(buf);
  }

  size_t capture_() {
    lv_obj_t *scr = lv_scr_act();
    lv_obj_update_layout(scr);
    const uint32_t need = lv_snapshot_buf_size_needed(scr, LV_IMG_CF_TRUE_COLOR);
    if (snap_ == nullptr || snap_cap_ < need) {
      heap_caps_free(snap_);
      snap_ = (uint8_t *) heap_caps_malloc(need, MALLOC_CAP_SPIRAM);
      snap_cap_ = snap_ ? need : 0;
    }
    if (snap_ == nullptr) return 0;
    lv_img_dsc_t dsc;
    if (lv_snapshot_take_to_buf(scr, LV_IMG_CF_TRUE_COLOR, &dsc, snap_, snap_cap_) != LV_RES_OK) return 0;
    const int w = dsc.header.w, h = dsc.header.h;
    const int row = (w * 3 + 3) & ~3;
    const size_t total = 54 + (size_t) row * h;
    if (bmp_ == nullptr || bmp_cap_ < total) {
      heap_caps_free(bmp_);
      bmp_ = (uint8_t *) heap_caps_malloc(total, MALLOC_CAP_SPIRAM);
      bmp_cap_ = bmp_ ? total : 0;
    }
    if (bmp_ == nullptr) return 0;
    memset(bmp_, 0, 54);
    auto put32 = [this](int o, uint32_t v) { memcpy(bmp_ + o, &v, 4); };
    auto put16 = [this](int o, uint16_t v) { memcpy(bmp_ + o, &v, 2); };
    bmp_[0] = 'B';
    bmp_[1] = 'M';
    put32(2, total);
    put32(10, 54);
    put32(14, 40);
    put32(18, w);
    put32(22, (uint32_t) -h);  // 負高度 = 由上往下
    put16(26, 1);
    put16(28, 24);
    put32(34, (uint32_t) row * h);
    lv_color_t *px = (lv_color_t *) dsc.data;
    blend_top_(px, dsc.header.w, dsc.header.h);
    for (int y = 0; y < h; y++) {
      uint8_t *d = bmp_ + 54 + (size_t) y * row;
      for (int x = 0; x < w; x++) {
        lv_color_t c = px[(size_t) y * w + x];
        uint32_t c32 = lv_color_to32(c);  // 已處理 16-bit swap
        d[x * 3 + 0] = c32 & 0xFF;
        d[x * 3 + 1] = (c32 >> 8) & 0xFF;
        d[x * 3 + 2] = (c32 >> 16) & 0xFF;
      }
    }
    return total;
  }

  std::function<bool(int)> page_cb_;
  std::function<uint32_t(const std::string &, int)> act_cb_;
  std::string act_;
  int act_arg_{0};
  uint32_t wait_{0};
  SemaphoreHandle_t done_{nullptr};
  std::atomic<bool> busy_{false};
  std::atomic<int> stage_{0};
  std::atomic<int> want_page_{-1};
  uint32_t t0_{0};
  uint8_t *snap_{nullptr}, *bmp_{nullptr};
  size_t snap_cap_{0}, bmp_cap_{0};
  volatile size_t bmp_len_{0};
};

}  // namespace ui
