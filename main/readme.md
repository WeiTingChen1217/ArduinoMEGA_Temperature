# Temperature Monitor

## Arduino 主程式

- 主程式：`main.ino`，目標板為 Arduino Mega 2560，搭配 ILI9481 顯示器與 DHT11（A0）。
- SD 卡 CS 使用 pin 53。
- 請將 `BG.BMP` 放在 SD 卡根目錄：尺寸必須是 480×320，24-bit、未壓縮 BMP。程式直接從 SD 卡顯示，不會把圖片存入 flash。
- SD 圖片上傳工具與操作步驟位於 `tools/SD_Uploader/`。
- 溫度使用焦橘色、濕度使用深藍色；圖表軸線與時間刻度使用深灰色。

## 時間校正工具

`timeCalibrate.py` 在 Linux 上透過序列埠讀取 Arduino 時間；與系統時間差距超過 2 分鐘時才更新。

---

## ⚙️ 系統設定流程

### 1. 安裝 Python 套件

校時工具需要 `pyserial`：

```bash
python3 -m pip install pyserial
```

### 2. Linux 排程 (cron)
- 使用 `crontab -e` 新增排程：
  ```bash
  0 * * * * cd /path/to/Temperature/main && /usr/bin/python3 timeCalibrate.py
  ```

請將 `/path/to/Temperature/main` 換成此資料夾的實際路徑。這行設定代表每小時整點執行一次；程式會在目前工作目錄的 `logs/` 建立紀錄，並保留最近三個 log 檔。

## 常見問題

### 序列埠權限

若 `/dev/ttyACM0` 出現「Permission denied」，請確認使用者在 `dialout` 群組：

```bash
sudo usermod -a -G dialout "$USER"
groups
```

加入群組後需重新登入。`timeCalibrate.py` 開啟序列埠時會重啟 Arduino，並等待 4 秒讓它完成啟動。

### 分析時鐘漂移

`log_drift.py` 可分析 Tera Term 記錄檔：

```bash
python3 log_drift.py /path/to/teraterm.log
```
