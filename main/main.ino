#include <LCDWIKI_GUI.h>
#include <LCDWIKI_KBV.h>
#include <DHT.h>
#include <SD.h>
#include <SPI.h>
#include <RTClib.h>
#include <Arduino_FreeRTOS.h>
#include <semphr.h>
#include <stddef.h>
#include "reading_font.h"


LCDWIKI_KBV mylcd(ILI9481, 40, 38, 39, -1, 41);
// 放在全域
const char FILENAME[] = "temp.csv";


#define BLACK   0x0000
#define WHITE   0xFFFF
#define TEMP_COLOR 0xE500
#define HUM_COLOR  0x001F
#define DARK_GRAY  0x5AEB
#define TEXT_COLOR DARK_GRAY
#define AXIS_COLOR DARK_GRAY
#define RED     0xF800

#define DHTPIN A0
#define DHTTYPE DHT11
DHT dht(DHTPIN, DHTTYPE);

const int chipSelect = 53;
const int MAX_RECORDS = 720;
const uint32_t GRAPH_WINDOW_SECONDS = 12UL * 60UL * 60UL;
volatile bool topLineNeedsRedraw = true;

int GRAPH_X = 85;
int GRAPH_Y = 80;
int GRAPH_W = 0;
int GRAPH_H = 160;
int GRAPH_BOTTOM = 0;
const int GRAPH_PLOT_HEIGHT = 160;
// 軸線下緣到螢幕底：時間軸標籤與最底列的燒錄時間。
const int GRAPH_TIME_LABEL_H = 42;

#define TEMP_MIN 20
#define TEMP_MAX 30
#define HUM_MIN 45
#define HUM_MAX 80

DateTime start_time;
DateTime burn_time;
unsigned long start_millis;
const char LAST_TIME_FILE[] = "lasttime.txt";  // 存啟動時間
const char BURN_TIME_FILE[] = "burntime.txt";


#define BUTTON_PIN A2

volatile bool button_pressed = false;
bool screen_on = true;

struct Record {
  DateTime time;
  float temp;
  float hum;
};

SemaphoreHandle_t sdMutex;
SemaphoreHandle_t lcdMutex;


#define DISPLAY_TASK_SIZE 1280
#define RECORD_TASK_SIZE 1280
#define BUTTON_TASK_SIZE 768
#define GRAPH_POINT_MAX 256
#define TRIM_MARGIN 50
const char CSV_HEADER[] = "Timestamp,Temperature_C,Humidity_%";
const char TEMP_NAME[] = "temp.tmp";
const char TRIM_READY[] = "trim.rdy";
const char BACKGROUND_BMP[] = "BG.BMP";

// 只留畫面上看得到的那段。畫線時不再握著 SD 鎖，也不用 String。
int16_t graphTemp10[GRAPH_POINT_MAX];
uint8_t graphHum[GRAPH_POINT_MAX];
uint8_t graphX[GRAPH_POINT_MAX];
volatile bool graphDirty = true;

static char sdBlock[128];
static uint16_t backgroundRow[240];

enum TimeAdjustMode { NONE, ADJUST_MINUTE, ADJUST_HOUR };
TimeAdjustMode adjustMode = NONE;

unsigned long adjustStartMillis = 0;
DateTime adjustTime;  // 暫存調整中的時間

bool force_set_compile_time = false;

static void loadOrUpdateBurnTime();
static void drawBurnTimeLabelUnlocked();
static bool drawBackgroundRegion(int x, int y, int width, int height);

static bool takeSd(uint16_t timeoutMs) {
  return xSemaphoreTake(sdMutex, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
}

static void giveSd() {
  xSemaphoreGive(sdMutex);
}

static bool takeLcd(uint16_t timeoutMs) {
  return xSemaphoreTake(lcdMutex, pdMS_TO_TICKS(timeoutMs)) == pdTRUE;
}

static void giveLcd() {
  xSemaphoreGive(lcdMutex);
}

static void yieldWhileSdBusy() {
  if (xTaskGetSchedulerState() == taskSCHEDULER_RUNNING) {
    vTaskDelay(1);
  }
}

static uint16_t readBmp16(File& file) {
  int low = file.read();
  int high = file.read();
  if (low < 0 || high < 0) return 0xFFFF;
  return (uint16_t)low | ((uint16_t)high << 8);
}

static uint32_t readBmp32(File& file) {
  uint32_t low = readBmp16(file);
  uint32_t high = readBmp16(file);
  return low | (high << 16);
}

static bool drawBackgroundRegion(int x, int y, int regionWidth, int regionHeight) {
  int screenWidth = mylcd.Get_Display_Width();
  int screenHeight = mylcd.Get_Display_Height();
  if (x < 0 || y < 0 || regionWidth <= 0 || regionHeight <= 0 ||
      x + regionWidth > screenWidth || y + regionHeight > screenHeight ||
      regionWidth > 480) return false;
  if (!takeSd(8000)) {
    Serial.println(F("[display] SD busy while restoring background"));
    return false;
  }

  File bmp = SD.open(BACKGROUND_BMP, FILE_READ);
  if (!bmp) {
    giveSd();
    Serial.println(F("[display] cannot open BG.BMP"));
    return false;
  }

  bool valid = bmp.size() >= 54 && readBmp16(bmp) == 0x4D42;
  uint32_t fileSize = readBmp32(bmp);
  readBmp32(bmp);
  uint32_t pixelOffset = readBmp32(bmp);
  uint32_t dibSize = readBmp32(bmp);
  int32_t bmpWidth = (int32_t)readBmp32(bmp);
  int32_t bmpHeight = (int32_t)readBmp32(bmp);
  uint16_t planes = readBmp16(bmp);
  uint16_t depth = readBmp16(bmp);
  uint32_t compression = readBmp32(bmp);
  if (!valid || dibSize < 40 || pixelOffset < 54 || fileSize > bmp.size() ||
      bmpWidth != screenWidth ||
      (bmpHeight != screenHeight && bmpHeight != -screenHeight) ||
      bmpWidth > 480 || planes != 1 || depth != 24 || compression != 0 ||
      pixelOffset > fileSize) {
    bmp.close();
    giveSd();
    Serial.println(F("[display] BG.BMP must be 24-bit uncompressed and match the display"));
    return false;
  }

  uint32_t bmpHeightAbs = (uint32_t)screenHeight;
  uint32_t rowBytes = ((uint32_t)bmpWidth * 3UL + 3UL) & ~3UL;
  if (rowBytes > (fileSize - pixelOffset) / bmpHeightAbs) {
    bmp.close();
    giveSd();
    Serial.println(F("[display] BG.BMP pixel data is incomplete"));
    return false;
  }

  if (!takeLcd(8000)) {
    bmp.close();
    giveSd();
    Serial.println(F("[display] LCD busy while restoring background"));
    return false;
  }

  bool bottomUp = bmpHeight > 0;
  for (int row = 0; row < regionHeight; row++) {
    uint32_t screenY = (uint32_t)(y + row);
    uint32_t fileY = bottomUp ? bmpHeightAbs - 1UL - screenY : screenY;
    for (int column = 0; column < regionWidth;) {
      int pixels = regionWidth - column;
      if (pixels > 160) pixels = 160;
      uint32_t offset = pixelOffset + fileY * rowBytes + (uint32_t)(x + column) * 3UL;
      if (!bmp.seek(offset) ||
          bmp.read((uint8_t*)backgroundRow, (uint16_t)(pixels * 3)) != pixels * 3) {
        bmp.close();
        giveLcd();
        giveSd();
        Serial.println(F("[display] failed reading BG.BMP row"));
        return false;
      }

      for (int pixel = 0; pixel < pixels; pixel++) {
        uint16_t rgbOffset = (uint16_t)pixel * 3;
        uint8_t blue = ((uint8_t*)backgroundRow)[rgbOffset];
        uint8_t green = ((uint8_t*)backgroundRow)[rgbOffset + 1];
        uint8_t red = ((uint8_t*)backgroundRow)[rgbOffset + 2];
        backgroundRow[pixel] = mylcd.Color_To_565(red, green, blue);
      }
      mylcd.Set_Addr_Window(x + column, y + row, x + column + pixels - 1, y + row);
      mylcd.Push_Any_Color(backgroundRow, pixels, 1, 0);
      column += pixels;
    }
  }

  bmp.close();
  giveLcd();
  giveSd();
  return true;
}

static int countAllLines(File& file) {
  int lines = 0;
  bool partial = false;
  uint8_t blocks = 0;
  for (;;) {
    int n = file.read((uint8_t*)sdBlock, (uint16_t)sizeof(sdBlock));
    if (n <= 0) break;
    for (int i = 0; i < n; i++) {
      partial = true;
      if (sdBlock[i] == '\n') {
        lines++;
        partial = false;
      }
    }
    if (++blocks == 32) {
      blocks = 0;
      yieldWhileSdBusy();
    }
  }
  if (partial) lines++;
  return lines;
}

static File* lineFile = NULL;
static int lineLen = 0;
static int linePos = 0;
static char lineBuf[96];

static void lineReaderStart(File* file) {
  lineFile = file;
  lineLen = 0;
  linePos = 0;
}

static bool readCsvLine(char* out, size_t outSize) {
  if (outSize == 0 || lineFile == NULL) return false;
  size_t o = 0;
  bool any = false;
  for (;;) {
    if (linePos >= lineLen) {
      lineLen = lineFile->read((uint8_t*)lineBuf, (uint16_t)sizeof(lineBuf));
      linePos = 0;
      if (lineLen <= 0) {
        if (!any) return false;
        out[o] = '\0';
        return true;
      }
    }
    char c = lineBuf[linePos++];
    any = true;
    if (c == '\n') {
      if (o > 0 && out[o - 1] == '\r') o--;
      out[o] = '\0';
      return true;
    }
    if (o + 1 < outSize) out[o++] = c;
  }
}

// SD 程式庫同一時間只能開一個檔。兩個一起開時，第二個 open 會失敗。
static bool offsetAfterNewlines(File& file, int newlines, uint32_t* offset) {
  if (newlines <= 0) {
    *offset = 0;
    return true;
  }
  int seen = 0;
  uint32_t pos = 0;
  uint8_t blocks = 0;
  for (;;) {
    int n = file.read((uint8_t*)sdBlock, (uint16_t)sizeof(sdBlock));
    if (n <= 0) return false;
    for (int i = 0; i < n; i++) {
      pos++;
      if (sdBlock[i] == '\n' && ++seen == newlines) {
        *offset = pos;
        return true;
      }
    }
    if (++blocks == 32) {
      blocks = 0;
      yieldWhileSdBusy();
    }
  }
}

static bool appendFromOffset(const char* from, uint32_t offset, const char* to) {
  uint8_t chunks = 0;
  for (;;) {
    File src = SD.open(from, FILE_READ);
    if (!src) return false;
    uint32_t srcSize = src.size();
    if (offset > srcSize) {
      src.close();
      return false;
    }
    if (offset == srcSize) {
      src.close();
      return true;
    }
    if (!src.seek(offset)) {
      src.close();
      return false;
    }
    int n = src.read((uint8_t*)sdBlock, (uint16_t)sizeof(sdBlock));
    src.close();
    if (n <= 0) return false;

    File dst = SD.open(to, FILE_WRITE);
    if (!dst) return false;
    size_t wrote = dst.write((const uint8_t*)sdBlock, (size_t)n);
    dst.close();
    if (wrote != (size_t)n) return false;
    offset += (uint32_t)n;
    if (++chunks == 4) {
      chunks = 0;
      yieldWhileSdBusy();
    }
  }
}

static bool copyPathReplacing(const char* from, const char* to) {
  File src = SD.open(from, FILE_READ);
  if (!src) return false;
  uint32_t bytes = src.size();
  src.close();

  SD.remove(to);
  File dst = SD.open(to, FILE_WRITE);
  if (!dst) return false;
  dst.close();
  if (bytes == 0) return true;
  if (!appendFromOffset(from, 0, to)) {
    SD.remove(to);
    return false;
  }

  File check = SD.open(to, FILE_READ);
  if (!check) return false;
  uint32_t got = check.size();
  check.close();
  if (got != bytes) {
    SD.remove(to);
    return false;
  }
  return true;
}

// trim 寫到一半斷電時，trim.rdy 代表 temp.tmp 已是完整檔，開機用它還原。
static void recoverHistoryFile() {
  bool ready = SD.exists(TRIM_READY);
  bool hasTmp = SD.exists(TEMP_NAME);
  if (ready && hasTmp) {
    if (copyPathReplacing(TEMP_NAME, FILENAME)) {
      SD.remove(TEMP_NAME);
      SD.remove(TRIM_READY);
      Serial.println(F("[boot] 已從 temp.tmp 還原 temp.csv"));
    } else {
      Serial.println(F("[boot] temp.tmp 還原失敗"));
    }
    return;
  }
  if (hasTmp) SD.remove(TEMP_NAME);
  if (ready) SD.remove(TRIM_READY);
}

void setup() {
  Serial.begin(115200);
  // 初始化 SD 卡互斥鎖
  sdMutex = xSemaphoreCreateMutex();
  lcdMutex = xSemaphoreCreateMutex();
  if (sdMutex == NULL || lcdMutex == NULL) {
    Serial.println(F("[boot] 無法配置 SD/LCD mutex"));
    while (1) {}
  }

  
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  // attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), buttonISR, FALLING);

  mylcd.Init_LCD();
  mylcd.Fill_Screen(BLACK);
  // 3 = 270°。相對原本的橫向再轉 180°，產品倒放時畫面仍是正的。
  mylcd.Set_Rotation(3);

  int screen_w = mylcd.Get_Display_Width();
  int screen_h = mylcd.Get_Display_Height();
  GRAPH_W = screen_w - GRAPH_X - 20;
  GRAPH_BOTTOM = screen_h - GRAPH_TIME_LABEL_H;
  GRAPH_H = GRAPH_PLOT_HEIGHT;
  GRAPH_Y = GRAPH_BOTTOM - GRAPH_H;
  if (GRAPH_Y < 90) {
    GRAPH_Y = 90;
    GRAPH_H = GRAPH_BOTTOM - GRAPH_Y;
  }
  if (GRAPH_H < 40) {
    GRAPH_H = 40;
    GRAPH_Y = GRAPH_BOTTOM - GRAPH_H;
  }

  dht.begin();
  pinMode(chipSelect, OUTPUT);

  if (!SD.begin(chipSelect)) {
    mylcd.Set_Text_colour(WHITE);
    mylcd.Set_Text_Back_colour(BLACK);
    mylcd.Set_Text_Size(2);
    mylcd.Print_String("SD Failed!", 10, 10);
    while (1);
  }

  recoverHistoryFile();

  loadOrUpdateBurnTime();

  // --------------- 時間初始化 -----------------
  compareAndSetStartTime();   // 取代原本的 loadLastTime + parseCompileTime
  // --------------------------------------------

  mylcd.Set_Draw_color(BLACK);
  mylcd.Fill_Screen(BLACK);
  drawUI();

  // 建立任務
  if (xTaskCreate(TaskRecordSensor, "RecordSensor", RECORD_TASK_SIZE, NULL, 2, NULL) != pdPASS) {
    Serial.println(F("[boot] RecordSensor task 建立失敗"));
  }
  if (xTaskCreate(TaskUpdateDisplay, "UpdateDisplay", DISPLAY_TASK_SIZE, NULL, 1, NULL) != pdPASS) {
    Serial.println(F("[boot] UpdateDisplay task 建立失敗"));
  }
  // xTaskCreate(TaskSerialCommand, "SerialCmd", 1024, NULL, 1, NULL);
  if (xTaskCreate(TaskButtonHandler, "ButtonHandler", BUTTON_TASK_SIZE, NULL, 1, NULL) != pdPASS) {
    Serial.println(F("[boot] ButtonHandler task 建立失敗"));
  }
}

/**
 * 比較 lasttime.txt 與編譯時間，選擇較晚的那個作為 start_time
 * 回傳 true  → 成功載入/設定
 * 回傳 false → 兩者都無法解析（極少發生），仍會用編譯時間
 */
bool compareAndSetStartTime() {
  DateTime compile_time = parseCompileTime();
  char compile_str[20];
  sprintf(compile_str, "%04d-%02d-%02d %02d:%02d:%02d",
          compile_time.year(), compile_time.month(), compile_time.day(),
          compile_time.hour(), compile_time.minute(), compile_time.second());
  // Serial.print(F("編譯時間: "));
  // Serial.println(compile_str);

  DateTime file_time(1970, 1, 1, 0, 0, 0);
  bool file_valid = false;

  File f = SD.open(LAST_TIME_FILE);
  if (f) {
    char file_str[20];
    size_t len = f.readBytesUntil('\n', file_str, sizeof(file_str) - 1);
    file_str[len] = '\0';
    f.close();

    int y, mo, d, h, mi, s;
    if (sscanf(file_str, "%04d-%02d-%02d %02d:%02d:%02d", &y, &mo, &d, &h, &mi, &s) == 6) {
      file_time = DateTime(y, mo, d, h, mi, s);
      file_valid = true;
      Serial.print(F("lasttime.txt 內容: "));
      Serial.println(file_str);
    }
  }

  if (!file_valid || compile_time >= file_time) {
    start_time = compile_time;
    // Serial.println(F("採用編譯時間"));
  } else {
    start_time = file_time;
    // Serial.println(F("採用檔案時間"));
  }

  if(force_set_compile_time == true)
    start_time = compile_time;

  // === 關鍵：先記錄 millis() ===
  start_millis = millis();

  // === 再寫入 SD ===
  updateLastTimeToSD(start_time);

  char final_str[20];
  sprintf(final_str, "%04d-%02d-%02d %02d:%02d:%02d",
          start_time.year(), start_time.month(), start_time.day(),
          start_time.hour(), start_time.minute(), start_time.second());
  Serial.print(F("最終採用時間: "));
  Serial.println(final_str);

  return true;
}

DateTime parseCompileTime() {
  const char* cd = __DATE__, *ct = __TIME__;
  char sm[5]; int y, mo, d, h, mi, s;
  sscanf(cd, "%s %d %d", sm, &d, &y);
  sscanf(ct, "%d:%d:%d", &h, &mi, &s);
  static const char month_names[] = "JanFebMarAprMayJunJulAugSepOctNovDec";
  mo = (strstr(month_names, sm) - month_names) / 3 + 1;
  return DateTime(y, mo, d, h, mi, s);
}

static bool isValidBurnTime(int y, int mo, int d, int h, int mi, int s) {
  if (y < 2000 || y > 2099 || mo < 1 || mo > 12 ||
      d < 1 || h < 0 || h > 23 || mi < 0 || mi > 59 ||
      s < 0 || s > 59) return false;
  if (mo == 2) {
    bool leapYear = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
    return d <= (leapYear ? 29 : 28);
  }
  if (mo == 4 || mo == 6 || mo == 9 || mo == 11) return d <= 30;
  return d <= 31;
}

static void writeBurnTime(DateTime time) {
  SD.remove(BURN_TIME_FILE);
  File file = SD.open(BURN_TIME_FILE, FILE_WRITE);
  if (!file) {
    Serial.println(F("[burn] 無法建立 burntime.txt"));
    return;
  }
  char buf[24];
  int len = snprintf(buf, sizeof(buf), "%04d-%02d-%02d %02d:%02d:%02d",
                     time.year(), time.month(), time.day(),
                     time.hour(), time.minute(), time.second());
  size_t wrote = file.println(buf);
  if (len != 19 || wrote != (size_t)len + 2) {
    Serial.println(F("[burn] 無法寫入 burntime.txt"));
  }
  file.close();
}

static void loadOrUpdateBurnTime() {
  DateTime compiled = parseCompileTime();
  DateTime saved;
  bool savedValid = false;

  File file = SD.open(BURN_TIME_FILE, FILE_READ);
  if (file) {
    char buf[24];
    size_t len = file.readBytesUntil('\n', buf, sizeof(buf) - 1);
    buf[len] = '\0';
    file.close();

    int y, mo, d, h, mi, s;
    if (sscanf(buf, "%04d-%02d-%02d %02d:%02d:%02d",
               &y, &mo, &d, &h, &mi, &s) == 6 &&
        isValidBurnTime(y, mo, d, h, mi, s)) {
      saved = DateTime(y, mo, d, h, mi, s);
      savedValid = true;
    }
  }

  if (!savedValid || compiled.unixtime() >= saved.unixtime()) {
    burn_time = compiled;
    writeBurnTime(burn_time);
  } else {
    burn_time = saved;
  }
}

static void drawBurnTimeLabelUnlocked() {
  char buf[32];
  snprintf(buf, sizeof(buf), "Burn: %04d-%02d-%02d %02d:%02d",
           burn_time.year(), burn_time.month(), burn_time.day(),
           burn_time.hour(), burn_time.minute());
  int textWidth = strlen(buf) * 6;
  int screenWidth = mylcd.Get_Display_Width();
  int x = screenWidth - textWidth - 4;
  int y = mylcd.Get_Display_Height() - 9;
  mylcd.Set_Text_Size(1);
  mylcd.Set_Text_colour(TEXT_COLOR);
  mylcd.Set_Text_Back_colour(BLACK);
  mylcd.Set_Text_Mode(true);
  mylcd.Print_String(buf, x, y);
}

bool loadLastTime() {
  File file = SD.open(LAST_TIME_FILE);
  if (!file) return false;

  char buf[20];
  size_t len = file.readBytesUntil('\n', buf, sizeof(buf));
  file.close();
  if (len < 19) return false;

  int y, mo, d, h, mi, s;
  if (sscanf(buf, "%04d-%02d-%02d %02d:%02d:%02d", &y, &mo, &d, &h, &mi, &s) != 6) return false;

  start_time = DateTime(y, mo, d, h, mi, s);
  Serial.print("載入上次時間: "); Serial.println(buf);
  return true;
}

static void writeLastTimeUnlocked(DateTime time) {
  SD.remove(LAST_TIME_FILE);
  File time_file = SD.open(LAST_TIME_FILE, FILE_WRITE);
  if (time_file) {
    char buf[24];
    sprintf(buf, "%04d-%02d-%02d %02d:%02d:%02d", time.year(), time.month(), time.day(), time.hour(), time.minute(), time.second());
    time_file.println(buf);
    time_file.close();
  } else {
    Serial.println(F("[time] 無法寫入 lasttime.txt"));
  }
}

void updateLastTimeToSD(DateTime time) {
  if (!takeSd(2000)) {
    Serial.println(F("[time] SD busy"));
    return;
  }
  writeLastTimeUnlocked(time);
  giveSd();
}

// log/teraterm_v5.log，2026-10-08 09:04 到 2026-10-12 09:27。
// 兩段開機分開擬合後，振盪器偏慢，真實毫秒 = 裝置 millis * 1002308 / 1000000。
static unsigned long correctedElapsed(unsigned long elapsed) {
  unsigned long q = elapsed / 1000000UL;
  unsigned long r = elapsed % 1000000UL;
  return elapsed + q * 2308UL + (r * 2308UL) / 1000000UL;
}

DateTime getCurrentTime() {
  // unsigned 相減在 millis 溢位後仍是經過時間。
  unsigned long elapsed = millis() - start_millis;
  return start_time + TimeSpan(correctedElapsed(elapsed) / 1000);
}

static const char DRIFT_LOG[] = "drift.log";
static const uint32_t DRIFT_LOG_MAX = 2UL * 1024UL * 1024UL;

static int formatTemp10(char* dst, int dstSize, float tempC) {
  if (isnan(tempC) || dstSize < 8) return 0;
  int t10 = (int)(tempC * 10.0f + (tempC >= 0.0f ? 0.5f : -0.5f));
  int neg = 0;
  if (t10 < 0) {
    neg = 1;
    t10 = -t10;
  }
  return snprintf(dst, dstSize, " %s%d.%d", neg ? "-" : "", t10 / 10, t10 % 10);
}

static bool appendDriftLine(const char* line) {
  if (!takeSd(800)) return false;
  File file = SD.open(DRIFT_LOG, FILE_WRITE);
  bool ok = false;
  if (!file) {
    giveSd();
    return false;
  }
  if (file.size() < DRIFT_LOG_MAX) {
    ok = file.println(line) > 0;
  }
  file.close();
  giveSd();
  return ok;
}

static void logDriftSample(DateTime now, float tempC) {
  char buf[64];
  int n = snprintf(buf, sizeof(buf), "DRIFT %lu %04d-%02d-%02d %02d:%02d:%02d",
                   millis(),
                   now.year(), now.month(), now.day(),
                   now.hour(), now.minute(), now.second());
  if (n > 0 && n < (int)sizeof(buf)) formatTemp10(buf + n, (int)sizeof(buf) - n, tempC);
  appendDriftLine(buf);
}

static void logTimeSync(DateTime time) {
  char buf[48];
  snprintf(buf, sizeof(buf), "SYNC %lu %04d-%02d-%02d %02d:%02d:%02d",
           millis(),
           time.year(), time.month(), time.day(),
           time.hour(), time.minute(), time.second());
  if (!appendDriftLine(buf)) Serial.println(F("[drift] SYNC write failed"));
}

static void printDriftLog() {
  logDriftSample(getCurrentTime(), dht.readTemperature());
  if (!takeSd(3000)) {
    Serial.println(F("[drift] SD busy"));
    return;
  }
  File file = SD.open(DRIFT_LOG, FILE_READ);
  if (!file) {
    giveSd();
    Serial.println(F("[drift] no drift.log"));
    return;
  }
  Serial.println(F("[drift] begin"));
  while (file.available()) {
    int n = file.read((uint8_t*)sdBlock, (uint16_t)sizeof(sdBlock));
    if (n <= 0) break;
    Serial.write((const uint8_t*)sdBlock, n);
  }
  file.close();
  giveSd();
  Serial.flush();
  Serial.println(F("[drift] end"));
}

static void clearDriftLog() {
  if (!takeSd(2000)) {
    Serial.println(F("[drift] SD busy"));
    return;
  }
  SD.remove(DRIFT_LOG);
  giveSd();
  Serial.println(F("[drift] cleared"));
}

void buttonISR() { button_pressed = true; }

void loop() {
  // 不再使用
/*
  unsigned long now_millis = millis();
  DateTime now = getCurrentTime();
  static unsigned long last_record = 0;
  const long RECORD_INTERVAL = 60000;

  if (button_pressed) {
    Serial.println("button press");
    button_pressed = false;
    delay(200);
    if (digitalRead(BUTTON_PIN) == LOW) toggleScreen();
  }

  if (now_millis - last_record >= RECORD_INTERVAL) {
    last_record = now_millis;
    float t = dht.readTemperature();
    float h = dht.readHumidity();
    if (!isnan(t) && !isnan(h) && t > -40 && t < 80 && h >= 0 && h <= 100) {
      // 合理範圍內的數據
      logToSD(t, h, now);
      updateLastTimeToSD(now);  // 更新時間到 SD
      drawGraphFromSD();
    } else {
      Serial.println("Error: Invalid sensor data.");
    }
  }

  static unsigned long last_display = 0;
  if (millis() - last_display > 1000) {
    last_display = millis();
    updateTopLine(t, h);
  }

  if (Serial.available()) {
    String cmd = Serial.readStringUntil('\n');
    cmd.trim();
    if (cmd == "CLEAR") {
      clearCSV();
      Serial.println("temp.csv 已清空");
    }
  }
*/
}

void checkStack(const char* taskName) {
  UBaseType_t stackLeft = uxTaskGetStackHighWaterMark(NULL);
  if (stackLeft >= 128) return;

  struct Mark {
    const char* name;
    UBaseType_t left;
  };
  static Mark marks[3];
  for (int i = 0; i < 3; i++) {
    if (marks[i].name == NULL) {
      marks[i].name = taskName;
      marks[i].left = stackLeft;
      break;
    }
    if (strcmp(marks[i].name, taskName) == 0) {
      if (stackLeft >= marks[i].left) return;
      marks[i].left = stackLeft;
      break;
    }
  }
  Serial.print("["); Serial.print(taskName); Serial.print("] Stack low: ");
  Serial.println(stackLeft);
}

void TaskRecordSensor(void *pvParameters) {
  const TickType_t interval = 2000 / portTICK_PERIOD_MS;  // 每 2 秒執行一次
  TickType_t lastWakeTime = xTaskGetTickCount();

  static unsigned long lastLogMillis = 0;
  static bool firstLogPending = true;
  static unsigned long lastDriftPrint = 0;

  for (;;) {
    DateTime now = getCurrentTime();
    float t = dht.readTemperature();
    float h = dht.readHumidity();
    unsigned long ms = millis();

    if (lastDriftPrint == 0 || ms - lastDriftPrint >= 60000UL) {
      lastDriftPrint = ms;
      logDriftSample(now, t);
    }

    if (!isnan(t) && !isnan(h) && t > -40 && t < 80 && h >= 0 && h <= 100) {
      updateTopLine(t, h);

      // 寫入失敗就留到下一輪再試，不要把這一次計時吃掉
      if (firstLogPending || millis() - lastLogMillis >= 60000UL) {
        if (logToSD(t, h, now)) {
          lastLogMillis = millis();
          firstLogPending = false;
        }
      }
    } else {
      Serial.println("[RecordSensor] 感測值異常");
    }

    checkStack("RecordSensor");
    vTaskDelayUntil(&lastWakeTime, interval);
  }
}

void TaskUpdateDisplay(void *pvParameters) {
  unsigned long lastTrimMs = millis();

  for (;;) {
    if (graphDirty) {
      graphDirty = false;
      if (!drawGraphFromSD()) graphDirty = true;
    }

    if (millis() - lastTrimMs >= 60000UL) {
      lastTrimMs = millis();
      trimOldRecords();
    }

    checkStack("UpdateDisplay");
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
}

void TaskSerialCommand(void *pvParameters) {

  for (;;) {
    SerialCommand();
    checkStack("SerialCmd");

    vTaskDelay(100 / portTICK_PERIOD_MS);
  }
}

void SerialCommand(void) {
  static char cmd[80];
  static uint8_t len = 0;

  while (Serial.available()) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n') {
      if (len + 1 < sizeof(cmd)) cmd[len++] = c;
      continue;
    }

    cmd[len] = '\0';
    len = 0;

    char* start = cmd;
    while (*start == ' ' || *start == '\t') start++;
    int end = strlen(start);
    while (end > 0 && (start[end - 1] == ' ' || start[end - 1] == '\t')) {
      start[--end] = '\0';
    }

    if (strcmp(start, "CLEAR") == 0) {
      if (clearCSV()) Serial.println(F("temp.csv 已清空"));
      else Serial.println(F("fail to erase"));
    } else if (strcmp(start, "PRINTLOG") == 0) {
      printDriftLog();
    } else if (strcmp(start, "CLEARLOG") == 0) {
      clearDriftLog();
    } else if (strcmp(start, "GETTIME") == 0) {
      DateTime now = getCurrentTime();
      char buf[25];
      sprintf(buf, "%04d-%02d-%02d %02d:%02d:%02d",
              now.year(), now.month(), now.day(),
              now.hour(), now.minute(), now.second());
      Serial.print(F("TIME "));
      Serial.println(buf);
    } else if (strncmp(start, "SETTIME", 7) == 0) {
      delay(500);
      int y, mo, d, h, mi, s;
      if (sscanf(start, "SETTIME %04d-%02d-%02d %02d:%02d:%02d",
                 &y, &mo, &d, &h, &mi, &s) == 6) {
        start_time = DateTime(y, mo, d, h, mi, s);
        start_millis = millis();
        updateLastTimeToSD(start_time);
        logTimeSync(start_time);
        Serial.println(F("時間已更新！"));
      } else {
        Serial.println(F("SETTIME 格式錯誤，應為 yyyy-MM-dd HH:mm:ss"));
      }
    }
  }
}


void TaskButtonHandler(void *pvParameters) {
  static unsigned long lastPressMillis = 0;
  static bool lastState = HIGH;
  const unsigned long LONG_PRESS_DURATION = 1000;
  const unsigned long TIMEOUT_DURATION = 10000;
  
  for (;;) {
    bool currentState = digitalRead(BUTTON_PIN);
    unsigned long now = millis();
    
    if (currentState == LOW && lastState == HIGH) {
      lastPressMillis = now;
    }
    
    if (currentState == HIGH && lastState == LOW) {
      unsigned long pressDuration = now - lastPressMillis;

      if (pressDuration >= LONG_PRESS_DURATION) {
        // 長按：切換模式
        if (adjustMode == NONE) {
          adjustMode = ADJUST_MINUTE;
          adjustTime = getCurrentTime();
          adjustStartMillis = now;
          Serial.println("進入校正模式：分鐘");
        } else if (adjustMode == ADJUST_MINUTE) {
          adjustMode = ADJUST_HOUR;
          Serial.println("切換到校正模式：小時");
        } else {
          adjustMode = ADJUST_MINUTE;
          Serial.println("切換到校正模式：分鐘");
        }
      } else {
        // 短按：+1
        if (adjustMode == ADJUST_MINUTE) {
          adjustTime = adjustTime + TimeSpan(0, 0, 1, 0);
          Serial.print("分鐘 +1 "); Serial.println(adjustTime.minute());
        } else if (adjustMode == ADJUST_HOUR) {
          adjustTime = adjustTime + TimeSpan(0, 1, 0, 0);
          Serial.print("小時 +1 "); Serial.println(adjustTime.hour());
        }
      }
    }
    
    // timeout
    if (adjustMode != NONE && (now - adjustStartMillis > TIMEOUT_DURATION)) {
      start_time = DateTime(adjustTime.year(), adjustTime.month(), adjustTime.day(),
                            adjustTime.hour(), adjustTime.minute(), 0);
      start_millis = millis();
      updateLastTimeToSD(start_time);
      logTimeSync(start_time);
      Serial.println("校時完成並儲存");
      adjustMode = NONE;
    }
    
    lastState = currentState;

    SerialCommand();

    vTaskDelay(50 / portTICK_PERIOD_MS);
  }
}

void toggleScreen() {
  if (screen_on) {
    if (takeLcd(2000)) {
      mylcd.Write_Cmd(0x28);
      giveLcd();
    }
    Serial.println("off");
  } else {
    if (takeLcd(2000)) {
      mylcd.Write_Cmd(0x29);
      giveLcd();
    }
    Serial.println("on");
    drawUI();
    graphDirty = false;
    if (!drawGraphFromSD()) graphDirty = true;
  }
  screen_on = !screen_on;
}


bool clearCSV() {
  if (!takeSd(2000)) {
    Serial.println(F("[clear] SD busy"));
    return false;
  }
  SD.remove(FILENAME);
  SD.remove(TEMP_NAME);
  SD.remove(TRIM_READY);
  File file = SD.open(FILENAME, FILE_WRITE);
  bool ok = false;
  if (file) {
    ok = file.println(CSV_HEADER) > 0;
    file.close();
  }
  giveSd();
  graphDirty = true;
  return ok;
}

void drawUI() {
  int screenWidth = mylcd.Get_Display_Width();
  int screenHeight = mylcd.Get_Display_Height();
  if (!drawBackgroundRegion(0, 0, screenWidth, screenHeight)) {
    Serial.println(F("[ui] unable to draw background"));
    return;
  }
  if (!takeLcd(2000)) {
    Serial.println(F("[ui] LCD busy"));
    return;
  }
  const char title[] = "12-Hour Temp/Hum Monitor";
  mylcd.Set_Text_Size(2);
  mylcd.Set_Text_colour(WHITE);
  mylcd.Set_Text_Back_colour(BLACK);
  mylcd.Set_Text_Mode(true);
  mylcd.Print_String(title, (screenWidth - strlen(title) * 12) / 2, 10);
  drawAxes();
  drawYAxisLabels();
  drawBurnTimeLabelUnlocked();
  giveLcd();
  topLineNeedsRedraw = true;
}

void drawAxes() {
  mylcd.Set_Draw_color(AXIS_COLOR);
  mylcd.Draw_Rectangle(GRAPH_X - 1, GRAPH_Y - 1, GRAPH_X + GRAPH_W + 1, GRAPH_BOTTOM + 1);

  for (int t = TEMP_MIN;;) {
    int label = (TEMP_MAX - t < 2) ? TEMP_MAX : t;
    int y = tempToY(label);
    mylcd.Draw_Fast_HLine(GRAPH_X - 5, y, 5);
    if (label == TEMP_MAX) break;
    t += 2;
  }
  for (int h = HUM_MIN; h <= HUM_MAX; h += 10) {
    int y = humToY(h);
    mylcd.Draw_Fast_HLine(GRAPH_X - 5, y, 5);
  }
}

static bool getReadingGlyph(char character, uint8_t* width, uint16_t* offset) {
  const uint8_t glyphCount = sizeof(READING_GLYPHS) / sizeof(READING_GLYPHS[0]);
  for (uint8_t i = 0; i < glyphCount; i++) {
    uint_farptr_t glyphAddress = pgm_get_far_address(READING_GLYPHS) +
                                (uint32_t)i * sizeof(ReadingGlyph);
    if ((char)pgm_read_byte_far(glyphAddress + offsetof(ReadingGlyph, character)) == character) {
      *width = pgm_read_byte_far(glyphAddress + offsetof(ReadingGlyph, width));
      *offset = pgm_read_word_far(glyphAddress + offsetof(ReadingGlyph, offset));
      return true;
    }
  }
  return false;
}

static int readingTextWidth(const char* text) {
  int width = 0;
  bool hasGlyph = false;
  while (*text) {
    uint8_t glyphWidth;
    uint16_t offset;
    if (getReadingGlyph(*text, &glyphWidth, &offset)) {
      if (hasGlyph) width += READING_FONT_SPACING;
      width += glyphWidth;
      hasGlyph = true;
    }
    text++;
  }
  return width;
}

static uint8_t readingCoverage(uint_farptr_t bitmapAddress, uint16_t offset,
                               uint8_t rowBytes, uint8_t row, uint8_t column) {
  uint32_t byteOffset = (uint32_t)offset + (uint32_t)row * rowBytes + column / 2;
  uint8_t packed = pgm_read_byte_far(bitmapAddress + byteOffset);
  return (column & 1) ? packed & 0x0F : packed >> 4;
}

static void drawReadingTextUnlocked(const char* text, int x, int y, uint16_t color) {
  uint16_t colorRow[READING_FONT_MAX_WIDTH];
  uint_farptr_t bitmapAddress = pgm_get_far_address(READING_FONT_BITMAP);
  int cursor = 0;
  while (*text) {
    uint8_t glyphWidth;
    uint16_t offset;
    if (!getReadingGlyph(*text, &glyphWidth, &offset)) {
      text++;
      continue;
    }

    uint8_t rowBytes = (glyphWidth + 1) / 2;
    for (uint8_t row = 0; row < READING_FONT_HEIGHT; row++) {
      for (uint8_t column = 0; column < glyphWidth; column++) {
        uint8_t coverage = readingCoverage(bitmapAddress, offset, rowBytes, row, column);
        colorRow[column] = coverage ? color : 0;
      }

      uint8_t column = 0;
      while (column < glyphWidth) {
        while (column < glyphWidth &&
               readingCoverage(bitmapAddress, offset, rowBytes, row, column) == 0) column++;
        uint8_t start = column;
        while (column < glyphWidth &&
               readingCoverage(bitmapAddress, offset, rowBytes, row, column) != 0) column++;
        uint8_t run = column - start;
        if (run > 0) {
          mylcd.Set_Addr_Window(x + cursor + start, y + row,
                                x + cursor + column - 1, y + row);
          mylcd.Push_Any_Color(colorRow + start, run, true, 0);
        }
      }
    }

    cursor += glyphWidth + READING_FONT_SPACING;
    text++;
  }
}

void updateTopLine(float t, float h) {
  char temp_str[12];
  sprintf(temp_str, "%dC", (int)t);

  char hum_str[8];
  sprintf(hum_str, "%d%%", (int)h);

  static char last_temp[12] = "";
  static char last_hum[8] = "";

  bool changed = strcmp(temp_str, last_temp) != 0 ||
                 strcmp(hum_str, last_hum) != 0;

  if (!changed && !topLineNeedsRedraw) return;

  int screen_w = mylcd.Get_Display_Width();
  int tempWidth = readingTextWidth(temp_str);
  int humWidth = readingTextWidth(hum_str);
  const int readoutMargin = 8;
  const int readoutGap = 16;
  int temp_x = readoutMargin;
  int hum_x = screen_w - humWidth - readoutMargin;
  if (temp_x + tempWidth + readoutGap > hum_x) {
    Serial.println(F("[display] readout does not fit"));
    return;
  }

  int text_y = GRAPH_Y - READING_FONT_HEIGHT - 2;
  if (!drawBackgroundRegion(0, text_y, screen_w, READING_FONT_HEIGHT)) {
    Serial.println(F("[display] cannot restore readout background"));
    return;
  }
  if (!takeLcd(8000)) return;
  drawReadingTextUnlocked(temp_str, temp_x, text_y, TEMP_COLOR);
  drawReadingTextUnlocked(hum_str, hum_x, text_y, HUM_COLOR);
  giveLcd();

  strcpy(last_temp, temp_str);
  strcpy(last_hum, hum_str);
  topLineNeedsRedraw = false;

  Serial.print("[TopLine] ");
  Serial.print(temp_str);
  Serial.print(" | ");
  Serial.println(hum_str);

}


bool logToSD(float t, float h, DateTime time) {
  if (!takeSd(800)) {
    Serial.println(F("[log] SD busy"));
    return false;
  }

  bool ok = false;
  File file = SD.open(FILENAME, FILE_WRITE);
  if (!file) {
    Serial.println(F("[log] 無法開啟 temp.csv"));
  } else {
    if (file.size() == 0) file.println(CSV_HEADER);
    file.seek(file.size());

    char timestamp[20];
    sprintf(timestamp, "%04d-%02d-%02d %02d:%02d:00",
            time.year(), time.month(), time.day(),
            time.hour(), time.minute());

    size_t wrote = file.print(timestamp);
    wrote += file.print(',');
    wrote += file.print(t, 1);
    wrote += file.print(',');
    wrote += file.println((int)h);
    file.close();
    if (wrote == 0) {
      Serial.println(F("[log] 寫入失敗"));
    } else {
      writeLastTimeUnlocked(time);
      ok = true;
    }
  }

  giveSd();
  if (ok) graphDirty = true;
  return ok;
}

void trimOldRecords() {
  if (!takeSd(2500)) {
    Serial.println(F("[trim] SD busy"));
    return;
  }

  File file = SD.open(FILENAME, FILE_READ);
  if (!file) {
    giveSd();
    return;
  }
  int totalLines = countAllLines(file);
  file.close();

  int dataLines = totalLines > 0 ? totalLines - 1 : 0;
  if (dataLines <= MAX_RECORDS + TRIM_MARGIN) {
    giveSd();
    return;
  }

  int toSkip = (dataLines - MAX_RECORDS) + 1;
  Serial.print(F("[trim] 資料 "));
  Serial.print(dataLines);
  Serial.print(F(" 筆，保留最新 "));
  Serial.println(MAX_RECORDS);

  file = SD.open(FILENAME, FILE_READ);
  if (!file) {
    Serial.println(F("[trim] 無法讀取 temp.csv"));
    giveSd();
    return;
  }
  uint32_t srcSize = file.size();
  uint32_t keepAt = 0;
  bool found = offsetAfterNewlines(file, toSkip, &keepAt);
  file.close();
  if (!found || keepAt >= srcSize) {
    Serial.println(F("[trim] 無法定位保留起點，原檔保留"));
    giveSd();
    return;
  }

  SD.remove(TEMP_NAME);
  SD.remove(TRIM_READY);

  File dst = SD.open(TEMP_NAME, FILE_WRITE);
  if (!dst) {
    Serial.println(F("[trim] 無法建立 temp.tmp"));
    giveSd();
    return;
  }
  size_t headerWrote = dst.println(CSV_HEADER);
  uint32_t headerBytes = dst.size();
  dst.close();
  if (headerWrote == 0 || headerBytes == 0) {
    SD.remove(TEMP_NAME);
    Serial.println(F("[trim] 寫入 temp.tmp 失敗，原檔保留"));
    giveSd();
    return;
  }

  Serial.println(F("[trim] 寫入 temp.tmp"));
  if (!appendFromOffset(FILENAME, keepAt, TEMP_NAME)) {
    SD.remove(TEMP_NAME);
    Serial.println(F("[trim] 寫入 temp.tmp 失敗，原檔保留"));
    giveSd();
    return;
  }

  File check = SD.open(TEMP_NAME, FILE_READ);
  uint32_t tmpSize = check ? check.size() : 0;
  if (check) check.close();
  if (tmpSize != headerBytes + (srcSize - keepAt)) {
    SD.remove(TEMP_NAME);
    Serial.println(F("[trim] 寫入 temp.tmp 失敗，原檔保留"));
    giveSd();
    return;
  }

  File marker = SD.open(TRIM_READY, FILE_WRITE);
  if (!marker) {
    SD.remove(TEMP_NAME);
    Serial.println(F("[trim] 無法寫入 trim.rdy，取消覆蓋"));
    giveSd();
    return;
  }
  marker.close();

  Serial.println(F("[trim] 覆蓋 temp.csv"));
  if (!copyPathReplacing(TEMP_NAME, FILENAME)) {
    Serial.println(F("[trim] 覆蓋失敗，開機時會用 temp.tmp 還原"));
    giveSd();
    return;
  }

  SD.remove(TEMP_NAME);
  SD.remove(TRIM_READY);
  Serial.println(F("[trim] 裁切完成"));
  giveSd();
}

int tempToY(float temp) {
  temp = constrain(temp, TEMP_MIN, TEMP_MAX);
  int y = GRAPH_BOTTOM - (int)((temp - TEMP_MIN) * GRAPH_H / (TEMP_MAX - TEMP_MIN));
  return constrain(y, GRAPH_Y, GRAPH_BOTTOM);
}

int humToY(float hum) {
  hum = constrain(hum, HUM_MIN, HUM_MAX);
  int y = GRAPH_BOTTOM - (int)((hum - HUM_MIN) * GRAPH_H / (HUM_MAX - HUM_MIN));
  return constrain(y, GRAPH_Y, GRAPH_BOTTOM);
}

void drawYAxisLabels() {
  mylcd.Set_Text_Size(2);

  for (int t = TEMP_MIN;;) {
    int label = (TEMP_MAX - t < 2) ? TEMP_MAX : t;
    int y = tempToY(label);
    mylcd.Set_Text_colour(TEMP_COLOR);
    mylcd.Set_Text_Back_colour(BLACK);
    mylcd.Set_Text_Mode(true);
    char buf[8];
    sprintf(buf, "%dC", label);
    mylcd.Print_String(buf, 0, y - 6);
    if (label == TEMP_MAX) break;
    t += 2;
  }

  for (int h = HUM_MIN; h <= HUM_MAX; h += 10) {
    int y = humToY(h);
    mylcd.Set_Text_colour(HUM_COLOR);
    mylcd.Set_Text_Back_colour(BLACK);
    mylcd.Set_Text_Mode(true);
    char buf[8];
    sprintf(buf, "%d%%", h);
    mylcd.Print_String(buf, 40, y - 6);
  }
}

static bool parseHistoryLine(const char* line, uint32_t* timestamp, int16_t* temp10, uint8_t* hum) {
  int y, mo, d, h, mi;
  const char* comma = strchr(line, ',');
  if (!comma) return false;
  if (sscanf(line, "%d-%d-%d %d:%d", &y, &mo, &d, &h, &mi) != 5) return false;
  const char* comma2 = strchr(comma + 1, ',');
  if (!comma2) return false;
  if (y < 2000 || y > 2099 || mo < 1 || mo > 12 || d < 1 || d > 31 ||
      h < 0 || h > 23 || mi < 0 || mi > 59) return false;

  float temp = atof(comma + 1);
  float humidity = atof(comma2 + 1);
  *timestamp = DateTime(y, mo, d, h, mi, 0).unixtime();

  float scaled = temp * 10.0f;
  *temp10 = (int16_t)(scaled >= 0 ? scaled + 0.5f : scaled - 0.5f);
  int hv = (int)(humidity >= 0 ? humidity + 0.5f : humidity - 0.5f);
  if (hv < 0) hv = 0;
  if (hv > 100) hv = 100;
  *hum = (uint8_t)hv;
  return true;
}

static int loadGraphPoints() {
  File file = SD.open(FILENAME, FILE_READ);
  if (!file) return -1;

  lineReaderStart(&file);
  char line[64];
  if (!readCsvLine(line, sizeof(line))) {
    file.close();
    lineFile = NULL;
    return 0;
  }
  uint32_t latestTimestamp = 0;
  bool foundTimestamp = false;
  uint32_t timestamp;
  int16_t temp10;
  uint8_t hum;
  while (readCsvLine(line, sizeof(line))) {
    if (parseHistoryLine(line, &timestamp, &temp10, &hum)) {
      latestTimestamp = timestamp;
      foundTimestamp = true;
    }
  }
  file.close();
  lineFile = NULL;
  if (!foundTimestamp || GRAPH_W <= 0) return 0;

  file = SD.open(FILENAME, FILE_READ);
  if (!file) return -1;
  lineReaderStart(&file);
  if (!readCsvLine(line, sizeof(line))) {
    file.close();
    lineFile = NULL;
    return 0;
  }

  int count = 0;
  while (readCsvLine(line, sizeof(line))) {
    if (!parseHistoryLine(line, &timestamp, &temp10, &hum) ||
        timestamp > latestTimestamp) continue;

    uint32_t age = latestTimestamp - timestamp;
    if (age > GRAPH_WINDOW_SECONDS) continue;
    uint32_t fromLeft = GRAPH_W -
                        age * (uint32_t)GRAPH_W / GRAPH_WINDOW_SECONDS;
    uint8_t x = (uint8_t)(fromLeft * 255UL / (uint32_t)GRAPH_W);
    if (count > 0 && x < graphX[count - 1]) continue;
    if (count > 0 && x == graphX[count - 1]) {
      graphTemp10[count - 1] = temp10;
      graphHum[count - 1] = hum;
    } else if (count < GRAPH_POINT_MAX) {
      graphX[count] = x;
      graphTemp10[count] = temp10;
      graphHum[count] = hum;
      count++;
    }
  }
  file.close();
  lineFile = NULL;
  return count;
}

static void printText(const char* s, int x, int y, uint16_t textColor, uint8_t text_size) {
  mylcd.Set_Text_Size(text_size);
  mylcd.Set_Text_colour(textColor);
  mylcd.Set_Text_Back_colour(BLACK);
  mylcd.Set_Text_Mode(true);
  mylcd.Print_String(s, x, y);
}

void printWithBackground(const char* s, int x, int y, uint16_t textColor, uint16_t bgColor, uint8_t text_size) {
  if (!takeLcd(8000)) return;
  int char_w = 6 * text_size;
  int char_h = 8 * text_size;
  int text_w = strlen(s) * char_w;
  mylcd.Set_Text_Size(text_size);
  mylcd.Set_Draw_color(bgColor);
  mylcd.Fill_Rectangle(x, y, x + text_w, y + char_h);
  mylcd.Set_Text_colour(textColor);
  mylcd.Set_Text_Back_colour(bgColor);
  mylcd.Print_String(s, x, y);
  giveLcd();
}

static bool drawGraphPoints(int count) {
  if (!takeLcd(8000)) {
    Serial.println(F("[draw] LCD busy"));
    return false;
  }

  int last_x = -1, last_temp_y = -1, last_hum_y = -1;
  int n = count;
  if (n > GRAPH_POINT_MAX) n = GRAPH_POINT_MAX;
  for (int i = 0; i < n; i++) {
    int x = GRAPH_X + (uint32_t)graphX[i] * GRAPH_W / 255UL;
    int temp_y = tempToY(graphTemp10[i] / 10.0f);
    int hum_y = humToY((float)graphHum[i]);
    if (last_x >= 0) {
      mylcd.Set_Draw_color(TEMP_COLOR);
      mylcd.Draw_Line(last_x, last_temp_y, x, temp_y);
      mylcd.Set_Draw_color(HUM_COLOR);
      mylcd.Draw_Line(last_x, last_hum_y, x, hum_y);
    }
    last_x = x;
    last_temp_y = temp_y;
    last_hum_y = hum_y;
  }

  if (last_x >= 0) {
    mylcd.Set_Draw_color(TEMP_COLOR);
    mylcd.Fill_Circle(last_x, last_temp_y, 2);
    mylcd.Set_Draw_color(HUM_COLOR);
    mylcd.Fill_Circle(last_x, last_hum_y, 2);
  }

  mylcd.Set_Draw_color(AXIS_COLOR);
  static const char* labels[] = {"-12h", "-9h", "-6h", "-3h", "now"};
  int screen_w = mylcd.Get_Display_Width();
  for (int i = 0; i < 5; i++) {
    int x = GRAPH_X + GRAPH_W * i / 4;
    mylcd.Draw_Fast_VLine(x, GRAPH_BOTTOM, 5);
    int text_w = strlen(labels[i]) * 12;
    int tx = constrain(x - text_w / 2, 0, screen_w - text_w);
    printText(labels[i], tx, GRAPH_BOTTOM + 10, TEXT_COLOR, 2);
  }
  drawBurnTimeLabelUnlocked();

  giveLcd();
  return true;
}

bool drawGraphFromSD() {
  if (!takeSd(2500)) {
    Serial.println(F("[draw] SD busy"));
    return false;
  }

  int count = loadGraphPoints();
  giveSd();
  if (count < 0) return false;
  int labelTop = GRAPH_BOTTOM + 6;
  int labelBottom = GRAPH_BOTTOM + GRAPH_TIME_LABEL_H - 2;
  int screenHeight = mylcd.Get_Display_Height();
  if (labelBottom >= screenHeight) labelBottom = screenHeight - 1;
  if (!drawBackgroundRegion(GRAPH_X, GRAPH_Y, GRAPH_W + 1, GRAPH_H + 1) ||
      !drawBackgroundRegion(GRAPH_X, labelTop, GRAPH_W + 1, labelBottom - labelTop + 1)) {
    Serial.println(F("[draw] cannot restore graph background"));
    return false;
  }
  return drawGraphPoints(count);
}
