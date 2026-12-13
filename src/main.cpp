#include <Arduino.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <SPI.h>
#include <MFRC522.h>
#include <stdarg.h>

#define GAS_PIN        35
#define BUZZER_PIN     26
#define BUTTON_PIN     27
#define LDR_PIN        34
#define NIGHT_LED_PIN  32
#define POT_PIN        36
#define FAN_PIN        13
#define RFID_SS_PIN     5
#define RFID_RST_PIN    4

// MQ sensors need minutes of warm-up in real use; 10 s is for the demo
#define WARMUP_MS         10000
#define MARGIN            80
#define GAS_ABSOLUTE_MAX  2500      // always a leak above this, even during warm-up - calibrate for your sensor
#define SNOOZE_MS      60000
#define DARK_ON        1000
#define DARK_OFF       1300
#define FAN_MIN_DUTY   90

const char *ALLOWED_UIDS[] = { "AA BB CC DD", "11 22 33 44" };

#define BUZ_OFF        0
#define BUZ_ALARM      1
#define BUZ_WELCOME    2
#define BUZ_DENIED     3
#define BUZ_BYE        4
#define BUZ_NONE       255

#define BIT_SILENCE    (1 << 0)
#define BIT_SNOOZE_END (1 << 1)

#define EV_LOGGED_IN   (1 << 0)

enum GasState { GAS_WARMUP, GAS_SAFE, GAS_LEAK, GAS_MUTED };

struct RoomStatus {
  int      gasValue;
  GasState gasState;
  bool     lightOn;
  int      fanPercent;
  char     message[17];
  uint32_t messageUntil;
};
RoomStatus room = {0, GAS_WARMUP, false, 0, "", 0};

QueueHandle_t      gasQueue;
QueueHandle_t      buzzerQueue;
SemaphoreHandle_t  stateMutex;
SemaphoreHandle_t  logMutex;
SemaphoreHandle_t  buttonSem;
TimerHandle_t      snoozeTimer;
EventGroupHandle_t systemEvents;
TaskHandle_t       buzzerHandle, alarmHandle;

LiquidCrystal_I2C lcd27(0x27, 16, 2);
LiquidCrystal_I2C lcd3F(0x3F, 16, 2);
LiquidCrystal_I2C *lcdPtr = &lcd27;
#define lcd (*lcdPtr)

MFRC522 rfid(RFID_SS_PIN, RFID_RST_PIN);

// one mutex for Serial so log lines from different tasks never mix
void logPrintf(const char *fmt, ...) {
  char buf[128];
  va_list args;
  va_start(args, fmt);
  vsnprintf(buf, sizeof(buf), fmt, args);
  va_end(args);
  xSemaphoreTake(logMutex, portMAX_DELAY);
  Serial.print(buf);
  xSemaphoreGive(logMutex);
}

// alarm on/off wait for room so they are never lost; beeps are dropped if the queue is full
void buzzerSend(uint8_t cmd) {
  TickType_t wait = (cmd == BUZ_ALARM || cmd == BUZ_OFF) ? portMAX_DELAY : 0;
  xQueueSend(buzzerQueue, &cmd, wait);
}

void IRAM_ATTR buttonISR() {
  BaseType_t woken = pdFALSE;
  xSemaphoreGiveFromISR(buttonSem, &woken);
  if (woken == pdTRUE) portYIELD_FROM_ISR();
}

void snoozeCallback(TimerHandle_t t) {
  xTaskNotify(alarmHandle, BIT_SNOOZE_END, eSetBits);
}

// Task 1 - gasTask
void gasTask(void *pv) {
  TickType_t last = xTaskGetTickCount();
  for (;;) {
    int sum = 0;
    for (int i = 0; i < 10; i++) sum += analogRead(GAS_PIN);
    int value = sum / 10;
    xQueueSend(gasQueue, &value, 0);
    vTaskDelayUntil(&last, pdMS_TO_TICKS(500));
  }
}

// Task 2 - alarmTask
void alarmTask(void *pv) {
  int value;
  long sum = 0; int count = 0;
  int baseline = -1;
  GasState state = GAS_WARMUP;

  for (;;) {
    if (xQueueReceive(gasQueue, &value, portMAX_DELAY) != pdPASS) continue;

    bool warming = millis() < WARMUP_MS;
    bool overMax = value > GAS_ABSOLUTE_MAX;
    if (warming && !overMax) { sum += value; count++; }
    if (!warming && baseline < 0) {
      baseline = count ? sum / count : value;
      if (state == GAS_WARMUP) state = GAS_SAFE;
      logPrintf("[GAS] clean-air baseline = %d, alarm above %d (or above %d)\n", baseline, baseline + MARGIN, GAS_ABSOLUTE_MAX);
      if (baseline > GAS_ABSOLUTE_MAX / 2)
        logPrintf("[GAS] WARNING: baseline is very high - was there gas at power-on?\n");
    }
    bool gas = overMax || (!warming && value > baseline + MARGIN);

    uint32_t bits = 0;
    xTaskNotifyWait(0, 0xFFFFFFFF, &bits, 0);

    switch (state) {
      case GAS_WARMUP:
        if (gas) {
          state = GAS_LEAK;
          buzzerSend(BUZ_ALARM);
          logPrintf("[GAS] >>> GAS LEAK during warm-up! alarm ON (press button to mute)\n");
        }
        break;

      case GAS_SAFE:
        if (gas) {
          state = GAS_LEAK;
          buzzerSend(BUZ_ALARM);
          logPrintf("[GAS] >>> GAS LEAK! alarm ON (press button to mute)\n");
        }
        break;

      case GAS_LEAK:
        if (bits & BIT_SILENCE) {
          state = GAS_MUTED;
          buzzerSend(BUZ_OFF);
          xTimerStart(snoozeTimer, 0);
          logPrintf("[GAS] alarm muted by button\n");
        }
        break;

      case GAS_MUTED:
        if (!gas) {
          state = warming ? GAS_WARMUP : GAS_SAFE;
          xTimerStop(snoozeTimer, 0);
          logPrintf("[GAS] gas cleared, system re-armed\n");
        } else if (bits & BIT_SNOOZE_END) {   // still gas after 60 s -> ring again
          state = GAS_LEAK;
          buzzerSend(BUZ_ALARM);
          logPrintf("[GAS] still gas after 60 s -> alarm ON again\n");
        }
        break;
    }

    xSemaphoreTake(stateMutex, portMAX_DELAY);
    room.gasValue = value;
    room.gasState = state;
    xSemaphoreGive(stateMutex);

    static int printCount = 0;
    if (++printCount >= 4) {
      printCount = 0;
      logPrintf("[GAS] value=%d base=%d %s\n", value, baseline, gas ? "GAS!" : "ok");
    }
  }
}

// Task 3 - buzzerTask
bool    buzAlarm = false;        // only buzzerTask uses these two
uint8_t nextBeep = BUZ_NONE;

// returns true if the alarm is on after this command
bool buzzerApply(uint8_t cmd) {
  if (cmd == BUZ_ALARM)     { buzAlarm = true; nextBeep = BUZ_NONE; }
  else if (cmd == BUZ_OFF)  buzAlarm = false;
  else if (!buzAlarm)       nextBeep = cmd;
  return buzAlarm;
}

// waits ms but keeps reading commands; returns false as soon as the alarm starts
bool beepWait(int ms) {
  TickType_t end = xTaskGetTickCount() + pdMS_TO_TICKS(ms);
  for (;;) {
    TickType_t now = xTaskGetTickCount();
    if ((int32_t)(end - now) <= 0) return true;
    uint8_t cmd;
    if (xQueueReceive(buzzerQueue, &cmd, end - now) == pdTRUE && buzzerApply(cmd)) return false;
  }
}

bool beep(int ms) {
  digitalWrite(BUZZER_PIN, HIGH);
  bool ok = beepWait(ms);
  digitalWrite(BUZZER_PIN, LOW);
  return ok;
}

void buzzerTask(void *pv) {
  uint8_t cmd;
  for (;;) {
    digitalWrite(BUZZER_PIN, buzAlarm);
    if (nextBeep == BUZ_NONE && xQueueReceive(buzzerQueue, &cmd, portMAX_DELAY) == pdTRUE) buzzerApply(cmd);
    while (xQueueReceive(buzzerQueue, &cmd, 0) == pdTRUE) buzzerApply(cmd);
    digitalWrite(BUZZER_PIN, buzAlarm);
    if (!buzAlarm && nextBeep != BUZ_NONE) {
      cmd = nextBeep;
      nextBeep = BUZ_NONE;
      if (cmd == BUZ_WELCOME) { if (beep(110) && beepWait(70) && beep(110) && beepWait(70)) beep(300); }
      if (cmd == BUZ_BYE)     { beep(400); }
      if (cmd == BUZ_DENIED)  { if (beep(300) && beepWait(120)) beep(300); }
    }
  }
}

// Task 4 - buttonTask
void buttonTask(void *pv) {
  for (;;) {
    xSemaphoreTake(buttonSem, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(30));
    if (digitalRead(BUTTON_PIN) == LOW) {
      buzzerSend(BUZ_OFF);
      xTaskNotify(alarmHandle, BIT_SILENCE, eSetBits);            // tell the alarm task
    }
    vTaskDelay(pdMS_TO_TICKS(300));
    xSemaphoreTake(buttonSem, 0);                                 // ignore bounces
  }
}

// Ali Ismaeel - Card Access - Part 2
void showMessage(const char *text) {
  xSemaphoreTake(stateMutex, portMAX_DELAY);
  strncpy(room.message, text, 16);
  room.message[16] = '\0';
  room.messageUntil = millis() + 2000;
  xSemaphoreGive(stateMutex);
}

bool readNewCard(String &uid) {
  if (!rfid.PICC_IsNewCardPresent()) return false;
  if (!rfid.PICC_ReadCardSerial())   return false;
  uid = "";
  for (byte i = 0; i < rfid.uid.size; i++) {
    char hex[4];
    snprintf(hex, sizeof(hex), "%s%02X", i ? " " : "", rfid.uid.uidByte[i]);
    uid += hex;
  }
  rfid.PICC_HaltA();
  rfid.PCD_StopCrypto1();
  return true;
}

bool cardAllowed(const String &uid) {
  for (const char *ok : ALLOWED_UIDS) if (uid == ok) return true;
  return false;
}

// Task 5 - rfidTask
void rfidTask(void *pv) {
  TickType_t last = xTaskGetTickCount();
  bool loggedIn = false;
  String currentUid;
  uint32_t lastTap = 0;
  bool readerOk = false;
  int checkCounter = 0;
  for (;;) {
    if (!readerOk || ++checkCounter >= 15) {
      checkCounter = 0;
      byte v = rfid.PCD_ReadRegister(MFRC522::VersionReg);
      bool ok = (v == 0x92 || v == 0x91 || v == 0x88 || v == 0x12 || v == 0xB2);
      static uint32_t lastMsg = 0;
      if (ok && !readerOk) {
        logPrintf("[CARD] reader CONNECTED (version 0x%02X) - tap a card\n", v);
      } else if (!ok && millis() - lastMsg > 2000) {
        logPrintf("[CARD] reader NOT connected (version 0x%02X) - check wires\n", v);
        lastMsg = millis();
      }
      if (!ok) { rfid.PCD_Init(); rfid.PCD_SetAntennaGain(MFRC522::RxGain_max); }
      readerOk = ok;
      if (!ok) { vTaskDelayUntil(&last, pdMS_TO_TICKS(200)); continue; }
    }

    String uid;
    if (readNewCard(uid) && millis() - lastTap > 1500) {
      lastTap = millis();
      if (!cardAllowed(uid)) {
        showMessage("Access denied!");
        buzzerSend(BUZ_DENIED);
        logPrintf("[CARD] %s NOT allowed\n", uid.c_str());
      } else if (!loggedIn) {
        loggedIn = true;
        currentUid = uid;
        xEventGroupSetBits(systemEvents, EV_LOGGED_IN);
        showMessage("Welcome!");
        buzzerSend(BUZ_WELCOME);
        logPrintf("[CARD] %s -> CHECKED IN\n", uid.c_str());
      } else if (uid == currentUid) {
        loggedIn = false;
        currentUid = "";
        xEventGroupClearBits(systemEvents, EV_LOGGED_IN);
        showMessage("Goodbye!");
        buzzerSend(BUZ_BYE);
        logPrintf("[CARD] %s -> CHECKED OUT\n", uid.c_str());
      } else {
        showMessage("Room occupied");
        buzzerSend(BUZ_DENIED);
        logPrintf("[CARD] %s refused - room occupied by %s\n", uid.c_str(), currentUid.c_str());
      }
    }

    static int statusCounter = 0;
    if (++statusCounter >= 15) {
      statusCounter = 0;
      if (loggedIn) logPrintf("[CARD] status: CHECKED IN (%s)\n", currentUid.c_str());
      else          logPrintf("[CARD] status: CHECKED OUT\n");
    }
    vTaskDelayUntil(&last, pdMS_TO_TICKS(200));
  }
}

// Task 6 - lightTask
void lightTask(void *pv) {
  TickType_t last = xTaskGetTickCount();
  bool dark = false;
  for (;;) {

    if (!(xEventGroupGetBits(systemEvents) & EV_LOGGED_IN)) {
      digitalWrite(NIGHT_LED_PIN, LOW);
      dark = false;
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      room.lightOn = false;
      xSemaphoreGive(stateMutex);
      xEventGroupWaitBits(systemEvents, EV_LOGGED_IN, pdFALSE, pdTRUE, portMAX_DELAY);
      last = xTaskGetTickCount();
    }

    int sum = 0;
    for (int i = 0; i < 10; i++) sum += analogRead(LDR_PIN);
    int light = sum / 10;

    if (!dark && light < DARK_ON)  dark = true;
    if (dark  && light > DARK_OFF) dark = false;
    digitalWrite(NIGHT_LED_PIN, dark);

    xSemaphoreTake(stateMutex, portMAX_DELAY);
    room.lightOn = dark;
    xSemaphoreGive(stateMutex);

    vTaskDelayUntil(&last, pdMS_TO_TICKS(500));
  }
}

// Task 7 - fanTask
void fanTask(void *pv) {
  TickType_t last = xTaskGetTickCount();
  int fanPercent = 0;
  for (;;) {
    if (!(xEventGroupGetBits(systemEvents) & EV_LOGGED_IN)) {
      ledcWrite(FAN_PIN, 0);
      fanPercent = 0;
      xSemaphoreTake(stateMutex, portMAX_DELAY);
      room.fanPercent = 0;
      xSemaphoreGive(stateMutex);
      xEventGroupWaitBits(systemEvents, EV_LOGGED_IN, pdFALSE, pdTRUE, portMAX_DELAY);
      last = xTaskGetTickCount();
    }

    int percent = map(analogRead(POT_PIN), 0, 4095, 0, 100);
    if (percent < 5) percent = 0;
    if (abs(percent - fanPercent) >= 3 || (percent == 0) != (fanPercent == 0)) {
      fanPercent = percent;
      int duty = (percent == 0) ? 0 : map(percent, 1, 100, FAN_MIN_DUTY, 255);
      ledcWrite(FAN_PIN, duty);
      logPrintf("[FAN] speed %d%%\n", percent);

      xSemaphoreTake(stateMutex, portMAX_DELAY);
      room.fanPercent = percent;
      xSemaphoreGive(stateMutex);
    }
    vTaskDelayUntil(&last, pdMS_TO_TICKS(100));
  }
}

// Task 8 - displayTask
void displayTask(void *pv) {
  char line1[17], line2[17];
  for (;;) {
    xSemaphoreTake(stateMutex, portMAX_DELAY);
    RoomStatus s = room;
    xSemaphoreGive(stateMutex);

    const char *gasText = "SAFE  ";
    if (s.gasState == GAS_WARMUP) gasText = "WAIT..";
    if (s.gasState == GAS_LEAK)   gasText = "LEAK!!";
    if (s.gasState == GAS_MUTED)  gasText = "MUTED ";
    snprintf(line1, sizeof(line1), "Gas: %s %4d", gasText, s.gasValue);

    char fanText[5];
    if (s.fanPercent == 0) strcpy(fanText, "OFF");
    else                   snprintf(fanText, sizeof(fanText), "%d", s.fanPercent);

    if (s.gasState == GAS_LEAK)          snprintf(line2, sizeof(line2), ">> PRESS BUTTON");
    else if (millis() < s.messageUntil)  snprintf(line2, sizeof(line2), "%s", s.message);
    else                                 snprintf(line2, sizeof(line2), "Lamp:%-3s Fan:%s",
                                                  s.lightOn ? "ON" : "OFF", fanText);

    lcd.setCursor(0, 0); lcd.printf("%-16s", line1);
    lcd.setCursor(0, 1); lcd.printf("%-16s", line2);

    vTaskDelay(pdMS_TO_TICKS(300));
  }
}


// Setup
void setup() {
  Serial.begin(115200);
  pinMode(GAS_PIN, INPUT);
  pinMode(BUZZER_PIN, OUTPUT);
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  pinMode(LDR_PIN, INPUT);
  pinMode(NIGHT_LED_PIN, OUTPUT);
  pinMode(POT_PIN, INPUT);
  ledcAttach(FAN_PIN, 1000, 8);
  ledcWrite(FAN_PIN, 0);
  digitalWrite(BUZZER_PIN, LOW);

  Wire.begin(21, 22);
  Wire.beginTransmission(0x3F);
  if (Wire.endTransmission() == 0) lcdPtr = &lcd3F;
  lcd.init();
  lcd.backlight();
  lcd.setCursor(0, 0); lcd.print("  Smart  Room   ");
  lcd.setCursor(0, 1); lcd.print("  Starting...   ");

  SPI.begin();
  rfid.PCD_Init();
  rfid.PCD_SetAntennaGain(MFRC522::RxGain_max);
  rfid.PCD_DumpVersionToSerial();

  // FreeRTOS objects
  gasQueue     = xQueueCreate(5, sizeof(int));
  buzzerQueue  = xQueueCreate(8, sizeof(uint8_t));
  stateMutex   = xSemaphoreCreateMutex();
  logMutex     = xSemaphoreCreateMutex();
  buttonSem    = xSemaphoreCreateBinary();
  systemEvents = xEventGroupCreate();
  snoozeTimer  = xTimerCreate("snooze", pdMS_TO_TICKS(SNOOZE_MS), pdFALSE, 0, snoozeCallback);

  // Part 1 - core 0
  xTaskCreatePinnedToCore(buzzerTask,  "buzzer",   2048, NULL, 5, &buzzerHandle, 0);
  xTaskCreatePinnedToCore(buttonTask,  "button",   2048, NULL, 4, NULL,          0);
  xTaskCreatePinnedToCore(alarmTask,   "alarm",    4096, NULL, 3, &alarmHandle,  0);
  xTaskCreatePinnedToCore(gasTask,     "gas",      4096, NULL, 3, NULL,          0);
  // Part 2 - core 0
  xTaskCreatePinnedToCore(rfidTask,    "rfid",     4096, NULL, 2, NULL,          0);
  // Part 3 - core 1
  xTaskCreatePinnedToCore(lightTask,   "light",    3072, NULL, 1, NULL,          1);
  xTaskCreatePinnedToCore(fanTask,     "fan",      3072, NULL, 1, NULL,          1);
  xTaskCreatePinnedToCore(displayTask, "display",  4096, NULL, 1, NULL,          1);

  attachInterrupt(digitalPinToInterrupt(BUTTON_PIN), buttonISR, FALLING);
}

void loop() { vTaskDelete(NULL); }