# ESP32-S / NodeMCU-32S 電波校時器 V2（移植測試版）

此資料夾為獨立 Arduino sketch；原版及 C3 V2 均保留。使用 Arduino-ESP32 Core 3.x 與 WiFiManager (tzapu)。

| 開發板 | Arduino IDE Board | RF | LED |
|---|---|---|---|
| 傳統 ESP32-S / NodeMCU-32S | NodeMCU-32S 或 ESP32 Dev Module | GPIO26 | GPIO2，高有效，依板型 |
| ESP32-S3 DevKit | ESP32S3 Dev Module | GPIO7 | 預設停用 |
| ESP32-S2 DevKit | ESP32S2 Dev Module | GPIO7 | 預設停用 |

傳統 ESP32 的 GPIO6–11 通常用於 Flash，請勿接發射線圈。GPIO2 是啟動綁定腳位，勿新增影響上電電位的負載；若沒有合適板載 LED，將 LED_PIN 設為 -1。S2/S3 攝影機板或其他特殊板須核對 GPIO7 是否已被占用。

## 接線
RF GPIO → 1 kΩ → 小型漆包線空心線圈 → GND。USB 供電，先以 1–5 cm 測試，不必先加共振電容或功率放大器。遵守當地射頻規範。

## 安裝
選擇正確開發板，安裝 WiFiManager，開啟同名 .ino，編譯燒錄。序列埠 115200 讀取隨機密碼與 IP。首次配網熱點 JJY-Beacon-ESP32；登入區網網頁帳號 admin，密碼同序列埠。S2/S3 原生 USB 視板型啟用 USB CDC on Boot。勿將 HTTP 管理介面暴露至網際網路。

## 範圍與限制
保留 C3 V2 的 JJY40/60、實驗性 BPC、NTP、手動開始/停止、每日排程及網頁設定。此提交僅移植硬體腳位及狀態 LED，不包含 GPTimer、發射前強制 NTP 或獨立單調時間基準等後續改良。尚未實際編譯或測量 PWM 頻率、脈寬及手錶接收結果。BPC 編碼仍需獨立驗證。預設 5 分鐘、排程停用。詳見 ../esp32-c3-beacon-v2/README.md。
