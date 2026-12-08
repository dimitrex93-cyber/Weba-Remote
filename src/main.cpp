#include <Arduino.h>
#include <string.h>
#include <esp_sleep.h>
#include <driver/gpio.h>
#include <WiFi.h>   // explizit: printMacAddress() nutzt WiFi.macAddress()

#include "config.h"
#include "types.h"
#include "espnow_bridge.h"
#include "display_manager.h"

RemoteState remoteState = {false, false, 0.0f, 0.0f, 0.0f, 0, 0, 0, "Boot"};
EspNowBridge espNow;
DisplayManager display;

static uint32_t nextDisplayDueMs = 0;
static uint32_t buttonDownSinceMs = 0;
static uint32_t lastUserActivityMs = 0;
static bool buttonWasDown = false;
// Entprellung (Review 08.12.2026)
static bool buttonRawDown = false;
static uint32_t buttonRawChangeMs = 0;
// Rate-Limit für den Hold-Poll + periodische Statusabfrage
static uint32_t lastStatusRequestMs = 0;
static uint32_t lastStatusPollMs = 0;

void handleButton();
void printMacAddress();
void setLastAction(const char* action);
void enterLightSleepIfIdle(uint32_t nowMs);
void requestStatusWithRetry();

void setup() {
  Serial.begin(SERIAL_BAUD);
  delay(400);

  pinMode(BUTTON_PIN, INPUT_PULLUP);

  if (!display.initialize()) {
    Serial.println("OLED init failed");
  }

  if (!espNow.initialize()) {
    Serial.println("ESP-NOW init failed");
  } else {
    Serial.println("ESP-NOW ready");
  }

  printMacAddress();

  setLastAction("Ready");
  requestStatusWithRetry();
  lastUserActivityMs = millis();
  lastStatusPollMs = millis();
}

void loop() {
  espNow.copyState(remoteState);
  uint32_t nowMs = millis();

  enterLightSleepIfIdle(nowMs);
  handleButton();

  // Periodische Statusabfrage (Review 04.08.2026): STATUS_POLL_INTERVAL_MS
  // war definiert, wurde aber nie benutzt – Temperatur/Batterie/Restzeit
  // veralteten und das Link-Icon starb nach 12 s.
  if ((uint32_t)(nowMs - lastStatusPollMs) >= STATUS_POLL_INTERVAL_MS) {
    espNow.sendCommand(ESPNOW_CMD_REQUEST_STATUS);
    lastStatusPollMs = nowMs;
  }

  if ((int32_t)(nowMs - nextDisplayDueMs) >= 0) {
    bool linkAlive = remoteState.statusValid &&
                     ((uint32_t)(nowMs - remoteState.lastStatusMs) <= LINK_OK_TIMEOUT_MS);
    display.render(remoteState, linkAlive);
    nextDisplayDueMs = nowMs + 160;
  }
}

void handleButton() {
  uint32_t nowMs = millis();
  bool rawDown = (digitalRead(BUTTON_PIN) == LOW);

  // Entprellung (Review 08.12.2026): Ohne Filter konnte ein Preller beim
  // Loslassen als "Kurzdruck" gewertet werden und die Heizung umschalten.
  // Erst wenn der Pegel BUTTON_DEBOUNCE_MS stabil ist, wird er übernommen.
  if (rawDown != buttonRawDown) {
    buttonRawDown = rawDown;
    buttonRawChangeMs = nowMs;
    return;
  }
  if ((uint32_t)(nowMs - buttonRawChangeMs) < BUTTON_DEBOUNCE_MS) {
    return;
  }

  bool isDown = buttonRawDown;

  if (isDown && !buttonWasDown) {
    buttonDownSinceMs = nowMs;
    lastUserActivityMs = nowMs;
  }

  bool commandSent = false;

  if (!isDown && buttonWasDown) {
    uint32_t pressedMs = nowMs - buttonDownSinceMs;
    if (pressedMs >= 900) {
      commandSent = espNow.sendCommand(ESPNOW_CMD_STOP_HEATER);
      if (commandSent) {
        setLastAction("Long press: STOP");
      }
    } else if (remoteState.heatingActive) {
      commandSent = espNow.sendCommand(ESPNOW_CMD_STOP_HEATER);
      if (commandSent) {
        setLastAction("Short press: STOP");
      }
    } else {
      commandSent = espNow.sendCommand(ESPNOW_CMD_START_HEATER);
      if (commandSent) {
        setLastAction("Short press: START");
      }
    }

    if (commandSent) {
      lastUserActivityMs = nowMs;
      // Sofort einen Status nachfordern, statt bis zur nächsten Poll-Runde
      // (4 s) auf dem alten Stand zu stehen (Review 08.12.2026).
      lastStatusPollMs = nowMs - STATUS_POLL_INTERVAL_MS;
    }
  }

  // Rate-Limit (Review 04.08.2026): vorher feuerte der Hold-Poll über das
  // ganze 400-ms-Fenster mehrfach (Kanal-Last + Akku-Drain). Jetzt max.
  // ein Request pro 400 ms.
  if (isDown && (nowMs - buttonDownSinceMs) > 2500 && (nowMs - lastStatusRequestMs) >= 400) {
    espNow.sendCommand(ESPNOW_CMD_REQUEST_STATUS);
    lastStatusRequestMs = nowMs;
    lastUserActivityMs = nowMs;
  }

  buttonWasDown = isDown;
}

void printMacAddress() {
  uint8_t mac[6] = {0};
  WiFi.macAddress(mac);
  Serial.printf("C3 MAC: %02X:%02X:%02X:%02X:%02X:%02X\n",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
}

void setLastAction(const char* action) {
  if (action == nullptr) {
    return;
  }

  strncpy(remoteState.lastAction, action, sizeof(remoteState.lastAction) - 1);
  remoteState.lastAction[sizeof(remoteState.lastAction) - 1] = '\0';
}

void enterLightSleepIfIdle(uint32_t nowMs) {
  if ((uint32_t)(nowMs - lastUserActivityMs) < IDLE_SLEEP_TIMEOUT_MS) {
    return;
  }

  if (digitalRead(BUTTON_PIN) == LOW) {
    return;
  }

  display.sleep();

  gpio_wakeup_enable((gpio_num_t)BUTTON_PIN, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();

  // Sleep until button press wakes the remote.
  esp_light_sleep_start();

  display.wake();
  // WiFi-Stack nach dem Light-Sleep wieder hochfahren lassen, bevor der
  // Status-Request rausgeht (Review 04.08.2026).
  delay(150);
  lastUserActivityMs = millis();
  lastStatusPollMs = millis();   // periodische Abfrage neu takten
  requestStatusWithRetry();
}

// Nach dem Light-Sleep ist der WiFi-Stack ggf. noch nicht sendebereit –
// ohne Wiederholung ging der erste Status-Request verloren und die Anzeige
// blieb bis zur nächsten Poll-Runde (4 s) auf dem alten Stand.
void requestStatusWithRetry() {
  for (uint8_t attempt = 0; attempt < 3; ++attempt) {
    if (espNow.sendCommand(ESPNOW_CMD_REQUEST_STATUS)) {
      return;
    }
    delay(200);
  }
}