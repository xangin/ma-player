# ma-player

GUITION ESP32-S3-4848S040（4 吋 480×480 觸控面板）的 [Music Assistant](https://music-assistant.io/) 播放控制器韌體。

- 面板直接用 WebSocket 連 Music Assistant（`ws://<MA>:8095/ws`），**不需要 Home Assistant**，也不用中介 Gateway。
- 用 ESPHome 2025.11.5、LVGL 8.4 加上自寫的 C++ 元件 `music_assistant` 完成。

## 功能介紹

| 大封面（待機） | 控制頁 |
|---|---|
| ![大封面](docs/screenshots/01_standby.png) | ![控制頁](docs/screenshots/02_control.png) |

**大封面頁**
- 顯示 340×340 封面、歌名與歌手。
- 底部可以播放／暫停、切換上下首、調整音量 ±3%。
- 點封面任何地方進入控制頁。

**控制頁**
- 播放進度與時間。
- 隨機、上一首、播放／暫停、下一首、重複。
- 音量滑桿、靜音、±3% 微調。
- 上方切換播放器、進入設定、切換使用者。
- 下方開啟佇列或播放清單。

| 佇列 | 播放清單 |
|---|---|
| ![佇列](docs/screenshots/03_queue.png) | ![播放清單](docs/screenshots/04_playlists.png) |

**佇列**
- 列出目前播放器的佇列，標出正在播放的曲目。
- 點一下就跳到那一首。

**播放清單**
- 列出 MA 媒體庫的播放清單，用上下鍵翻頁。
- 排序跟你在 MA 網頁設定的一樣。
- 右上角可以重新與 MA 同步清單和排序。

| 播放清單內容 | 播放器 |
|---|---|
| ![播放清單內容](docs/screenshots/05_playlist_tracks.png) | ![播放器](docs/screenshots/06_players.png) |

**播放清單內容**
- 顯示曲目數與總長度。
- 可以「立即播放」整份清單，或「加入佇列」。
- 也可以從任一首開始播。

**播放器**
- 列出這位使用者可用的播放器，選一台就控制它。

| 切換使用者 | 設定 |
|---|---|
| ![切換使用者](docs/screenshots/07_users.png) | ![設定](docs/screenshots/08_settings.png) |

**切換使用者**
- 可以設定兩位 MA 使用者。
- 每位只看得到 MA 允許他使用的播放器與清單（由 MA 伺服器端過濾）。

**設定**
- 螢幕亮度、待機畫面亮度。
- 閒置多久回到大封面。
- 沒播放時多久關閉螢幕；關螢幕前會先切回控制頁，觸碰就能喚醒。
- 重新連線，並顯示連線、IP 與韌體版本。

**其他**
- 字型包放在 flash 上：繁中、簡中、日文、韓文的歌名都能正確顯示。
- 封面依元件尺寸下載、縮放；下載卡住時會自動重試。
- 斷線時用指數退避自動重連，畫面保留最後的資料。
- 區網診斷網頁 `http://<面板 IP>/`：
  - MA 連線狀態、記憶體、Wi-Fi、晶片溫度、版本
  - 網頁上傳韌體、重開機
  - 遠端截圖 `/screenshot?page=N`

## 硬體

- GUITION ESP32-S3-4848S040：ESP32-S3、16 MB flash、8 MB PSRAM、ST7701S 480×480、GT911 觸控。

## 建置與燒錄

### 1. 準備 MA 使用者與 Token

1. 用管理員登入 MA 網頁 → 設定 → 使用者，新增使用者，角色選 **User**。Guest 只能看，不能控制。
2. 需要限制這位使用者能用的播放器或音樂來源時，設定 player filter／provider filter。
3. 用這位使用者登入 MA 網頁 → 個人資料 → 長效 Token → 建立。

### 2. 設定 secrets

```bash
cp firmware/secrets.example.yaml firmware/secrets.yaml
```

編輯 `firmware/secrets.yaml`，填入 Wi-Fi、MA 網址與 Token。

`secrets.yaml` 已列入 `.gitignore`。Token 會編進韌體，**不要分享編好的 bin**。

### 3. 第一次燒錄（USB）

這個專案用自訂分割表：兩個 2 MB OTA 分割區，加上 11.8 MB 字型資料區。分割表不能透過 OTA 更換，所以第一次一定要用 USB 燒錄。

先備份原廠 flash（建議）：

```bash
esptool --chip esp32s3 --port /dev/cu.usbmodemXXXX read_flash 0 0x1000000 guition-4848s040-original.bin
```

編譯並燒錄（ESPHome 版本請用 **2025.11.5**）：

```bash
esphome run firmware/ma-player.yaml --device /dev/cu.usbmodemXXXX
```

板子沒有自動進入下載模式時：按住 BOOT，再按一下 RST，然後放開 BOOT。

### 4. 寫入字型包（USB，只需一次）

產生字型包：

```bash
python tools/build_fontpack.py firmware/build/fontpack.bin
```

寫入字型包：

```bash
esptool --chip esp32s3 --port /dev/cu.usbserial-XXXX -b 460800 write_flash 0x410000 firmware/build/fontpack.bin
```

- 兩個工具都需要 `freetype-py`，用 ESPHome 所在的 Python 環境執行即可。
- 板子的 USB 轉序列晶片在 921600 baud 會失敗，請用 460800，大約 3 分鐘。
- 沒寫字型包也能用，只是簡中、日文漢字和韓文會顯示成「□」。

### 5. 之後的更新

可以用 OTA 更新：

```bash
esphome run firmware/ma-player.yaml --device ma-player.local
```

也可以在診斷網頁上傳 `firmware.ota.bin`。

改了介面文字後，要先重新產生編譯期字集：

```bash
python tools/gen_glyphs.py
```

> OTA 與診斷網頁沒有設密碼，只適合在可信任的家用區網使用。

## 檔案結構

| 路徑 | 內容 |
|---|---|
| `firmware/ma-player.yaml` | 主設定：連線、各頁畫面、設定、腳本 |
| `firmware/hardware/guition-4848s040.yaml` | 板子硬體：螢幕、觸控、背光、PSRAM |
| `firmware/components/music_assistant/` | Music Assistant WebSocket 協定與資料模型（C++） |
| `firmware/ui/` | UI 輔助（列表、封面載入、提示）、字型包讀取、截圖端點 |
| `firmware/fonts/` | Noto Sans TC、Droid Sans Fallback、Material Design Icons、介面字集 |
| `tools/` | 產生介面字集與字型包的工具 |

## 授權

程式碼以 [MIT](LICENSE) 授權釋出。字型與第三方材料依各自授權，詳見 [NOTICE](NOTICE)。
