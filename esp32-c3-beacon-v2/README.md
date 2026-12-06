# ESP32-C3 電波校時器 V2（測試版）

原有程式保留。本版為獨立 Arduino sketch，目標板 ESP32-C3 SuperMini，使用 Arduino-ESP32 Core 3.x 及 WiFiManager (tzapu)。

## 硬體
GPIO7 → 1 kΩ → 小型漆包線環形線圈 → GND。初始測試不需電容；不要直接短接 GPIO。原本 220 Ω 電阻在 3.3 V 下可能接近 15 mA，先採較保守的 1 kΩ。GPIO8 板載 LED 預設低有效，可依實板調整。USB 供電，近距離使用，不加功率放大器。確認當地射頻規範。

## 安裝
1. Arduino IDE 安裝 esp32 Core 3.x 與 WiFiManager，選 ESP32C3 Dev Module，USB CDC on Boot Enabled。
2. 開啟同名資料夾中的 .ino，編譯及燒錄。
3. Serial Monitor 115200，讀取裝置隨機產生的密碼及 IP。
4. 首次配網使用 JJY-Beacon-V2 AP（密碼為序列埠顯示值）；區網內以 IP 開啟網頁，帳號 admin、相同密碼。僅限可信任區網，不開放網際網路；HTTP Basic Auth 不提供傳輸加密。
5. NTP 同步後選模式，按開始，等下一個整分鐘。預設 JJY40、5 分鐘、排程關閉。每日排程依台灣時間，需手動啟用。

## 時間協定
JJY40 / JJY60 使用 JST UTC+9；BPC68.5 使用 UTC+8，網頁時間始終為 UTC+8。BPC AM 編碼依 https://en.wikipedia.org/wiki/BPC_(time_signal)，JJY 參考 https://www.nict.go.jp/en/sts/jjy_signal.html 。以載波全開/關模擬振幅調變，並非正式授時站的振幅或相位調變；未支援閏秒預告、站台識別及 BPC 額外相位碼。BPC 為實驗性功能。手錶需支援所選協定與對應居住城市。

## 驗證清單
- [ ] Arduino-ESP32 3.x 實際編譯（目前未執行）
- [ ] 示波器驗證 40/60/68.5 kHz 與各符號脈寬
- [ ] 確認上電、未校時、停止及超時均關閉 RF
- [ ] 校驗 JJY 年積日、星期、同位元及 BPC 日期、20 秒區塊、同位元
- [ ] 測試跨日、跨年、NTP 重同步與 Wi-Fi 斷線
- [ ] 測試手機網頁開始、停止、排程、重開機設定保留
- [ ] 以相容手錶近距離驗證校時結果

注意：韌體顯示發射完成不等於手錶收到。排程僅在裝置運行且時間有效時觸發，沒有補跑錯過的排程。未提供 OTA。尚未進行實機測試，請勿當成已驗證正式版。
