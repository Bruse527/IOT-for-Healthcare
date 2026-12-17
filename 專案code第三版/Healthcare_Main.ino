// ============================================================================
// Healthcare IoT - Integrated Main Sketch
// ESP32 NodeMCU-32S
//
// 功能：
// 1. OLED 圖案出現次數記憶測驗
// 2. 單一按鈕：短按啟動/計數、長按確認
// 3. 超音波自動偵測靠近 (持續 3 秒自動觸發生理量測 + 30 秒冷卻防呆)
// 4. M5Stack MAX30100 心率 / 血氧量測
// 5. DHT22 溫濕度監測
// 6. 光敏感測器 & 蜂鳴器異常提醒
// 7. Preferences 用藥設定儲存 & LittleFS 日誌與離線事件佇列
// 8. Wi-Fi / GAS 定時狀態上報與異常事件上傳
// ============================================================================

// ============================================================================
// 01. LIBRARIES
// ============================================================================
#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <MAX30100_PulseOximeter.h>
#include <DHT.h>

#include <Preferences.h>
#include <FS.h>
#include <LittleFS.h>

#include <ArduinoJson.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>

#include <vector>
#include <math.h>
#include <time.h>

// ============================================================================
// 02. USER CONFIGURATION
// ============================================================================
const char* WIFI_SSID = "柏翰的秋吉阿";
const char* WIFI_PASSWORD = "abianbabadasiya";

const char* GAS_URL =
    "https://script.google.com/macros/s/AKfycbyfLJUPyM3F6tgp1fny9in_Nz3wWIa0ZO7GiT1mh4Uek53KhhiGSXQCnHKiIsf1zj7M/exec";

const bool WIFI_ENABLED = true;
const bool CLOUD_ENABLED = true;

// 蜂鳴器類型設定 (有源蜂鳴器填 false，無源蜂鳴器填 true)
const bool PASSIVE_BUZZER = false;

// 超音波偵測靠近、量測穩定時間與定時上報設定
const long PRESENCE_THRESHOLD_CM = 25;                 // 靠近門檻改為 25 公分，避免桌面雜物誤觸
const unsigned long PRESENCE_CONFIRM_MS = 5000;        // 持續靠近 5 秒觸發
const unsigned long PRESENCE_COOLDOWN_MS = 30000;      // 量測後冷卻 30 秒
const unsigned long VITAL_STABILIZE_MS = 5000;         // 量測前 5 秒穩定採樣期
const unsigned long FINGER_CONFIRM_MS = 1000;
const unsigned long FINGER_LOST_MS = 500;
const unsigned long VITAL_SAMPLE_INTERVAL = 1000;
const unsigned long VITAL_DRAW_INTERVAL = 500;
const unsigned long VITAL_TIMEOUT_MS = 45000;
const unsigned long PERIODIC_REPORT_INTERVAL = 60000;  // 定時上報間隔 (60 秒)
const int MAX_UPLOAD_RETRIES = 5;                      // 單筆離線事件最多重試 5 次

// ============================================================================
// 03. HARDWARE PIN DEFINITIONS
// ============================================================================
const int OLED_SDA_PIN = 21;
const int OLED_SCL_PIN = 22;

const int MAX30100_SDA_PIN = 19;
const int MAX30100_SCL_PIN = 18;

const int DHT22_PIN = 14;
const int PHOTO_SENSITIVE_PIN = 34;
const int HCSR04_TRIG_PIN = 16;
const int HCSR04_ECHO_PIN = 17;
const int BUTTON_PIN = 27;
const int BEEP_PIN = 25;

// ============================================================================
// 04. DISPLAY AND SENSOR OBJECTS
// ============================================================================
Adafruit_SSD1306 display(128, 64, &Wire1, -1, 100000UL, 100000UL);
U8G2_FOR_ADAFRUIT_GFX u8g2;
PulseOximeter pox;
DHT dht(DHT22_PIN, DHT22);

bool displayReady = false;
bool poxReady = false;
bool littleFSReady = false;

// ============================================================================
// 05. SENSOR DATA
// ============================================================================
float latestTempC = NAN;
float latestHumidity = NAN;
int latestLightRaw = 0;
long latestDistanceCm = -1;
float latestHeartRate = 0.0f;
float latestSpO2 = 0.0f;
volatile bool beatDetectedFlag = false; // 脈搏跳動標記
unsigned long lastBeatTime = 0;
float currentMeasuringHr = 0.0f;
float currentMeasuringSpo2 = 0.0f;
int validVitalCount = 0; // 穩定有效讀數計數
// 手指偵測狀態
bool fingerTracking = false;
bool fingerConfirmed = false;
bool fingerLossTracking = false;

// 手指偵測計時
unsigned long fingerDetectedSince = 0;
unsigned long fingerLostSince = 0;

// 生理量測計時
unsigned long vitalStabilizeStart = 0;
unsigned long lastVitalSampleTime = 0;
unsigned long lastVitalDrawTime = 0;

// 生理數值累計
float vitalHrSum = 0.0f;
float vitalSpo2Sum = 0.0f;


bool temperatureAlert = false;
bool temperatureAlertEventQueued = false;

// ============================================================================
// 06. SYSTEM TIMING
// ============================================================================
unsigned long lastSensorReadTime = 0;
const unsigned long SENSOR_READ_INTERVAL = 10000;

unsigned long lastDisplayUpdateTime = 0;
const unsigned long DISPLAY_UPDATE_INTERVAL = 300;

unsigned long lastWiFiCheckTime = 0;
const unsigned long WIFI_CHECK_INTERVAL = 10000;

unsigned long lastQueueCheckTime = 0;
const unsigned long QUEUE_CHECK_INTERVAL = 10000;

unsigned long lastPeriodicReportTime = 0;
unsigned long lastPresenceEndTime = 0;
bool presenceCooldownActive = false;

unsigned long lastQueueDisplayRefresh = 0;
const unsigned long QUEUE_DISPLAY_REFRESH_INTERVAL = 2000;
int cachedPendingCount = 0;

// 按鈕操作保護期計時 (按完按鈕後 10 秒內暫停超音波自動觸發)
unsigned long lastButtonActionTime = 0;
const unsigned long BUTTON_PRESENCE_GRACE_MS = 10000;
unsigned long lastStandbyDistTime = 0;

// ============================================================================
// 07 & 08. SYSTEM, SAFETY FSM & MENU STATES
// ============================================================================
enum SystemState {
    STATE_IDLE,
    STATE_ALERT,
    STATE_CONFIRM_SAFE
};
SystemState currentSystemState = STATE_IDLE;

enum SafetyState {
    STANDBY,
    DETECTING_PRESENCE,
    ALERTING,
    PATTERN_DISPLAY,
    WAITING_INPUT,
    VITAL_MEASUREMENT,
    COMPLETED,
    MEASUREMENT_FAILED,
    NO_RESPONSE
};
SafetyState currentSafetyState = STANDBY;

enum StandbyPage {
    PAGE_HOME = 0,
    PAGE_MENU,
    PAGE_ENV,
    PAGE_NET
};
StandbyPage currentStandbyPage = PAGE_HOME;

const int MENU_ITEM_COUNT = 6;
const char* MENU_ITEMS[MENU_ITEM_COUNT] = {
    "1. 监测主画面",
    "2. 平安测验",
    "3. 心率血氧",
    "4. 服药打卡",  
    "5. 室内环境",
    "6. 网络状态"
};
int menuCursor = 0;
unsigned long lastMenuActivityTime = 0;
const unsigned long MENU_AUTO_RETURN_MS = 30000;

bool quizTriggeredThisSession = false;
bool presenceTriggeredThisSession = false;

void transitionTo(SafetyState newState);
void drawStandbyPageNow();
// ============================================================================
// 09. MEMORY QUIZ SETTINGS (7 個圖案、放慢節奏、3 秒倒數緩衝)
// ============================================================================
enum PatternType {
    PATTERN_STAR = 0,
    PATTERN_HEART,
    PATTERN_CIRCLE,
    PATTERN_SQUARE,
    PATTERN_TRIANGLE,
    PATTERN_COUNT
};

const int MAX_PATTERN_LENGTH = 12;
int patternSequence[MAX_PATTERN_LENGTH];
int patternLength = 7; // ★ 改為 7 個圖案
int currentPatternIndex = 0;

int targetPattern = 0;
int correctAnswer = 0;
int userAnswer = 0;
bool quizCorrect = false;

// ★ 圖案節奏放慢：停留 1.5 秒、間隔 0.6 秒
const unsigned long PATTERN_SHOW_TIME = 1500; // 每個圖案顯示 1.5 秒 (原本 900ms 太快)
const unsigned long PATTERN_GAP_TIME = 600;   // 圖案間隔 0.6 秒 (原本 350ms)
const unsigned long QUESTION_TIMEOUT = 30000;
const unsigned long ALERT_DURATION = 3200;    // 測驗開始前給 3 秒倒數緩衝
const unsigned long MEASUREMENT_TIMEOUT = 15000;
const unsigned long RESULT_DISPLAY_TIME = 5000;

unsigned long patternTimer = 0;
unsigned long stateStartTime = 0;
unsigned long questionStartTime = 0;
unsigned long quizStartTime = 0;
unsigned long reactionTime = 0;
bool patternVisible = false;

// ============================================================================
// 10. BUTTON CONTROL 
// ============================================================================
const int BUTTON_ACTIVE_STATE = HIGH; // 3 腳按鍵模組按下為 HIGH
const unsigned long BUTTON_DEBOUNCE_MS = 15;     // 消抖縮短至 15ms，提升靈敏度
const unsigned long BUTTON_LONG_PRESS_MS = 1200;  // 長按時間縮短至 1.2 秒，更快觸發

bool buttonRawState = LOW;
bool buttonStableState = LOW;
unsigned long buttonDebounceTime = 0;
unsigned long buttonPressStartTime = 0;
bool longPressTriggered = false;

bool shortPressEvent = false;
bool longPressEvent = false;

// ============================================================================
// 11. STORAGE STRUCTURES
// ============================================================================
struct MedicationSetting {
    char name[32];
    char time[16];
    char instruction[64];
    bool isRepeating;
    bool isEnabled;
    bool isActive;
};

struct LogEntry {
    unsigned long timestamp;
    char entryType[24];
    float value1;
    char details[96];
};

struct PendingEvent {
    unsigned long timestamp;
    char eventType[32];
    String payload;
    int attemptCount;
};

// ============================================================================
// 12. STORAGE MANAGER (ArduinoJson v7.x)
// ============================================================================
class StorageManager {
private:
    Preferences preferences;
    const char* LOG_FILE_PATH = "/daily_logs.json";
    const char* QUEUE_FILE_PATH = "/pending_queue.json";
    const int MAX_LOG_ENTRIES = 100;
    const int MAX_QUEUE_SIZE = 15;

public:
    bool begin() {
        if (!LittleFS.begin(true)) {
            Serial.println("[LittleFS] 初始化失敗");
            return false;
        }
        Serial.println("[LittleFS] 初始化成功");
        return true;
    }

    void saveMedicationSetting(const MedicationSetting& setting) {
        preferences.begin("app_config", false);
        preferences.putString("med_name", setting.name);
        preferences.putString("med_time", setting.time);
        preferences.putString("med_instruction", setting.instruction);
        preferences.putBool("med_enabled", setting.isEnabled);
        preferences.putBool("med_repeating", setting.isRepeating);
        preferences.putBool("med_active", setting.isActive);
        preferences.end();
        Serial.println("[NVS] 用藥設定已儲存");
    }

    MedicationSetting loadMedicationSetting() {
        MedicationSetting setting = {};
        preferences.begin("app_config", true);
        preferences.getString("med_name", setting.name, sizeof(setting.name));
        preferences.getString("med_time", setting.time, sizeof(setting.time));
        preferences.getString("med_instruction", setting.instruction, sizeof(setting.instruction));
        setting.isEnabled = preferences.getBool("med_enabled", false);
        setting.isRepeating = preferences.getBool("med_repeating", false);
        setting.isActive = preferences.getBool("med_active", false);
        preferences.end();
        return setting;
    }

    void saveLog(const char* type, float value, const char* details) {
        if (!littleFSReady) return;

        JsonDocument doc;
        File file = LittleFS.open(LOG_FILE_PATH, "r");
        if (file) {
            DeserializationError error = deserializeJson(doc, file);
            file.close();
            if (error || !doc.is<JsonArray>()) doc.clear();
        }
        if (!doc.is<JsonArray>()) doc.to<JsonArray>();

        JsonArray arr = doc.as<JsonArray>();
        if (arr.size() >= MAX_LOG_ENTRIES) arr.remove(0);

        JsonObject obj = arr.add<JsonObject>();
        obj["timestamp"] = millis();
        obj["type"] = type;
        obj["value"] = isnan(value) ? 0.0f : value;
        obj["details"] = details;

        File output = LittleFS.open(LOG_FILE_PATH, "w");
        if (!output) {
            Serial.println("[LittleFS] 日誌寫入失敗");
            return;
        }
        serializeJson(doc, output);
        output.close();
    }

    void queuePendingEvent(const char* eventType, const String& payload) {
        if (!littleFSReady) return;

        JsonDocument doc;
        File file = LittleFS.open(QUEUE_FILE_PATH, "r");
        if (file) {
            DeserializationError error = deserializeJson(doc, file);
            file.close();
            if (error || !doc.is<JsonArray>()) doc.clear();
        }
        if (!doc.is<JsonArray>()) doc.to<JsonArray>();

        JsonArray arr = doc.as<JsonArray>();
        if (arr.size() >= MAX_QUEUE_SIZE) {
            arr.remove(0);
            Serial.println("[Queue] 佇列已滿，移除最舊事件");
        }

        JsonObject obj = arr.add<JsonObject>();
        obj["timestamp"] = millis();
        obj["eventType"] = eventType;
        obj["payload"] = payload;
        obj["attemptCount"] = 0;

        File output = LittleFS.open(QUEUE_FILE_PATH, "w");
        if (!output) {
            Serial.println("[Queue] 寫入失敗");
            return;
        }
        serializeJson(doc, output);
        output.close();
        Serial.printf("[Queue] 已加入離線佇列：%s\n", eventType);
    }

    bool getFirstPendingEvent(String& eventType, String& payload, int& attempts) {
        if (!littleFSReady) return false;
        File file = LittleFS.open(QUEUE_FILE_PATH, "r");
        if (!file) return false;

        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, file);
        file.close();
        if (error || !doc.is<JsonArray>()) return false;

        JsonArray arr = doc.as<JsonArray>();
        if (arr.size() == 0) return false;

        JsonObject obj = arr[0];
        eventType = obj["eventType"].as<String>();
        payload = obj["payload"].as<String>();
        attempts = obj["attemptCount"] | 0;
        return true;
    }

    void removeFirstPendingEvent() {
        if (!littleFSReady) return;
        File file = LittleFS.open(QUEUE_FILE_PATH, "r");
        if (!file) return;

        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, file);
        file.close();
        if (error || !doc.is<JsonArray>()) return;

        JsonArray arr = doc.as<JsonArray>();
        if (arr.size() > 0) arr.remove(0);

        File output = LittleFS.open(QUEUE_FILE_PATH, "w");
        if (!output) return;
        serializeJson(doc, output);
        output.close();
    }

    void increaseFirstAttempt() {
        if (!littleFSReady) return;
        File file = LittleFS.open(QUEUE_FILE_PATH, "r");
        if (!file) return;

        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, file);
        file.close();
        if (error || !doc.is<JsonArray>()) return;

        JsonArray arr = doc.as<JsonArray>();
        if (arr.size() == 0) return;

        int attempts = arr[0]["attemptCount"] | 0;
        arr[0]["attemptCount"] = attempts + 1;

        File output = LittleFS.open(QUEUE_FILE_PATH, "w");
        if (!output) return;
        serializeJson(doc, output);
        output.close();
    }

    bool hasPendingEvents() {
        if (!littleFSReady) return false;
        File file = LittleFS.open(QUEUE_FILE_PATH, "r");
        if (!file) return false;

        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, file);
        file.close();
        if (error || !doc.is<JsonArray>()) return false;
        return doc.as<JsonArray>().size() > 0;
    }

    int getPendingCount() {
        if (!littleFSReady) return 0;

        File file = LittleFS.open(QUEUE_FILE_PATH, "r");
        if (!file) return 0;

        JsonDocument doc;
        DeserializationError error = deserializeJson(doc, file);
        file.close();

        if (error || !doc.is<JsonArray>()) return 0;
        return doc.as<JsonArray>().size();
    }
};

StorageManager storageManager;

// ============================================================================
// 13. BUTTON & BUZZER HELPERS
// ============================================================================
void setBuzzer(bool on) {
    if (PASSIVE_BUZZER) {
        if (on) tone(BEEP_PIN, 2000);
        else noTone(BEEP_PIN);
    } else {
        digitalWrite(BEEP_PIN, on ? HIGH : LOW);
    }
}

void updateButton() {
    shortPressEvent = false;
    longPressEvent = false;

    bool reading = digitalRead(BUTTON_PIN);

    // 只要讀到的電位跟上一次 raw 狀態不同，就重置消抖計時器
    if (reading != buttonRawState) {
        buttonDebounceTime = millis();
        buttonRawState = reading;
    }

    // 超過 15ms 消抖時間，確認為穩定狀態
    if (millis() - buttonDebounceTime >= BUTTON_DEBOUNCE_MS) {
        if (reading != buttonStableState) {
            buttonStableState = reading;

            if (buttonStableState == BUTTON_ACTIVE_STATE) {
                // 【動作 A：剛按下】
                buttonPressStartTime = millis();
                longPressTriggered = false;
                Serial.println("[BTN] 按下...");
            } 
            else {
                // 【動作 B：剛放開】
                // 如果直到放開都還沒被判定為長按，那它就是漂亮的「短按」！
                if (!longPressTriggered) {
                    shortPressEvent = true;
                    Serial.println("[BTN] >>> 觸發短按！");
                }
            }
        }
    }

    // 【動作 C：按住不放中檢查長按】
    // 只要壓著超過 1.2 秒，且還沒觸發過長按，就立刻標記長按
    if (buttonStableState == BUTTON_ACTIVE_STATE && !longPressTriggered &&
        millis() - buttonPressStartTime >= BUTTON_LONG_PRESS_MS) {
        longPressTriggered = true;
        longPressEvent = true;
        Serial.println("[BTN] >>> 觸發長按！");
    }
}

// ============================================================================
// 14 & 15. SENSORS
// ============================================================================
long readUltrasoundCm() {
    digitalWrite(HCSR04_TRIG_PIN, LOW);
    delayMicroseconds(2);
    digitalWrite(HCSR04_TRIG_PIN, HIGH);
    delayMicroseconds(10);
    digitalWrite(HCSR04_TRIG_PIN, LOW);

    long duration = pulseIn(HCSR04_ECHO_PIN, HIGH, 30000);
    if (duration <= 0) return -1;
    return (long)(duration * 0.0343 / 2.0);
}

void resetVitalMeasurement() {

    fingerTracking = false;
    fingerConfirmed = false;
    fingerLossTracking = false;

    fingerDetectedSince = 0;
    fingerLostSince = 0;

    vitalStabilizeStart = 0;
    lastVitalSampleTime = 0;
    lastVitalDrawTime = 0;

    currentMeasuringHr = 0.0f;
    currentMeasuringSpo2 = 0.0f;

    vitalHrSum = 0.0f;
    vitalSpo2Sum = 0.0f;
    validVitalCount = 0;

    beatDetectedFlag = false;
    lastBeatTime = 0;
}

// 每次 MAX30100 抓到一次心跳時自動觸發
void onBeatDetected() {
    beatDetectedFlag = true;
    lastBeatTime = millis();
}

bool readMax30100Vitals(float& hrOut, float& spo2Out) {

    hrOut = 0.0f;
    spo2Out = 0.0f;

    if (!poxReady) return false;

    // 確認手指存在及原始資料有效
    if (!pox.isFingerDetected()) return false;

    float hr = pox.getHeartRate();
    float spo2 = pox.getSpO2();

    if (hr >= 40.0f && hr <= 220.0f &&
        spo2 >= 70.0f && spo2 <= 100.0f) {

        hrOut = hr;
        spo2Out = spo2;

        return true;
    }

    return false;
}
// ============================================================================
// 16 & 17. OLED DRAWING & U8G2 中文顯示函數 (使用 gb2312a 精簡字庫)
// ============================================================================
void drawStar(int cx, int cy) {
    display.drawLine(cx, cy - 14, cx + 4, cy - 4, WHITE);
    display.drawLine(cx + 4, cy - 4, cx + 14, cy - 4, WHITE);
    display.drawLine(cx + 14, cy - 4, cx + 6, cy + 3, WHITE);
    display.drawLine(cx + 6, cy + 3, cx + 9, cy + 14, WHITE);
    display.drawLine(cx + 9, cy + 14, cx, cy + 7, WHITE);
    display.drawLine(cx, cy + 7, cx - 9, cy + 14, WHITE);
    display.drawLine(cx - 9, cy + 14, cx - 6, cy + 3, WHITE);
    display.drawLine(cx - 6, cy + 3, cx - 14, cy - 4, WHITE);
    display.drawLine(cx - 14, cy - 4, cx - 4, cy - 4, WHITE);
    display.drawLine(cx - 4, cy - 4, cx, cy - 14, WHITE);
}

void drawHeart(int cx, int cy) {
    display.fillCircle(cx - 5, cy - 4, 7, WHITE);
    display.fillCircle(cx + 5, cy - 4, 7, WHITE);
    display.fillTriangle(cx - 12, cy - 1, cx + 12, cy - 1, cx, cy + 15, WHITE);
}

void drawCircle(int cx, int cy) {
    display.drawCircle(cx, cy, 14, WHITE);
}

void drawSquare(int cx, int cy) {
    display.drawRect(cx - 12, cy - 12, 24, 24, WHITE);
}

void drawTriangle(int cx, int cy) {
    display.drawTriangle(cx, cy - 14, cx - 14, cy + 12, cx + 14, cy + 12, WHITE);
}

void drawPattern(int pattern) {
    if (!displayReady) return;
    display.clearDisplay();

    u8g2.setForegroundColor(WHITE);
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(0, 11);
    u8g2.print("记忆测验");
    display.drawFastHLine(0, 14, 128, WHITE);

    int cx = 64, cy = 40;
    switch (pattern) {
        case PATTERN_STAR:     drawStar(cx, cy); break;
        case PATTERN_HEART:    drawHeart(cx, cy); break;
        case PATTERN_CIRCLE:   drawCircle(cx, cy); break;
        case PATTERN_SQUARE:   drawSquare(cx, cy); break;
        case PATTERN_TRIANGLE: drawTriangle(cx, cy); break;
    }
    display.display();
}

void showMessage(const char* line1, const char* line2 = "", const char* line3 = "") {
    if (!displayReady) return;
    display.clearDisplay();

    u8g2.setForegroundColor(WHITE);
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(2, 18); u8g2.print(line1);
    u8g2.setCursor(2, 36); u8g2.print(line2);
    u8g2.setCursor(2, 54); u8g2.print(line3);

    display.display();
}

void showQuestion() {
    if (!displayReady) return;
    display.clearDisplay();

    u8g2.setForegroundColor(WHITE);
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(0, 11);
    u8g2.print("刚才出现几次?");
    display.drawFastHLine(0, 14, 128, WHITE);

    int cx = 28, cy = 35;
    switch (targetPattern) {
        case PATTERN_STAR:     drawStar(cx, cy); break;
        case PATTERN_HEART:    drawHeart(cx, cy); break;
        case PATTERN_CIRCLE:   drawCircle(cx, cy); break;
        case PATTERN_SQUARE:   drawSquare(cx, cy); break;
        case PATTERN_TRIANGLE: drawTriangle(cx, cy); break;
    }

    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(74, 26);
    u8g2.print("答案:");

    u8g2.setFont(u8g2_font_helvB18_tr);
    u8g2.setCursor(84, 49);
    u8g2.print(userAnswer);

    display.drawFastHLine(0, 51, 128, WHITE);
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(4, 62);
    u8g2.print("短按+1  长按确认");

    display.display();
}

// ============================================================================
// 18. MEMORY QUIZ FUNCTIONS
// ============================================================================
void generatePattern() {
    correctAnswer = 0;
    userAnswer = 0;
    currentPatternIndex = 0;
    patternVisible = false;
    patternTimer = millis(); // 讓第一個圖案前有平靜間隔

    for (int i = 0; i < patternLength; i++) {
        patternSequence[i] = random(0, PATTERN_COUNT);
    }
    targetPattern = random(0, PATTERN_COUNT);

    for (int i = 0; i < patternLength; i++) {
        if (patternSequence[i] == targetPattern) correctAnswer++;
    }

    Serial.println("\n[Quiz] 新測驗開始 (7 個圖案)");
    Serial.printf("[Quiz] 目標圖案：%d | 正確答案：%d\n", targetPattern, correctAnswer);
}

void updatePatternDisplay() {
    unsigned long now = millis();
    if (currentPatternIndex >= patternLength) {
        transitionTo(WAITING_INPUT);
        return;
    }

    if (!patternVisible) {
        if (now - patternTimer >= PATTERN_GAP_TIME) {
            drawPattern(patternSequence[currentPatternIndex]);
            patternVisible = true;
            patternTimer = now;
        }
    } else if (now - patternTimer >= PATTERN_SHOW_TIME) {
        // 圖案消失時短暫清空，消除視覺殘影
        display.clearDisplay();
        display.display();
        patternVisible = false;
        patternTimer = now;
        currentPatternIndex++;
    }
}

// ============================================================================
// 19 & 20. EVENT JSON GENERATION & CLOUD SYNC (v7.x 語法)
// ============================================================================
String createEventPayload(const char* eventType) {
    JsonDocument doc;

    doc["deviceId"] = "HeartCare_ESP32_01";
    doc["event_type"] = eventType;
    doc["uptimeMs"] = millis();

    if (isnan(latestTempC)) doc["temperature"] = nullptr;
    else doc["temperature"] = latestTempC;

    if (isnan(latestHumidity)) doc["humidity"] = nullptr;
    else doc["humidity"] = latestHumidity;

    doc["lightLevel"] = latestLightRaw;
    doc["distanceCm"] = latestDistanceCm;
    doc["heartRate"] = latestHeartRate;
    doc["spo2"] = latestSpO2;

    doc["quizCorrect"] = quizCorrect;
    doc["userAnswer"] = userAnswer;
    doc["correctAnswer"] = correctAnswer;
    doc["quizReactionMs"] = reactionTime;
    doc["battery"] = 100;

    String payload;
    serializeJson(doc, payload);
    return payload;
}

bool sendCloudPayload(const String& payload) {
    if (!CLOUD_ENABLED || WiFi.status() != WL_CONNECTED) return false;
    if (String(GAS_URL).indexOf("YOUR_DEPLOYMENT_ID") >= 0 ||
        String(GAS_URL).indexOf("請替換") >= 0) {
        Serial.println("[Cloud] 尚未設定有效的 GAS URL");
        return false;
    }

    WiFiClientSecure client;
    client.setInsecure();

    HTTPClient https;
    if (!https.begin(client, GAS_URL)) {
        Serial.println("[Cloud] HTTPS 初始化失敗");
        return false;
    }

    https.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    const char* headerKeys[] = {"Location"};
    https.collectHeaders(headerKeys, 1);
    https.addHeader("Content-Type", "application/json");

    int httpCode = https.POST(payload);
    Serial.printf("[Cloud] HTTP Code: %d\n", httpCode);

    if (httpCode == 302) {
        String location = https.header("Location");
        https.end();
        if (location.indexOf("accounts.google.com") >= 0) {
            Serial.println("[Cloud] 權限錯誤：請確認 GAS 部署「誰可以存取」為「所有人」");
            return false;
        }
        Serial.println("[Cloud] 傳送成功 (GAS 302 已執行)");
        return true;
    }

    String response = https.getString();
    https.end();

    if (httpCode >= 200 && httpCode < 300) {
        Serial.println("[Cloud] 傳送成功: " + response);
        return true;
    }

    Serial.println("[Cloud] 傳送失敗: " + response);
    return false;
}

void createCloudEvent(const char* eventType) {
    if (!CLOUD_ENABLED) return;
    String payload = createEventPayload(eventType);

    if (WiFi.status() == WL_CONNECTED) {
        Serial.printf("[Cloud] 即時傳送事件：%s\n", eventType);
        if (sendCloudPayload(payload)) {
            return;
        }
        Serial.println("[Cloud] 即時傳送失敗，轉入離線佇列");
    } else {
        Serial.println("[Cloud] 目前無網路，轉入離線佇列");
    }

    storageManager.queuePendingEvent(eventType, payload);
    cachedPendingCount = storageManager.getPendingCount();
}

void processPendingQueue() {
    if (!CLOUD_ENABLED || WiFi.status() != WL_CONNECTED) return;
    if (!storageManager.hasPendingEvents()) return;

    String eventType, payload;
    int attempts = 0;
    if (!storageManager.getFirstPendingEvent(eventType, payload, attempts)) return;

    Serial.printf("[Queue] 恢復連線補傳：%s (第 %d 次嘗試)\n", eventType.c_str(), attempts + 1);
    if (sendCloudPayload(payload)) {
        storageManager.removeFirstPendingEvent();
        cachedPendingCount = storageManager.getPendingCount();
    } else {
        if (attempts + 1 >= MAX_UPLOAD_RETRIES) {
            Serial.printf("[Queue] 事件 %s 已失敗 %d 次，自動略過移除\n",
                          eventType.c_str(), MAX_UPLOAD_RETRIES);
            storageManager.removeFirstPendingEvent();
            cachedPendingCount = storageManager.getPendingCount();
        } else {
            storageManager.increaseFirstAttempt();
        }
    }
}

void updatePeriodicReport() {
    if (!CLOUD_ENABLED) return;
    if (currentSafetyState != STANDBY) return;

    unsigned long now = millis();
    if (now - lastPeriodicReportTime >= PERIODIC_REPORT_INTERVAL) {
        lastPeriodicReportTime = now;
        Serial.println("[Cloud] 定時狀態上報 (periodic_status)");
        createCloudEvent("periodic_status");
    }
}

// ============================================================================
// 21. SENSOR MONITORING
// ============================================================================
void updateSensors() {
    if (currentSafetyState == VITAL_MEASUREMENT || currentSafetyState == DETECTING_PRESENCE) {
        return;
    }

    unsigned long now = millis();
    if (now - lastSensorReadTime < SENSOR_READ_INTERVAL) return;
    lastSensorReadTime = now;

    float temperature = dht.readTemperature();
    float humidity = dht.readHumidity();
    if (!isnan(temperature)) latestTempC = temperature;
    if (!isnan(humidity)) latestHumidity = humidity;

    latestLightRaw = analogRead(PHOTO_SENSITIVE_PIN);
    latestDistanceCm = readUltrasoundCm();

    temperatureAlert = (!isnan(latestTempC) && latestTempC > 35.0);

    Serial.println("\n========== Sensor Data ==========");
    if (!isnan(latestTempC)) Serial.printf("Temperature: %.1f C\n", latestTempC);
    else Serial.println("Temperature: ERROR");

    if (!isnan(latestHumidity)) Serial.printf("Humidity: %.1f %%\n", latestHumidity);
    else Serial.println("Humidity: ERROR");

    Serial.printf("Light: %d\n", latestLightRaw);
    Serial.printf("Distance: %ld cm\n", latestDistanceCm);
    Serial.printf("Heart Rate: %.1f bpm\n", latestHeartRate);
    Serial.printf("SpO2: %.1f %%\n", latestSpO2);
    Serial.println("=================================");

    storageManager.saveLog("Sensor", latestTempC, "Periodic sensor reading");

    if (temperatureAlert) {
        if (!temperatureAlertEventQueued) {
            Serial.println("[Alert] 溫度超過 35 C");
            storageManager.saveLog("TemperatureAlert", latestTempC, "Temperature above 35 C");
            createCloudEvent("temperature_alert");
            temperatureAlertEventQueued = true;
        }
    } else {
        temperatureAlertEventQueued = false;
    }
}

// ============================================================================
// 22. WIFI MANAGEMENT (非阻塞連線，確保開機按鈕秒速響應)
// ============================================================================
void connectWiFi() {
    if (!WIFI_ENABLED) {
        Serial.println("[WiFi] Wi-Fi 功能尚未啟用");
        return;
    }

    WiFi.mode(WIFI_STA);
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);

    Serial.println("[WiFi] 背景連線中...");
}

void updateWiFi() {
    if (!WIFI_ENABLED) return;
    if (millis() - lastWiFiCheckTime < WIFI_CHECK_INTERVAL) return;
    lastWiFiCheckTime = millis();

    if (WiFi.status() == WL_CONNECTED) {
        return;
    }

    Serial.println("[WiFi] 連線中斷，重新連線");
    WiFi.disconnect();
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
}

// ============================================================================
// NTP TIME SYNC (網路自動校時 - 台灣時間 GMT+8)
// ============================================================================
void initNtpTime() {
    // 參數: gmtOffset_sec, daylightOffset_sec, ntpServer1, ntpServer2
    // 8 小時 = 28800 秒
    configTime(28800, 0, "pool.ntp.org", "time.nist.gov");
    Serial.println("[NTP] 正在同步網路時間...");
}

String getFormattedTime() {

    // 直接讀取系統時間，不使用會阻塞的 getLocalTime()
    time_t now = time(nullptr);

    // 尚未完成 NTP 同步，避免顯示錯誤時間
    if (now < 1483228800) {
        return "--:--";
    }

    struct tm timeinfo;

    if (localtime_r(&now, &timeinfo) == nullptr) {
        return "--:--";
    }

    char timeStr[6];

    strftime(timeStr, sizeof(timeStr), "%H:%M", &timeinfo);

    return String(timeStr);
}
// ============================================================================
// 23. SAFETY FSM & MENU CONTROL (修復短按切換衝突)
// ============================================================================
void transitionTo(SafetyState newState) {
    if (currentSafetyState == newState) return;
    Serial.printf("[FSM] %d -> %d\n", currentSafetyState, newState);

    currentSafetyState = newState;
    stateStartTime = millis();

    switch (newState) {
        case STANDBY:
            currentSystemState = STATE_IDLE;
            currentStandbyPage = PAGE_HOME;
            lastDisplayUpdateTime = 0;
            break;

        case DETECTING_PRESENCE:
            currentSystemState = STATE_IDLE;
            showMessage("检测到靠近", "请保持静止 3 秒", "短按可打开选单");
            break;

        case ALERTING:
            currentSystemState = STATE_CONFIRM_SAFE;
            break;

        case PATTERN_DISPLAY:
            generatePattern();
            break;

        case WAITING_INPUT:
            userAnswer = 0;
            questionStartTime = millis();
            showQuestion();
            break;

        case VITAL_MEASUREMENT:

            resetVitalMeasurement();

            showMessage("等待手指放置",
                          "请轻放手指",
                            "短按可取消回选单");

    Serial.println("[Vital] 等待手指放置...");

    break;

        case COMPLETED:
            showMessage("确认完成", "数据已保存!", "谢谢!");
            break;

        case MEASUREMENT_FAILED:
            showMessage("量测超时/失败", "请稍后再试");
            break;

        case NO_RESPONSE:
            showMessage("无回应", "请确认长者状态");
            break;
    }
}

void startSafetyCheck() {
    quizStartTime = millis();
    quizCorrect = false;
    reactionTime = 0;
    quizTriggeredThisSession = true;
    presenceTriggeredThisSession = false;

    Serial.println("[Safety] 開始平安確認 (按鈕觸發)");
    storageManager.saveLog("SafetyCheckStart", 0, "Safety check started");
    transitionTo(ALERTING);
}

void startVitalCheckOnly() {
    quizTriggeredThisSession = false;
    presenceTriggeredThisSession = false;
    Serial.println("[Safety] 手動啟動單獨生理量測 (心率/血氧)");
    transitionTo(VITAL_MEASUREMENT);
}

// 長輩實體按鍵服藥打卡
void handleMedicationCheckin() {
    Serial.println("[Medication] 長輩按下按鈕進行服藥打卡！");

    // 1. 嗶一聲，畫面上先顯示處理中
    setBuzzer(true); delay(80); setBuzzer(false);
    display.clearDisplay();
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setForegroundColor(WHITE);
    u8g2.setCursor(4, 25); u8g2.print("正在记录服药...");
    u8g2.setCursor(4, 45); u8g2.print("请稍候");
    display.display();

    // 2. 建立打卡 JSON 封包
    String payload = createEventPayload("medication_taken");

    // 3. 強制即時透過網路發送給 GAS 雲端
    bool sendSuccess = false;
    if (WiFi.status() == WL_CONNECTED) {
        Serial.println("[Cloud] 正在強制即時上傳服藥打卡...");
        sendSuccess = sendCloudPayload(payload);
    } else {
        Serial.println("[WiFi] 警告：目前無網路連線，無法即時上傳打卡！");
    }

    // 4. 依據發送結果給予長者不同的聲音回饋
    if (sendSuccess) {
        // 成功：輕快雙聲嗶嗶
        setBuzzer(true); delay(100); setBuzzer(false); delay(80);
        setBuzzer(true); delay(100); setBuzzer(false);

        display.clearDisplay();
        u8g2.setCursor(4, 18); u8g2.print("服药打卡成功!");
        u8g2.setCursor(4, 36); u8g2.print("已为您记录时间");
        u8g2.setCursor(4, 54); u8g2.print("家人已收到通知!");
        display.display();
    } else {
        // 失敗或沒網路：低音長嗶一聲提示（並存入離線佇列備用）
        storageManager.queuePendingEvent("medication_taken", payload);
        cachedPendingCount = storageManager.getPendingCount();

        setBuzzer(true); delay(400); setBuzzer(false);

        display.clearDisplay();
        u8g2.setCursor(4, 18); u8g2.print("网络异常 (离线中)");
        u8g2.setCursor(4, 36); u8g2.print("已存入本地队列");
        u8g2.setCursor(4, 54); u8g2.print("联网后自动补传");
        display.display();
    }

    delay(2500); // 停留 2.5 秒讓長者看清畫面

    currentStandbyPage = PAGE_HOME;
    lastDisplayUpdateTime = 0;
    lastButtonActionTime = millis(); // 給 10 秒靜置保護期
}

void openMenuFromInterrupt() {
    lastButtonActionTime = millis();
    lastMenuActivityTime = millis();
    presenceTriggeredThisSession = false;
    quizTriggeredThisSession = false;
    transitionTo(STANDBY);
    currentStandbyPage = PAGE_MENU;
    menuCursor = 0;
    lastDisplayUpdateTime = 0;
}

void handleStandbyButton() {

    // =============================================================
    // 1. 短按事件
    // =============================================================
    if (shortPressEvent) {

        shortPressEvent = false;

        lastButtonActionTime = millis();
        lastMenuActivityTime = millis();

        Serial.println("[BTN_DEBUG] 捕獲短按事件！");
        Serial.printf("[BTN_DEBUG] 目前頁面：%d\n", currentStandbyPage);

        if (currentStandbyPage == PAGE_HOME) {

            // 首頁短按：直接進入功能選單
            currentStandbyPage = PAGE_MENU;
            menuCursor = 0;

            Serial.println("[Menu] 首頁 -> 進入功能選單");

        }
        else if (currentStandbyPage == PAGE_MENU) {

            // 選單短按：移動至下一個項目
            menuCursor++;

            if (menuCursor >= MENU_ITEM_COUNT) {
                menuCursor = 0;
            }

            Serial.printf(
                "[Menu] 游標移動至索引：%d (%s)\n",
                menuCursor,
                MENU_ITEMS[menuCursor]
            );

        }
        else {

            // 子頁面短按：返回功能選單
            currentStandbyPage = PAGE_MENU;

            Serial.println("[Menu] 子頁面 -> 返回功能選單");
        }

        // ★ 關鍵修改：直接繪製目前頁面
        drawStandbyPageNow();

        return;
    }


    // =============================================================
    // 2. 長按事件
    // =============================================================
    if (longPressEvent) {

        longPressEvent = false;

        lastButtonActionTime = millis();
        lastMenuActivityTime = millis();

        Serial.println("[BTN_DEBUG] 捕獲長按事件！");

        if (currentStandbyPage == PAGE_HOME) {

            Serial.println("[Menu] 首頁長按 -> 啟動平安測驗");

            startSafetyCheck();

        }
        else if (currentStandbyPage == PAGE_MENU) {

            Serial.printf(
                "[Menu] 長按確認：索引 %d -> %s\n",
                menuCursor,
                MENU_ITEMS[menuCursor]
            );

            switch (menuCursor) {

                case 0:
                    currentStandbyPage = PAGE_HOME;
                    break;

                case 1:
                    startSafetyCheck();
                    break;

                case 2:
                    startVitalCheckOnly();
                    break;

                case 3:
                    handleMedicationCheckin();
                    break;

                case 4:
                    currentStandbyPage = PAGE_ENV;
                    break;

                case 5:
                    currentStandbyPage = PAGE_NET;
                    break;
            }
        }
        else if (
            currentStandbyPage == PAGE_ENV ||
            currentStandbyPage == PAGE_NET
        ) {

            currentStandbyPage = PAGE_HOME;

            Serial.println("[Menu] 子頁面長按 -> 返回主畫面");
        }

        // 如果仍在待機狀態，立即刷新畫面
        if (currentSafetyState == STANDBY) {
            drawStandbyPageNow();
        }

        return;
    }
}

void handleDetectingPresence() {
    static unsigned long lastPingTime = 0;
    static unsigned long lastScreenRefresh = 0;
    unsigned long now = millis();

    // 短按優先取消自動測量，直接進入功能選單
    if (shortPressEvent) {
        shortPressEvent = false;
        Serial.println("[Menu] 短按取消靠近偵測，進入功能選單");
        openMenuFromInterrupt();
        return;
    }

    if (longPressEvent) {
        longPressEvent = false;
        startSafetyCheck();
        return;
    }

    if (now - lastPingTime >= 250) {
        lastPingTime = now;
        latestDistanceCm = readUltrasoundCm();
    }

    if (latestDistanceCm <= 0 || latestDistanceCm > PRESENCE_THRESHOLD_CM) {
        Serial.println("[FSM] DETECTING_PRESENCE -> STANDBY: 使用者離開範圍");
        transitionTo(STANDBY);
        return;
    }

    if (now - lastScreenRefresh >= 400) {
        lastScreenRefresh = now;
        unsigned long elapsed = now - stateStartTime;
        int remainSec = (elapsed < PRESENCE_CONFIRM_MS)
            ? (int)((PRESENCE_CONFIRM_MS - elapsed + 999) / 1000) : 0;

        char line2[32], line3[32];
        snprintf(line2, sizeof(line2), "%d 秒后自动量测", remainSec);
        snprintf(line3, sizeof(line3), "距离:%ldcm 短按选单", latestDistanceCm);
        showMessage("检测到靠近", line2, line3);
    }

    if (now - stateStartTime >= PRESENCE_CONFIRM_MS) {
        Serial.println("[FSM] DETECTING_PRESENCE -> VITAL_MEASUREMENT: 存在確認，啟動自動量測");
        quizTriggeredThisSession = false;
        presenceTriggeredThisSession = true;
        storageManager.saveLog("PresenceDetected", (float)latestDistanceCm, "Auto vital check triggered");
        transitionTo(VITAL_MEASUREMENT);
    }
}

void handleAlerting() {
    unsigned long elapsed = millis() - stateStartTime;

    // 測驗開始前的 3 秒倒數提示，並伴隨短促提示音 (非持續長鳴)
    if (elapsed < 1000) {
        setBuzzer(elapsed < 120); // 嗶一聲 120ms
        showMessage("记忆测验准备", "3 秒后开始...", "请注意看屏幕");
    } else if (elapsed < 2000) {
        setBuzzer(elapsed >= 1000 && elapsed < 1120);
        showMessage("记忆测验准备", "2 秒后开始...", "请记住图案");
    } else if (elapsed < 3000) {
        setBuzzer(elapsed >= 2000 && elapsed < 2120);
        showMessage("记忆测验准备", "1 秒后开始...", "准备开始!");
    } else {
        setBuzzer(false);
    }

    // 倒數結束，正式進入圖案播放
    if (elapsed >= ALERT_DURATION) {
        setBuzzer(false);
        transitionTo(PATTERN_DISPLAY);
    }
}

void handlePatternDisplay() {
    updatePatternDisplay();
}

void handleWaitingInput() {
    if (millis() - questionStartTime >= QUESTION_TIMEOUT) {
        transitionTo(NO_RESPONSE);
        return;
    }

    if (shortPressEvent) {
        userAnswer++;
        if (userAnswer > patternLength) userAnswer = 0;
        showQuestion();
        Serial.printf("[Quiz] 使用者答案：%d\n", userAnswer);
        shortPressEvent = false;
    }

    if (longPressEvent) {
        reactionTime = millis() - questionStartTime;
        quizCorrect = (userAnswer == correctAnswer);

        Serial.printf("[Quiz] 正確答案：%d | 使用者答案：%d | 結果：%s\n",
                      correctAnswer, userAnswer, quizCorrect ? "CORRECT" : "INCORRECT");

        storageManager.saveLog("MemoryQuiz", quizCorrect ? 1 : 0,
                               quizCorrect ? "Memory quiz correct" : "Memory quiz incorrect");
        createCloudEvent("memory_quiz");

        transitionTo(VITAL_MEASUREMENT);
        longPressEvent = false;
    }
}

void handleVitalMeasurement() {

    unsigned long now = millis();

    // 1. 短按取消量測
    if (shortPressEvent) {
        shortPressEvent = false;
        resetVitalMeasurement();
        openMenuFromInterrupt();
        return;
    }

    // 2. 感測器異常
    if (!poxReady) {
        Serial.println("[Vital] MAX30100 未就緒");
        transitionTo(MEASUREMENT_FAILED);
        return;
    }

    // 3. 整體量測超時
    if (now - stateStartTime >= VITAL_TIMEOUT_MS) {
        Serial.println("[Vital] 量測超時");
        resetVitalMeasurement();
        transitionTo(MEASUREMENT_FAILED);
        return;
    }

    bool fingerPresent = pox.isFingerDetected();

    static unsigned long lastDebugTime = 0;

if (millis() - lastDebugTime >= 500) {

    lastDebugTime = millis();

    Serial.printf(
        "[DEBUG] IR:%u | RED:%u | Age:%lu ms | Finger:%s | Tracking:%d | Confirmed:%d\n",
        (unsigned int)pox.getRawIR(),
        (unsigned int)pox.getRawRed(),
        (unsigned long)(millis() - pox.getLastSampleTime()),
        fingerPresent ? "YES" : "NO",
        fingerTracking,
        fingerConfirmed
    );
}

    // =====================================================
    // 4. 等待及確認手指存在
    // =====================================================

    if (!fingerConfirmed) {

        if (fingerPresent) {

            if (!fingerTracking) {
                fingerTracking = true;
                fingerDetectedSince = now;
            }

            if (now - fingerDetectedSince >= FINGER_CONFIRM_MS) {

                fingerConfirmed = true;
                vitalStabilizeStart = now;
                lastVitalDrawTime = 0;

                beatDetectedFlag = false;
                lastBeatTime = 0;

                Serial.println("[Vital] 手指確認成功");
                Serial.println("[Vital] 開始訊號穩定期");
            }

        } else {

            fingerTracking = false;
            fingerDetectedSince = 0;
        }

        if (now - lastVitalDrawTime >= VITAL_DRAW_INTERVAL) {

            lastVitalDrawTime = now;

            if (fingerTracking) {
                showMessage("检测到手指",
                            "请保持静止",
                            "正在确认...");
            } else {
                showMessage("等待手指放置",
                            "请轻贴红光处",
                            "短按可取消");
            }
        }

        return;
    }

    // =====================================================
    // 5. 監測手指是否離開
    // =====================================================

    if (!fingerPresent) {

        if (!fingerLossTracking) {
            fingerLossTracking = true;
            fingerLostSince = now;
        }

        if (now - fingerLostSince >= FINGER_LOST_MS) {

            Serial.println("[Vital] 手指離開，重新等待");

            resetVitalMeasurement();

            showMessage("手指已离开",
                        "请重新放置",
                        "等待重新量测");
        }

        return;
    }

    // 短暫失去訊號後恢復，重新開始穩定期
    if (fingerLossTracking) {

        vitalStabilizeStart = now;
        lastVitalSampleTime = 0;

        validVitalCount = 0;
        vitalHrSum = 0.0f;
        vitalSpo2Sum = 0.0f;

        currentMeasuringHr = 0.0f;
        currentMeasuringSpo2 = 0.0f;

        beatDetectedFlag = false;
        lastBeatTime = 0;
    }

    fingerLossTracking = false;
    fingerLostSince = 0;

    // =====================================================
    // 6. 訊號穩定期
    // =====================================================

    if (now - vitalStabilizeStart < VITAL_STABILIZE_MS) {

        beatDetectedFlag = false;

        if (now - lastVitalDrawTime >= VITAL_DRAW_INTERVAL) {

            lastVitalDrawTime = now;

            unsigned long remaining =
                VITAL_STABILIZE_MS -
                (now - vitalStabilizeStart);

            int remainSec = (remaining + 999) / 1000;

            char line2[32];

            snprintf(line2, sizeof(line2),
                     "请保持静止 %d 秒", remainSec);

            showMessage("正在稳定信号",
                        line2,
                        "请勿移动手指");
        }

        return;
    }

    // =====================================================
    // 7. 每秒檢查有效讀數
    // =====================================================

    if (now - lastVitalSampleTime >= VITAL_SAMPLE_INTERVAL) {

        lastVitalSampleTime = now;

        float tempHr = 0.0f;
        float tempSpo2 = 0.0f;

        // 必須有新的心跳偵測事件
        bool freshBeat = beatDetectedFlag &&
                         (now - lastBeatTime <= 2000);

        beatDetectedFlag = false;

        bool isValid = freshBeat && readMax30100Vitals(tempHr, tempSpo2);
                       
        Serial.printf(
        "[VITAL TEST] RawHR:%.2f | RawSpO2:%u | FreshBeat:%d | Valid:%d | Count:%d\n",
        pox.getHeartRate(),
        (unsigned int)pox.getSpO2(),
        freshBeat,
        isValid,
        validVitalCount
);               

        if (isValid) {

            currentMeasuringHr = tempHr;
            currentMeasuringSpo2 = tempSpo2;

            vitalHrSum += tempHr;
            vitalSpo2Sum += tempSpo2;

            validVitalCount++;

            Serial.printf(
                "[Vital] IR:%u HR:%.1f SpO2:%.1f Count:%d/4\n",
                (unsigned int)pox.getRawIR(),
                tempHr,
                tempSpo2,
                validVitalCount
            );

       } else if (!freshBeat &&
           lastBeatTime != 0 &&
           now - lastBeatTime <= 2000 &&
           now - pox.getLastSampleTime() <= 500) {

    // 暫時沒有新的心跳事件，保留已累積的有效讀數
    Serial.printf(
        "[Vital] 等待下一次心跳 Count:%d/4\n",
        validVitalCount
    );

} else {

    // 訊號異常或採樣中斷，重新累積
    validVitalCount = 0;
    vitalHrSum = 0.0f;
    vitalSpo2Sum = 0.0f;

    currentMeasuringHr = 0.0f;
    currentMeasuringSpo2 = 0.0f;

    Serial.printf(
        "[Vital] 等待有效信號 IR:%u\n",
        (unsigned int)pox.getRawIR()
    );
}
    }

    // =====================================================
    // 8. OLED 量測儀表板
    // =====================================================

    if (displayReady &&
        now - lastVitalDrawTime >= VITAL_DRAW_INTERVAL) {

        lastVitalDrawTime = now;

        display.clearDisplay();

        u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
        u8g2.setForegroundColor(WHITE);

        u8g2.setCursor(2, 11);
        u8g2.print("正在量测心率血氧");

        display.drawFastHLine(0, 13, 128, WHITE);

        // 心率顯示
        u8g2.setCursor(4, 30);
        u8g2.print("心率: ");

        u8g2.setFont(u8g2_font_helvB14_tr);

        if (currentMeasuringHr > 0) {

            u8g2.printf("%.0f", currentMeasuringHr);

            u8g2.setFont(u8g2_font_6x10_tr);
            u8g2.print(" bpm");

        } else {

            u8g2.print("--");
        }

        // 血氧顯示
        u8g2.setFont(u8g2_font_wqy12_t_gb2312a);

        u8g2.setCursor(4, 47);
        u8g2.print("血氧: ");

        u8g2.setFont(u8g2_font_helvB14_tr);

        if (currentMeasuringSpo2 > 0) {

            u8g2.printf("%.0f%%", currentMeasuringSpo2);

        } else {

            u8g2.print("--%");
        }

        // 心跳圖示
        if (lastBeatTime != 0 &&
            now - lastBeatTime < 250) {

            drawHeart(112, 32);

        } else {

            drawCircle(112, 32);
        }

        // 底部量測進度條
        display.drawFastHLine(0, 52, 128, WHITE);

        int barWidth = (validVitalCount * 128) / 4;

        if (barWidth > 128) {
            barWidth = 128;
        }

        display.fillRect(0, 55, barWidth, 7, WHITE);

        display.display();
    }

    // =====================================================
    // 9. 累積四次有效讀數後完成
    // =====================================================

     if (validVitalCount >= 4) {

        latestHeartRate = vitalHrSum / validVitalCount;
        latestSpO2 = vitalSpo2Sum / validVitalCount;

        Serial.printf(
            "[Vital] 量測完成 HR:%.1f bpm | SpO2:%.1f %%\n",
            latestHeartRate,
            latestSpO2
        );

        storageManager.saveLog(
            "VitalMeasurement",
            latestHeartRate,
            "Heart rate measured"
        );

        storageManager.saveLog(
            "SpO2",
            latestSpO2,
            "Blood oxygen measured"
        );

        transitionTo(COMPLETED);

        if (quizTriggeredThisSession) {

            createCloudEvent("safety_check_completed");

        } else if (presenceTriggeredThisSession) {

            createCloudEvent("presence_vital_measured");

        } else {

            createCloudEvent("manual_vital_measured");
        }

        return;
    }
}

void handleResultState() {
    if (shortPressEvent) {
        shortPressEvent = false;
        openMenuFromInterrupt();
        return;
    }

    if (millis() - stateStartTime < RESULT_DISPLAY_TIME) return;

    if (currentSafetyState == COMPLETED) {
        storageManager.saveLog("SafetyCheckCompleted", quizCorrect ? 1 : 0, "Check completed");
    } else if (currentSafetyState == MEASUREMENT_FAILED) {
        storageManager.saveLog("MeasurementFailed", 0, "MAX30100 measurement failed");
        createCloudEvent("measurement_failed");
    } else if (currentSafetyState == NO_RESPONSE) {
        storageManager.saveLog("NoResponse", 0, "User did not complete safety check");
        createCloudEvent("no_response");
    }

    if (presenceTriggeredThisSession) {
        lastPresenceEndTime = millis();
        presenceCooldownActive = true;
        presenceTriggeredThisSession = false;
    }
    quizTriggeredThisSession = false;
    lastButtonActionTime = millis(); // 結束後給 10 秒靜置保護期

    transitionTo(STANDBY);
}

void updateSafetyFSM() {
    switch (currentSafetyState) {
        case STANDBY:

    // =============================================================
    // 1. 優先處理實體按鍵
    // =============================================================
    handleStandbyButton();

    // 如果長按已經啟動測驗等功能，
    // 就不再執行後面的首頁待機判斷
    if (currentSafetyState != STANDBY) {
        break;
    }


    // =============================================================
    // 2. 超音波冷卻管理
    // =============================================================
    if (
        presenceCooldownActive &&
        (millis() - lastPresenceEndTime >= PRESENCE_COOLDOWN_MS)
    ) {

        presenceCooldownActive = false;

        Serial.println("[FSM] 超音波靠近冷卻結束，恢復自動偵測");
    }


    // =============================================================
    // 3. 選單閒置逾時
    // =============================================================
    if (
        currentStandbyPage != PAGE_HOME &&
        (millis() - lastMenuActivityTime >= MENU_AUTO_RETURN_MS)
    ) {

        currentStandbyPage = PAGE_HOME;
        lastDisplayUpdateTime = 0;

        Serial.println("[Menu] 閒置逾時，自動返回首頁");
    }


    // =============================================================
    // 4. 首頁超音波距離更新
    // =============================================================
    if (
        currentStandbyPage == PAGE_HOME &&
        (millis() - lastStandbyDistTime >= 500)
    ) {

        lastStandbyDistTime = millis();

        latestDistanceCm = readUltrasoundCm();
    }


    // =============================================================
    // 5. 首頁靠近自動觸發
    // =============================================================
    if (
        currentStandbyPage == PAGE_HOME &&
        !presenceCooldownActive &&
        (
            lastButtonActionTime == 0 ||
            (millis() - lastButtonActionTime >= BUTTON_PRESENCE_GRACE_MS)
        ) &&
        latestDistanceCm > 0 &&
        latestDistanceCm <= PRESENCE_THRESHOLD_CM
    ) {

        Serial.printf(
            "[FSM] STANDBY -> DETECTING_PRESENCE (Dist: %ld cm)\n",
            latestDistanceCm
        );

        transitionTo(DETECTING_PRESENCE);
    }

    break;

        case DETECTING_PRESENCE:
            handleDetectingPresence();
            break;
        case ALERTING:
            handleAlerting();
            break;
        case PATTERN_DISPLAY:
            handlePatternDisplay();
            break;
        case WAITING_INPUT:
            handleWaitingInput();
            break;
        case VITAL_MEASUREMENT:
            handleVitalMeasurement();
            break;
        case COMPLETED:
        case MEASUREMENT_FAILED:
        case NO_RESPONSE:
            handleResultState();
            break;
    }
}

// ============================================================================
// 24 & 25. BUZZER & U8G2 中文適老化多畫面顯示 (gb2312a)
// ============================================================================
void updateBuzzer() {
    if (currentSafetyState == ALERTING) return;

    if (temperatureAlert) {
        bool beepOn = (millis() % 2000) < 300;
        setBuzzer(beepOn);
        return;
    }

    setBuzzer(false);
}

void drawHomeScreen() {
    bool wifiConnected = (WiFi.status() == WL_CONNECTED);
    String currentTime = getFormattedTime();

    display.clearDisplay();
    u8g2.setForegroundColor(WHITE);

    // 1. 頂部狀態列 (Y 軸 0 ~ 13)
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(0, 10);
    u8g2.print("智慧照护"); // 4個字剛好，不超出邊界

    u8g2.setCursor(58, 10);
    u8g2.printf("%s Q:%d", wifiConnected ? "在线" : "离线", cachedPendingCount);
    display.drawFastHLine(0, 13, 128, WHITE);

    // 2. 中段左側：當前時間 (Y 軸 16 ~ 48)
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(2, 24);
    u8g2.print("当前时间");

    u8g2.setFont(u8g2_font_helvB18_tr);
    u8g2.setCursor(2, 47);
    u8g2.print(currentTime);

    // 3. 中段右側：室溫與濕度 (Y 軸 16 ~ 48)
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(70, 24);
    if (!isnan(latestTempC)) u8g2.printf("室温:%.1fC", latestTempC);
    else u8g2.print("室温:--.-C");

    u8g2.setCursor(70, 42);
    if (!isnan(latestHumidity)) u8g2.printf("湿度:%.0f%%", latestHumidity);
    else u8g2.print("湿度:--%");

    // 4. 底部提示列 (Y 軸 52 ~ 64)
    display.drawFastHLine(0, 51, 128, WHITE);
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);

    if (temperatureAlert) {
        display.fillRect(0, 52, 128, 12, WHITE);
        u8g2.setForegroundColor(BLACK);
        u8g2.setCursor(18, 62);
        u8g2.print("! 室内高温警报 !");
        u8g2.setForegroundColor(WHITE);
    } else if (presenceCooldownActive) {
        u8g2.setCursor(2, 62);
        u8g2.print("冷却中   短按选单");
    } else {
        u8g2.setCursor(2, 62);
        u8g2.print("短按选单 长按测验"); // 縮短文字避免被右側切斷
    }

    display.display();
}

void drawMenuScreen() {
    display.clearDisplay();
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);

    // 頂部標題與頁碼
    u8g2.setFontMode(1); // 1 = 透明背景
    u8g2.setForegroundColor(WHITE);
    u8g2.setCursor(0, 11);
    u8g2.print("功能选单");

    u8g2.setCursor(104, 11);
    u8g2.printf("%d/%d", menuCursor + 1, MENU_ITEM_COUNT);
    display.drawFastHLine(0, 13, 128, WHITE);

    // 滾動顯示 3 個項目
    int startIdx = 0;
    if (menuCursor >= 3) startIdx = menuCursor - 2;

    for (int row = 0; row < 3; row++) {
        int idx = startIdx + row;
        int boxY = 15 + row * 12;
        int textY = boxY + 10;

        if (idx == menuCursor) {
            // 繪製白色實心底條 (反白光條)
            display.fillRect(0, boxY, 128, 12, WHITE);

            // 在白色光條上印出「黑色文字」
            u8g2.setFontMode(1); // 必須保持透明模式
            u8g2.setForegroundColor(BLACK);
            u8g2.setCursor(4, textY);
            u8g2.print(">");
            u8g2.setCursor(14, textY);
            u8g2.print(MENU_ITEMS[idx]);
        } else {
            // 未選中項目：印出「白色文字」
            u8g2.setFontMode(1);
            u8g2.setForegroundColor(WHITE);
            u8g2.setCursor(14, textY);
            u8g2.print(MENU_ITEMS[idx]);
        }
    }

    // 底部提示列
    display.drawFastHLine(0, 51, 128, WHITE);
    u8g2.setFontMode(1);
    u8g2.setForegroundColor(WHITE);
    u8g2.setCursor(10, 62);
    u8g2.print("短按切换 长按确认");

    display.display();
}
// =============================================================
// 首頁短按優先處理
// =============================================================
void handleHomeShortPressPriority() {

    if (!shortPressEvent) return;

    Serial.printf(
        "[HOME_PRIORITY] Safety=%d | Page=%d\n",
        currentSafetyState,
        currentStandbyPage
    );

    // 只有首頁短按才由這裡攔截
    if (currentStandbyPage != PAGE_HOME) return;

    // 僅允許待機或靠近偵測狀態
    if (
        currentSafetyState != STANDBY &&
        currentSafetyState != DETECTING_PRESENCE
    ) {
        return;
    }

    // 消耗短按事件，避免其他函式重複處理
    shortPressEvent = false;

    lastButtonActionTime = millis();
    lastMenuActivityTime = millis();

    Serial.println("[HOME_PRIORITY] 首頁短按成功！");
    Serial.println("[Menu] 強制進入功能選單");

    // 切換至選單
    openMenuFromInterrupt();

    // 直接更新 OLED
    if (displayReady) {
        drawMenuScreen();
    }

    lastDisplayUpdateTime = millis();

    Serial.println("[HOME_PRIORITY] 選單畫面已更新");
}
void drawEnvScreen() {
    display.clearDisplay();
    u8g2.setForegroundColor(WHITE);

    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(0, 11);
    u8g2.print("室内环境");
    display.drawFastHLine(0, 14, 128, WHITE);

    u8g2.setFont(u8g2_font_helvB14_tr);
    u8g2.setCursor(0, 33);
    if (!isnan(latestTempC)) u8g2.printf("%.1fC", latestTempC);
    else u8g2.print("--.-C");

    u8g2.setCursor(72, 33);
    if (!isnan(latestHumidity)) u8g2.printf("%.0f%%", latestHumidity);
    else u8g2.print("--%");

    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);
    u8g2.setCursor(0, 47);
    if (latestDistanceCm > 0) u8g2.printf("亮度:%d 距离:%ldcm", latestLightRaw, latestDistanceCm);
    else u8g2.printf("亮度:%d 距离:--", latestLightRaw);

    display.drawFastHLine(0, 51, 128, WHITE);
    u8g2.setCursor(6, 62);
    u8g2.print("短按选单 长按回主页");

    display.display();
}

void drawNetScreen() {
    bool wifiConnected = (WiFi.status() == WL_CONNECTED);

    display.clearDisplay();
    u8g2.setForegroundColor(WHITE);
    u8g2.setFont(u8g2_font_wqy12_t_gb2312a);

    u8g2.setCursor(0, 11);
    u8g2.print("网络与队列");
    display.drawFastHLine(0, 14, 128, WHITE);

    u8g2.setCursor(0, 27);
    u8g2.printf("网络: %s", wifiConnected ? "已连接" : "离线中");

    u8g2.setCursor(0, 39);
    u8g2.printf("待传: %d / 15 笔", cachedPendingCount);

    u8g2.setCursor(0, 49);
    if (wifiConnected) u8g2.print("IP: " + WiFi.localIP().toString());
    else u8g2.printf("运行: %lu 秒", millis() / 1000);

    display.drawFastHLine(0, 51, 128, WHITE);
    u8g2.setCursor(10, 62);
    u8g2.print("短按选单 长按上传");

    display.display();
}
// 立即更新目前的待機畫面，不等待 300ms 更新週期
void drawStandbyPageNow() {
    if (!displayReady) return;
    if (currentSafetyState != STANDBY) return;

    switch (currentStandbyPage) {
        case PAGE_HOME:
            drawHomeScreen();
            break;

        case PAGE_MENU:
            drawMenuScreen();
            break;

        case PAGE_ENV:
            drawEnvScreen();
            break;

        case PAGE_NET:
            drawNetScreen();
            break;
    }

    lastDisplayUpdateTime = millis();
}
void updateStatusDisplay() {
    if (!displayReady) return;
    if (millis() - lastDisplayUpdateTime < DISPLAY_UPDATE_INTERVAL) return;
    lastDisplayUpdateTime = millis();

    if (currentSafetyState != STANDBY) return;

    if (millis() - lastQueueDisplayRefresh >= QUEUE_DISPLAY_REFRESH_INTERVAL) {
        lastQueueDisplayRefresh = millis();
        cachedPendingCount = storageManager.getPendingCount();
    }

    switch (currentStandbyPage) {
        case PAGE_HOME: drawHomeScreen(); break;
        case PAGE_MENU: drawMenuScreen(); break;
        case PAGE_ENV:  drawEnvScreen();  break;
        case PAGE_NET:  drawNetScreen();  break;
    }
}

// ============================================================================
// 26. SETUP
// ============================================================================
void setup() {
    Serial.begin(115200);

    delay(1000);
    Serial.println("[VERSION] MAX30100 DEBUG V2");

    delay(1000);

    Serial.println();
    Serial.println("====================================");
    Serial.println("      HeartCare IoT System");
    Serial.println("====================================");

    pinMode(BUTTON_PIN, INPUT_PULLDOWN);
    pinMode(BEEP_PIN, OUTPUT);
    pinMode(HCSR04_TRIG_PIN, OUTPUT);
    pinMode(HCSR04_ECHO_PIN, INPUT);
    pinMode(PHOTO_SENSITIVE_PIN, INPUT);
    setBuzzer(false);

    randomSeed(analogRead(PHOTO_SENSITIVE_PIN) + micros());
    littleFSReady = storageManager.begin();
    cachedPendingCount = storageManager.getPendingCount();

    Serial.println("[Init] OLED I2C (Wire1: SDA=21, SCL=22)");
    Wire1.begin(OLED_SDA_PIN, OLED_SCL_PIN, 100000);

    uint8_t oledAddr = 0;
    Wire1.beginTransmission(0x3C);
    if (Wire1.endTransmission() == 0) oledAddr = 0x3C;
    else {
        Wire1.beginTransmission(0x3D);
        if (Wire1.endTransmission() == 0) oledAddr = 0x3D;
    }

    if (oledAddr == 0) {
        displayReady = false;
        Serial.println("[OLED] 掃描不到 0x3C/0x3D！請檢查 GPIO21(SDA)、GPIO22(SCL)、電源");
    } else {
        Serial.printf("[OLED] 偵測到裝置位址: 0x%02X\n", oledAddr);
        if (display.begin(SSD1306_SWITCHCAPVCC, oledAddr, true, false)) {
            u8g2.begin(display);
            u8g2.setFontMode(1);
            u8g2.setFontDirection(0);
            u8g2.setForegroundColor(WHITE);
            displayReady = true;
            showMessage("健康照护系统", "系统启动中...");
            Serial.println("[OLED] 初始化成功 (U8g2 中文模式)");
        }
    }

    Serial.println("[Init] MAX30100 I2C (Wire: SDA=19, SCL=18)");
    Wire.begin(MAX30100_SDA_PIN, MAX30100_SCL_PIN, 100000);
    Wire.beginTransmission(0x57);
    if (Wire.endTransmission() != 0) {
        Serial.println("[MAX30100] 掃描不到 0x57！請檢查 GPIO19(黃SDA)、GPIO18(白SCL)、5V(紅)、GND(黑)");
    } else {
        Serial.println("[MAX30100] 偵測到裝置位址: 0x57");
    }

    poxReady = pox.begin();
    if (poxReady) {
        // 正確的常數名稱為 MAX30100_LED_CURR_50MA (沒有中間的小數點底線)
        pox.setIRLedCurrent(MAX30100_LED_CURR_11MA);
        pox.setOnBeatDetectedCallback(onBeatDetected);
        Serial.println("[MAX30100] 初始化成功 (已將 LED 電流調至 11mA)");
    } else {
        Serial.println("[MAX30100] 初始化失敗");
    }

    dht.begin();
    Serial.println("[DHT22] 初始化完成");

    MedicationSetting medSetting = storageManager.loadMedicationSetting();
    Serial.println("[NVS] 用藥設定載入完成");
    if (medSetting.isEnabled) {
        Serial.printf("[Medication] %s @ %s\n", medSetting.name, medSetting.time);
    }

    connectWiFi();

    // 啟動台灣時間 NTP 同步
    initNtpTime();

    currentSystemState = STATE_IDLE;
    currentSafetyState = STANDBY;
    currentStandbyPage = PAGE_HOME;
    lastPeriodicReportTime = millis();
    lastButtonActionTime = millis(); // 開機先給 10 秒靜置保護期

    Serial.println("====================================");
    Serial.println("HeartCare Initialization Complete");
    Serial.println("Button GPIO27: Short=Menu/Move, Long=Select/Quiz");
    Serial.printf("Proximity Auto-Check: <= %ld cm for %lu ms\n", PRESENCE_THRESHOLD_CM, PRESENCE_CONFIRM_MS);
    Serial.printf("Periodic Cloud Report: every %lu ms\n", PERIODIC_REPORT_INTERVAL);
    Serial.println("====================================");
}

// ============================================================================
// 27. MAIN LOOP
// ============================================================================
   
   void recoverMAX30100() {

    static unsigned long lastRecoveryTime = 0;

    unsigned long now = millis();

    // 距離上次採樣的時間
    unsigned long sampleAge =
        now - pox.getLastSampleTime();

    // 採樣正常，不需要恢復
    if (poxReady && sampleAge < 2000) {
        return;
    }

    // 每次恢復至少間隔 5 秒
    if (now - lastRecoveryTime < 5000) {
        return;
    }

    lastRecoveryTime = now;

    Serial.println("[MAX30100] 採樣異常，嘗試重新初始化");

    poxReady = pox.begin();

    if (poxReady) {

        pox.setIRLedCurrent(MAX30100_LED_CURR_11MA);

        pox.setOnBeatDetectedCallback(onBeatDetected);

        resetVitalMeasurement();

        Serial.println("[MAX30100] 重新初始化成功，等待新採樣");

    } else {

        Serial.println("[MAX30100] 重新初始化失敗");
    }
}

   void loop() {

    // 優先處理 MAX30100
    if (poxReady) {
        pox.update();
    }

    recoverMAX30100();

    // MAX30100 採樣除錯
    static unsigned long lastPoxDebug = 0;

    if (millis() - lastPoxDebug >= 1000) {

        lastPoxDebug = millis();

        Serial.printf(
            "[POX] Ready:%d | IR:%u | RED:%u | Age:%lu ms | State:%d\n",
            poxReady,
            (unsigned int)pox.getRawIR(),
            (unsigned int)pox.getRawRed(),
            (unsigned long)(millis() - pox.getLastSampleTime()),
            (int)currentSafetyState
        );
    }

    // 1. 優先讀取按鍵
    updateButton();

    // 2. 首頁短按最高優先權
    handleHomeShortPressPriority();

    // 3. 更新感測器
    updateSensors();

    // 4. 更新安全狀態機
    updateSafetyFSM();

    // 5. 更新蜂鳴器
    updateBuzzer();

    // 6. 更新 OLED
    updateStatusDisplay();

    // 再次處理 MAX30100
    if (poxReady) {
        pox.update();
    }

    // 7. 非生理量測期間才執行網路管理
    if (currentSafetyState != VITAL_MEASUREMENT) {

           updateWiFi();

        // 8. 定時雲端上報
        updatePeriodicReport();

        // 9. 離線事件補傳
        if (millis() - lastQueueCheckTime
            >= QUEUE_CHECK_INTERVAL) {

            lastQueueCheckTime = millis();

            processPendingQueue();
        }
    }

    delay(1);
}
