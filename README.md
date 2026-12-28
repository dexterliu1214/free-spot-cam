# free-spot-cam

透過逆向 SpotCam 的 GooLink / OWSP 區網直連協定，讓 **樹莓派 3**、**Mac** 與 **Windows** 都可以**完全不透過官方 `SpotCam.app`、不裝 VLC / Python / Wine、不經雲端**直接以原生 App 播放 SpotCam 攝影機畫面與聲音！

## ⭐ 共用核心架構（Option B：`core/` + 原生三平台 UI）

Mac 版、樹莓派版與 Windows 版**共用同一份零外部 JSON 相依的 C/C++ 核心**（[`core/`](core)），協定、QR Code 掃碼登入、自動更新與 PTZ 只需維護一份：

```text
core/
  ├─ freespotcam_core.h      # 純 C ABI（Swift 與 C++ 直接共用）
  └─ freespotcam_core.cpp    # JSON、RC4+Base64、UDP 探索、OWSP TCP、SPS Patch、G.711 A-law、Cloud PTZ、QR Code 編碼、掃碼網頁伺服器、GitHub 自動更新
macos/                       # 100% 原生 Swift UI（AppKit + VideoToolbox + AVAudioEngine，零 Homebrew 相依）
  ├─ Sources/CoreBridge.swift
  ├─ Sources/MediaEngine.swift
  └─ Sources/AppMain.swift
pi/                          # 100% 原生樹莓派 3 UI（libavcodec h264_v4l2m2m + SDL2 Wayland 觸控介面）
  ├─ freespotcam.cpp
  ├─ icon.png
  ├─ Makefile
  ├─ build_appimage.sh       # 打包單檔 FreeSpotCam-aarch64.AppImage（static FUSE3 runtime）
  └─ launch_pi_native.sh
windows/                     # 100% 獨立單檔 Windows .exe（Media Foundation + Direct2D + waveOut + WinHTTP）
  ├─ FreeSpotCamWin.cpp
  ├─ FreeSpotCam.ico
  ├─ FreeSpotCam.rc
  ├─ app.manifest
  └─ build.sh
```

---

## ⭐ Windows 單檔原生版（[`FreeSpotCam.exe`](FreeSpotCam.exe)，免安裝、零第三方 DLL）

[`windows/FreeSpotCamWin.cpp`](windows/FreeSpotCamWin.cpp) 連結共用核心 [`core/freespotcam_core.cpp`](core/freespotcam_core.cpp)（Windows 下使用原生 `Winsock2` / `iphlpapi` / `WinHTTP`），在 macOS 透過 `x86_64-w64-mingw32-g++ -static` 交叉編譯為單一獨立執行檔 **`FreeSpotCam.exe`（約 1.3 MB）**，只相依 Windows 10/11 系統內建 DLL（無 `libstdc++`、`libgcc`、`libwinpthread`、`libcurl`）：

- **影像解碼**：Windows 內建 Media Foundation H.264 MFT（`CLSID_CMSH264DecoderMFT`，低延遲模式 + `1088→1080` crop + 80 ms PTS jitter buffer）
- **音訊播放**：Windows 內建 `waveOut`（`8000 Hz` 單聲道 16-bit PCM，G.711 A-law 軟體音量與靜音）
- **繪圖與介面**：Direct2D + DirectWrite 深色玻璃 HUD（Per-Monitor-V2 DPI 支援），與 Mac / 樹莓派版**完全對齊**：
  - 左上狀態膠囊：連線燈號 + `1080p • FPS`
  - 右上膠囊：**置頂圖釘** + **帳號／QR Code 掃碼登入**（與 Mac / 樹莓派統一；網頁支援手機掃碼登入與離線手動輸入 `SN/UID`，完成後 3 秒自動關閉）
  - 底部置中膠囊：**喇叭圖示**（點開垂直音量滑桿與靜音）→ **PTZ 四向圖示**（有設定雲端帳號時顯示）→ **全螢幕圖示**
  - 右側 PTZ 面板：輕點 `1°`、按住（≥ 0.3 秒）連續轉動、放開即停、`P1`/`P2`/`Home`
  - 2.5 秒無操作自動隱藏 HUD，設定自動存於 `%APPDATA%\FreeSpotCam\`（`config.json`、`cloud_auth.json`、`ui_prefs.json`）
  - 快捷鍵：`F` / `F11` / `Alt+Enter` 全螢幕、`T` 置頂、`M` 靜音、`↑` / `↓` 調整音量、`Esc` 收合面板或退出全螢幕、`Q` 結束

### 交叉編譯（在 macOS）

```bash
brew install mingw-w64
./windows/build.sh
# 產出單檔 /Users/sky/Developer/free-spot-cam/FreeSpotCam.exe，並自動驗證只相依 Windows 系統 DLL
```

---

## ⭐ 自動更新與 GitHub Releases CI/CD

三個平台（macOS / Windows / 樹莓派 3）共用 [`core/freespotcam_core.cpp`](core/freespotcam_core.cpp) 的 GitHub Releases 自動更新模組（預設查詢 `dexterliu1214/free-spot-cam`）：

- **背景靜默檢查**：啟動 2 秒後自動檢查 `releases/latest`；若尚未發布 Release（HTTP 404）或離線不會跳出錯誤。
- **發現新版**：右上角顯示綠色 **下載更新圖示** 並彈出提示（macOS 亦可在選單列點 `檢查更新…`）。
- **一鍵下載替換並重啟**：
  - **macOS**：下載 `FreeSpotCam-macos-arm64.zip` → 解壓並清除 quarantine → 原子替換 `FreeSpotCam.app` 並自動重啟
  - **Windows**：下載 `FreeSpotCam.exe` → 驗證 `MZ` PE 標頭 → 透過暫存 `.cmd` 等待結束後替換並重啟
  - **Raspberry Pi 3**：下載 `FreeSpotCam-aarch64.AppImage` → 驗證 `ELF` 標頭 → 原子覆寫並自動重啟

### 發布新版本（GitHub Actions 自動編譯三平台）

已內建 [`.github/workflows/release.yml`](.github/workflows/release.yml)，只需更新 [`VERSION`](VERSION) 並推上 `v*` tag：

```bash
git tag v2.0.1
git push --tags
```

GitHub Actions 會自動平行編譯三平台檔案、產生 `SHA256SUMS.txt` 並發布至 GitHub Releases：
- `FreeSpotCam-macos-arm64.zip`
- `FreeSpotCam.exe`（自動驗證零第三方 DLL）
- `FreeSpotCam-aarch64.AppImage`（瘦身版，沿用系統 FFmpeg）

---

## ⭐ 樹莓派 3 原生獨立 C++ App（推薦：免 Python、免 VLC、免 Mac）

[`pi/freespotcam.cpp`](pi/freespotcam.cpp) 連結共用核心 [`core/freespotcam_core.cpp`](core/freespotcam_core.cpp)，編譯為專為樹莓派 3（`aarch64` Debian 13 trixie / `labwc` Wayland）打造的原生執行檔（**`h264_v4l2m2m` 硬體解碼**、SDL2 Wayland GPU 渲染、G.711 A-law 音訊與觸控 PTZ 方向盤）：

```text
SpotCam 攝影機 (YOUR_CAMERA_SN)
  ├─ UDP 1500 自動探索 (0xa007 -> 0xa008)
  └─ TCP 49000 明文 OWSP 串流
       └─ 樹莓派 3: freespotcam (84 KB 原生 C++17，單一行程)
            ├─ 修正 SPS Level 5.1 -> 4.0 + >64 KB I-frame 解析
            ├─ libavcodec h264_v4l2m2m 硬體解碼 (失敗自動退回 h264 軟解)
            ├─ SDL2 Wayland / OpenGL (IYUV 貼圖，零色彩轉換)
            └─ SDL2 Audio (8000 Hz mono G.711 A-law)
```

### 樹莓派 3 編譯與啟動

```bash
sudo apt-get update && sudo apt-get install -y libsdl2-dev libavcodec-dev libavutil-dev libswscale-dev libcurl4-openssl-dev
cd ~/free-spot-cam/pi
make && install -m 755 freespotcam ~/free-spot-cam/freespotcam
chmod +x ~/free-spot-cam/launch_pi_native.sh
~/free-spot-cam/launch_pi_native.sh        # 預設全螢幕 Wayland + mode=1 (640x360) + 觸控 UI
# 或 SPOTCAM_MODE=0 ~/free-spot-cam/launch_pi_native.sh  # 1920x1080 主串流
# 或 ~/free-spot-cam/freespotcam --windowed --show-hud   # 視窗模式且常駐顯示按鈕
# 或 ~/free-spot-cam/freespotcam --self-test 6 --mode 0  # 無頭自測（輸出 JSON）
# 或 ~/free-spot-cam/freespotcam --test-ptz              # 測試雲端 PTZ 登入與控制端點
# 或 ~/free-spot-cam/freespotcam --test-login-list       # 測試雲端登入與攝影機清單
# 或 ~/free-spot-cam/freespotcam --setup-open            # 啟動時開啟手機網頁登入設定 (port 8099)
```

### 樹莓派 3 單檔 AppImage（瘦身版 `5.2 MB`，沿用系統 FFmpeg）

預設透過 `readelf` BFS 僅打包 `freespotcam`、`SDL2`、`libcurl` 等共 **27 個函式庫**，沿用系統內建 FFmpeg（`libavcodec`/`libavutil`/`libswscale`，樹莓派 OS 桌面版已內建；Lite 版執行 `sudo apt install -y ffmpeg`），產出單一獨立檔案 **[`FreeSpotCam-aarch64.AppImage`](FreeSpotCam-aarch64.AppImage)**（**`5.2 MB`**，新版 static FUSE3 `type2-runtime`，Debian 13 trixie **免裝 `libfuse2`**）：

```bash
cd ~/free-spot-cam/pi
./build_appimage.sh                  # 預設瘦身版 (5.2 MB，沿用系統 FFmpeg)
# 或 ./build_appimage.sh --bundle-ffmpeg   # 全包離線版 (~44 MB，含 FFmpeg 與全部 codecs)

./FreeSpotCam-aarch64.AppImage                    # 雙擊／無參數：全螢幕 1080p（h264_v4l2m2m 硬解）
./FreeSpotCam-aarch64.AppImage --self-test 5      # 自測
./FreeSpotCam-aarch64.AppImage --test-ptz         # 測試雲端 PTZ
./FreeSpotCam-aarch64.AppImage --appimage-extract-and-run   # 無 FUSE 環境備援
```

設定檔讀取順序：`--config`/`--cloud-auth` → **`.AppImage` 同目錄** → `~/.config/FreeSpotCam/` → 目前目錄 → `/home/pi/free-spot-cam/`（未找到時會自動儲存至 `~/.config/FreeSpotCam/`，不會寫入唯讀掛載點）。

桌面捷徑 `~/Desktop/SpotCam.desktop` 已直接指向 `~/free-spot-cam/FreeSpotCam-aarch64.AppImage` 與自訂圖示 `icon.png`。

### 觸控螢幕 UI 操作（預設全螢幕）
啟動時自動顯示觸控按鈕列，**5 秒無操作自動隱藏**（連線中會保持顯示），**輕點畫面任意空白處**即可叫出或隱藏按鈕：

- **頂部狀態列**：左側為連線狀態指示燈與即時解析度 / FPS，右側為反鋸齒向量圖示按鈕：**帳號／QR 登入**（青色開啟中）與紅色 **關閉**按鈕
- **手機網頁登入設定**（右上帳號圖示，或未找到 `cloud_auth.json` 時自動開啟）：
  - 點選後畫面中央會顯示 **QR Code**（內建零相依 ISO/IEC 18004 Version 3-M 編碼器）與備用網址 `HTTP://<Pi-IP>:8099`（預設 port 8099，可用 `--setup-port` 變更）
  - 直接用手機相機掃描螢幕上的 QR Code 開啟設定頁，即可輸入 SpotCam 一般版帳號密碼、選擇攝影機並自動儲存（`cloud_auth.json` 權限 `0600`）
  - 儲存後會立即熱重載串流與 PTZ，並於 **3 秒後自動關閉**設定網頁（不常駐開啟 port）
- **右側 PTZ 方向控制面板**（預設隱藏，點擊底部 **PTZ 四向圖示**展開／收合）：
  - **`^` / `v` / `<` / `>`**：輕點每次轉動 `1°`；**按住不放**（≥ 0.3 秒）持續轉動、**放開即停**
  - **Home 圖示**：回到預設位置
  - **`P1` / `P2`**：前往預設點 1 / 2
- **底部置中浮動控制列（固定 `1080p` `h264_v4l2m2m` 硬解，與 Mac 版完全對齊）**：
  - **喇叭圖示**：**輕點會在正上方彈出垂直音量條**（內含 **`+`**／**`-`** 各 `±10%`、可拖曳 **`0%–100%`** 音量條與靜音圖示鈕；再點一次或點空白處收合）
  - **四向 PTZ 圖示**（有設定 `cloud_auth.json` 時顯示）：展開／收合右側方向控制面板
  - **全螢幕圖示**：切換視窗 / 全螢幕模式

> **PTZ 雲端設定檔（`cloud_auth.json`，權限建議 `chmod 600`，不會提交到 repo）**：
> - **影像與聲音**仍維持 100% 區網直連，**上下左右轉動**則透過背景非同步呼叫 SpotCam 官方雲端（`https://www.myspotcam.com/ptzcontrol/move/<uid>/<cid>`）。
> - 樹莓派路徑：`~/free-spot-cam/cloud_auth.json`
> - Mac 路徑：`~/Library/Application Support/FreeSpotCam/cloud_auth.json`
>
> ```json
> {
>   "base_url": "https://www.myspotcam.com",
>   "email": "<你的 SpotCam Email>",
>   "password": "<你的 SpotCam 密碼>",
>   "uid": "YOUR_UID",
>   "cid": "YOUR_CID"
> }
> ```

（若有接鍵盤，`F`、`1`/`2`、`M`、`R`、`Q`/`Esc` 仍可作為輔助。）

### 實測效能（樹莓派 3，`800×480` DSI-1 `labwc`）

| 方案 | 解碼器 | 顯示 | CPU | 記憶體 (RSS) |
|------|--------|------|-----|--------------|
| 舊版 Python + VLC (`360p`) | 軟解 `h264` | `gles2` | ~23%（5.5% Python + 17.5% VLC） | 雙行程（Python + VLC） |
| **新版原生 `freespotcam` (`360p`)** | **硬解 `h264_v4l2m2m`** | **Wayland / OpenGL** | **~13–15%** | **~93 MB（單一行程）** |
| **新版原生 `freespotcam` (`1080p`)** | **硬解 `h264_v4l2m2m`** | **Wayland / OpenGL** | **~53%** | **~98 MB（單一行程）** |

---

## 備選：免 Mac Python HTTP-FLV 伺服器 + VLC（[`spotcam_direct.py`](spotcam_direct.py)）

若想把串流轉發給其他裝置（例如 Home Assistant 或其他電腦的 VLC），仍可使用純 Python 標準庫客戶端 [`spotcam_direct.py`](spotcam_direct.py)：

```text
SpotCam 攝影機 (YOUR_CAMERA_SN)
  ├─ UDP 1500 自動探索 (0xa007 -> 0xa008)
  └─ TCP 49000 明文 OWSP 串流
       └─ 樹莓派 3: spotcam_direct.py (純 Python、零外部相依、零轉碼)
            ├─ 密碼推導: base64(RC4(key=sn, data=uid))
            ├─ 修正 SPS Level 5.1 -> 4.0 + 即時打包 HTTP-FLV (GOP cache)
            └─ http://127.0.0.1:8090/live.flv (mode=1 為 640×360、mode=0 為 1080p)
                 └─ VLC (--vout=gles2 --avcodec-codec=h264 --avcodec-hw=none)
```

### 在樹莓派 3 啟動

```bash
cd ~/free-spot-cam
chmod +x spotcam_direct.py play_standalone_pi.sh
./play_standalone_pi.sh      # 預設 mode=1 (640x360，最省資源)
# 或 ./play_standalone_pi.sh 0   # 1920x1080 主串流
# 或 ./play_standalone_pi.sh 1 --cli  # 無桌面用 cvlc
```

也可以單獨啟動直連串流伺服器（方便給其他裝置或 Home Assistant 拉流）：

```bash
python3 spotcam_direct.py --mode 1 --listen-host 0.0.0.0 --listen-port 8090
# 串流網址: http://<Pi-IP>:8090/live.flv
# 狀態 JSON: http://<Pi-IP>:8090/health
```

---

## ⭐ Mac 原生獨立 App（零依賴：免 `SpotCam.app`、免 VLC、免 Python）

[`FreeSpotCam.app`](FreeSpotCam.app) 現在是 **100% 原生 macOS Swift App**，內建 GooLink/OWSP 區網直連、**VideoToolbox 硬體 H.264 解碼**（`AVSampleBufferDisplayLayer`）與 **CoreAudio G.711 A-law 音訊播放**（`AVAudioEngine`），不需要安裝 VLC、Python 或 `ffmpeg`！

### 使用方式

直接雙擊專案裡的 [`FreeSpotCam.app`](FreeSpotCam.app)，或複製到「應用程式」資料夾：

```bash
cp -R /Users/sky/Developer/free-spot-cam/FreeSpotCam.app /Applications/
```

內建浮動控制列（移動滑鼠顯示，2.5 秒自動淡出；**位置與按鈕順序對齊樹莓派版**）與快捷鍵：
- **左上膠囊**：即時連線狀態燈、解析度與 FPS；**右上膠囊**：置頂、帳號與攝影機設定（`⌘,`）
- **底部控制列（固定 `1080p`）**：音量（點擊彈出垂直滑桿）→ PTZ（點擊展開右側方向鍵）→ 全螢幕切換
- **右側浮動 PTZ 方向鍵**（有設定 `cloud_auth.json` 時，點擊 HUD 列上的旋轉按鈕才展開／收合）：**`▲` / `▼` / `◀` / `▶`**、**`HOME`**、**`P1` / `P2`**（滑鼠懸停會顯示官方預設點名稱）
- **`⌘M`**：靜音 / 取消靜音（點擊 HUD 喇叭按鈕可在上方彈出**垂直音量滑桿**與靜音鈕，自動記憶音量偏好；點擊空白處或 HUD 自動隱藏時一併收合）
- **`⌘↑` / `⌘↓`**：音量提高 / 降低 **`10%`**
- **`⌘T`**：視窗置頂（Always on Top）
- **`⌘R`**：手動重新連線
- **`⌘,`**：開啟原生「SpotCam 帳號與攝影機設定」登入框（可登入、切換攝影機、登出；未設定時啟動會自動開啟）
- **`⌃⌘F`**：全螢幕播放

重新編譯 Mac App：

```bash
./macos/build.sh
```

如需自訂攝影機 `uid`/`sn`，除了修改 App 內的 `Contents/Resources/config.json`，也可以放在：
`~/Library/Application Support/FreeSpotCam/config.json`（會優先讀取）。

### 終端機備選（[`play_on_mac.sh`](play_on_mac.sh)）

```bash
./play_on_mac.sh           # 預設: mode=0 (1080p) + VLC
./play_on_mac.sh 0 mpv     # 改用 mpv 低延遲播放
./play_on_mac.sh 1 vlc     # 改看 640x360 子串流
```

### 移除官方 `SpotCam.app`（選用）

確認 `FreeSpotCam.app` 與樹莓派都運作正常後，若想徹底移除 `SpotCam.app`（包含先前累積的 2.5 GB log 與開機自啟項目）：

```bash
# 檢查是否有開機自啟 plist
ls -la ~/Library/LaunchAgents/*spotcam* 2>/dev/null
# 移除官方 App（含內部 2.5 GB logs）
rm -rf /Applications/SpotCam.app
```

---

## 備選：Mac 橋接模式（`spotcam_bridge.py`）

若需要 `ffmpeg` 轉封裝出 AAC 音訊或 HLS（`.m3u8`），仍可使用 Mac 橋接工具：

```text
SpotCam 攝影機 (YOUR_CAMERA_SN)
  └─ GooLink P2P ─▶ Mac: sptpservice (無需開啟 SpotCam.app)
                      └─ RTMP ─▶ Mac: sprtmpsrv (nginx-http-flv, :1935)
                                  ├─ /live/YOUR_CAMERA_SN (原始 H.264 + G.711)
                                  └─ ffmpeg (-c:v copy, -c:a aac)
                                       └─ /vlc/YOUR_CAMERA_SN
                                            ├─ HTTP-FLV (:8089/live?port=1935&app=vlc&stream=...)
                                            ├─ HLS      (:8089/hls/....m3u8)
                                            └─ RTMP     (:1935/vlc/...)
                                                 └─ 區網 ─▶ 樹莓派 3 VLC
```

## 特色

- 不需要開啟 `SpotCam.app` 視窗或瀏覽器，直接管理 `sptpservice`、`sprtmpsrv` 與 `ffmpeg`。
- **隔離的 `.runtime/` 工作目錄**：所有 log 與 HLS 切片都放在專案下的 `.runtime/`，不會再把 `/Applications/SpotCam.app/Contents/Resources/logs/` 塞爆。
- **自動限制 log 大小**（預設單檔 5 MB 自動 truncate，超過 2 天的日期 log 自動刪除）。
- **低 CPU 轉封裝**：影像使用 `-c:v copy` 零轉碼，只把 G.711 音訊轉成 VLC / HLS 最相容的 AAC (44.1 kHz mono, 64 kbps)。
- **自動重連與乾淨退出**：串流卡住（預設 45 秒無新流量）或子行程掛掉會自動重啟；`Ctrl+C` 會把所有子行程一併收掉，不留孤兒行程。

## Mac 端啟動方式

```bash
cd /Users/sky/Developer/free-spot-cam
python3 spotcam_bridge.py
```

若系統中還有舊的 `SpotCam.app` / `sptpservice` / `sprtmpsrv` 佔用 port，可加上 `--takeover`：

```bash
python3 spotcam_bridge.py --takeover
```

常用參數：

- `--no-aac`：不啟動 `ffmpeg`，只提供原始 `app=live` HTTP-FLV 串流。
- `--sn <攝影機序號>` / `--uid <UID>`：覆蓋 `config.json` 設定。
- `--http-port <port>` / `--stat-port <port>`：修改監聽 port。
- `--max-log-mb <MB>`：調整單一 log 檔上限。
- `--stall-timeout <秒>`：調整串流停擺多久後重啟 `sptpservice`。

## 樹莓派 3 VLC 播放方式

假設 Mac 的區網 IP 為 `192.168.1.100`（啟動 `spotcam_bridge.py` 時會自動偵測並印出實際網址）：

### 1. 直接貼指令（樹莓派 3 推薦：768×432 + `--vout=gles2` + 軟解）

```bash
vlc --vout=gles2 --avcodec-codec=h264 --avcodec-hw=none --network-caching=1500 --no-video-title-show \
  'http://192.168.1.100:8089/live?port=1935&app=pi&stream=YOUR_CAMERA_SN'
```

> 註：樹莓派 3 使用 `labwc` (Wayland) 時，預設的 `wl_dmabuf` 在 1080p 下會觸發 SIGSEGV 閃退，而 `h264_v4l2m2m` 硬解容易出現 `buffer deadlock prevented` 卡在第一格。改用 Mac 端 `h264_videotoolbox` 縮放的 `app=pi`（768×432）搭配 `--vout=gles2 --avcodec-codec=h264 --avcodec-hw=none` 最穩定且流暢。Mac 或其他高解析度裝置則可播放 `app=vlc`（1080p Level 4.0）。

### 2. 全螢幕播放

```bash
vlc --fullscreen --vout=gles2 --avcodec-codec=h264 --avcodec-hw=none --network-caching=1500 --no-video-title-show \
  'http://192.168.1.100:8089/live?port=1935&app=pi&stream=YOUR_CAMERA_SN'
```

### 3. HLS 備援（Wi-Fi 不穩時較不容易斷）

```bash
vlc --vout=gles2 --avcodec-codec=h264 --avcodec-hw=none --network-caching=1500 --no-video-title-show \
  'http://192.168.1.100:8089/hls/YOUR_CAMERA_SN.m3u8'
```

### 4. 無桌面（SSH / headless）

```bash
cvlc --avcodec-codec=h264 --avcodec-hw=none --network-caching=1500 --no-video-title-show \
  'http://192.168.1.100:8089/live?port=1935&app=pi&stream=YOUR_CAMERA_SN'
```

### 5. 使用 `play_on_pi.sh`（內建斷線自動重連）

把 [`play_on_pi.sh`](play_on_pi.sh) 複製到樹莓派 3 後執行：

```bash
chmod +x play_on_pi.sh
./play_on_pi.sh 192.168.1.100 pi YOUR_CAMERA_SN
# 模式可選: pi (預設, 768x432) | flv (1080p L4.0) | hls | raw | rtmp，最後加 --cli 可強制用 cvlc
```

## 狀態查詢與切換攝影機

- **即時串流狀態（XML）**：在 Mac 開啟 `http://127.0.0.1:1938/stat`
- **切換攝影機**：編輯 `config.json` 中的 `uid` 與 `sn`。

## 清理舊的 SpotCam.app 肥大 log（選用）

`/Applications/SpotCam.app/Contents/Resources/logs/` 先前累積了約 2.5 GB 的 log，如不需要保留可手動清理：

```bash
rm -f /Applications/SpotCam.app/Contents/Resources/logs/*.log
```
