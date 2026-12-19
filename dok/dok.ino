/*
 * ODBIORNIK (SLAVE DOKUJĄCY) - ESP32-C3 (Super Mini / Super Mini Plus)
 * Poprawka: zerowanie licznika timera serwa (brak zawieszania CPU/USB)
 * Taśma 1 (Dok L): GPIO 2 (R), GPIO 3 (G), GPIO 4 (B)
 * Taśma 2 (Dok R): GPIO 10 (R), GPIO 20 (G), GPIO 21 (B)
 * Serwomechanizm:  GPIO 5 (0° = Czerwony, 95° = Zielony)
 * Pomiar baterii 3S: GPIO 1 (dzielnik 4k7 / 1k)
 */
#include <WiFi.h>
#include <esp_now.h>
#include <esp_wifi.h>

// =======================================================
// KONFIGURACJA PINÓW SPRZĘTOWYCH
// =======================================================
#define PIN_L_R 3
#define PIN_L_G 4
#define PIN_L_B 2

#define PIN_R_R 20
#define PIN_R_G 10
#define PIN_R_B 21

#define PIN_SERVO 5
#define PIN_BAT   1

#define WIFI_CHANNEL 1

// =======================================================
// KONFIGURACJA SERWOMECHANIZMU (Timer sprzętowy 50 Hz)
// =======================================================
const uint16_t SERVO_MIN_US = 544;  // 0°
const uint16_t SERVO_MAX_US = 2400; // 180°

hw_timer_t *servoTimer = NULL;
volatile uint32_t targetPulseUs = SERVO_MIN_US;
volatile bool servoPinState = false;

void setServoAngle(uint8_t angle) {
  angle = constrain(angle, 0, 180);
  targetPulseUs = map(angle, 0, 180, SERVO_MIN_US, SERVO_MAX_US);
}

void IRAM_ATTR onServoTimer() {
  // Zerowanie licznika przed ustawieniem kolejnego alarmu (zapobiega pętli przerwań)
  timerWrite(servoTimer, 0);

  if (!servoPinState) {
    digitalWrite(PIN_SERVO, HIGH);
    servoPinState = true;
    #if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
      timerAlarm(servoTimer, targetPulseUs, false, 0);
    #else
      timerAlarmWrite(servoTimer, targetPulseUs, false);
      timerAlarmEnable(servoTimer);
    #endif
  } else {
    digitalWrite(PIN_SERVO, LOW);
    servoPinState = false;
    uint32_t lowDuration = 20000 - targetPulseUs;
    #if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
      timerAlarm(servoTimer, lowDuration, false, 0);
    #else
      timerAlarmWrite(servoTimer, lowDuration, false);
      timerAlarmEnable(servoTimer);
    #endif
  }
}

void initServoHardware() {
  pinMode(PIN_SERVO, OUTPUT);
  digitalWrite(PIN_SERVO, LOW);
  setServoAngle(0);

  #if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
    servoTimer = timerBegin(1000000); // 1 MHz (1 µs)
    timerAttachInterrupt(servoTimer, &onServoTimer);
    timerWrite(servoTimer, 0);
    timerAlarm(servoTimer, 20000, false, 0);
  #else
    servoTimer = timerBegin(0, 80, true);
    timerAttachInterrupt(servoTimer, &onServoTimer, true);
    timerWrite(servoTimer, 0);
    timerAlarmWrite(servoTimer, 20000, false);
    timerAlarmEnable(servoTimer);
  #endif
}

// =======================================================
// KONFIGURACJA POMIARU AKUMULATORA Li-Ion 3S (GPIO 1)
// =======================================================
const float R_TOP = 4700.0;
const float R_BOTTOM = 1000.0;
const float DIVIDER_RATIO = (R_TOP + R_BOTTOM) / R_BOTTOM; // 5.7
const float ADC_CALIBRATION = 1.00;

const float BAT_MIN_V = 9.0;  // 0%
const float BAT_MAX_V = 12.6; // 100%

// =======================================================
// STRUKTURY PAKIETÓW ESP-NOW
// =======================================================
typedef struct __attribute__((packed)) struct_dock_message {
  uint8_t msgType;    // 0xD2
  uint8_t r1;
  uint8_t g1;
  uint8_t b1;
  uint8_t r2;
  uint8_t g2;
  uint8_t b2;
  uint8_t servoAngle;
} struct_dock_message;

typedef struct struct_telemetry {
  uint8_t msgType;     // 0xB1
  uint16_t voltage_mv;
  uint8_t percent;
} struct_telemetry;

uint8_t masterMac[6];
volatile bool masterKnown = false;
volatile bool masterPeerAdded = false;
volatile bool telemetryRequested = false;

unsigned long lastBatReadTime = 0;
unsigned long lastTelemetrySendTime = 0;
unsigned long lastMacPrintTime = 0;
uint16_t currentVoltageMv = 0;
uint8_t currentPercent = 0;

// =======================================================
// POMIAR NAPIĘCIA AKUMULATORA
// =======================================================
void updateBatteryReading() {
  uint32_t sumMv = 0;
  for (int i = 0; i < 16; i++) {
    sumMv += analogReadMilliVolts(PIN_BAT);
  }
  float adcMv = sumMv / 16.0;
  float batVolts = (adcMv / 1000.0) * DIVIDER_RATIO * ADC_CALIBRATION;

  currentVoltageMv = (uint16_t)(batVolts * 1000.0);

  float pct = ((batVolts - BAT_MIN_V) / (BAT_MAX_V - BAT_MIN_V)) * 100.0;
  if (pct < 0.0) pct = 0.0;
  if (pct > 100.0) pct = 100.0;
  currentPercent = (uint8_t)(pct + 0.5);
}

// =======================================================
// CALLBACK ODBIORU DANYCH ESP-NOW
// =======================================================
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  const uint8_t *srcMac = info->src_addr;
#else
void onDataRecv(const uint8_t *srcMac, const uint8_t *incomingData, int len) {
#endif
  if (len == sizeof(struct_dock_message)) {
    struct_dock_message msg;
    memcpy(&msg, incomingData, sizeof(msg));

    if (msg.msgType == 0xD2) {
      analogWrite(PIN_L_R, msg.r1);
      analogWrite(PIN_L_G, msg.g1);
      analogWrite(PIN_L_B, msg.b1);

      analogWrite(PIN_R_R, msg.r2);
      analogWrite(PIN_R_G, msg.g2);
      analogWrite(PIN_R_B, msg.b2);

      setServoAngle(msg.servoAngle);

      if (!masterKnown) {
        memcpy(masterMac, srcMac, 6);
        masterKnown = true;
      }
      telemetryRequested = true;
    }
  }
}

// =======================================================
// INICJALIZACJA SYSTEMU
// =======================================================
void setup() {
  Serial.begin(115200);

  pinMode(PIN_L_R, OUTPUT);
  pinMode(PIN_L_G, OUTPUT);
  pinMode(PIN_L_B, OUTPUT);
  pinMode(PIN_R_R, OUTPUT);
  pinMode(PIN_R_G, OUTPUT);
  pinMode(PIN_R_B, OUTPUT);

  analogWrite(PIN_L_R, 0);
  analogWrite(PIN_L_G, 0);
  analogWrite(PIN_L_B, 0);
  analogWrite(PIN_R_R, 0);
  analogWrite(PIN_R_G, 0);
  analogWrite(PIN_R_B, 0);

  initServoHardware();

  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  updateBatteryReading();

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_POWER_15dBm); // Optymalna moc TX (brak przegrzewania małej płytki)

  esp_wifi_set_promiscuous(true);
  esp_wifi_set_channel(WIFI_CHANNEL, WIFI_SECOND_CHAN_NONE);
  esp_wifi_set_promiscuous(false);

  if (esp_now_init() != ESP_OK) {
    Serial.println("Błąd inicjalizacji ESP-NOW!");
    return;
  }

  esp_now_register_recv_cb(onDataRecv);
}

void loop() {
  unsigned long now = millis();

  // Wypisywanie adresu MAC co 3 sekundy do czasu nawiązania łączności z Masterem
  if (!masterKnown && (now - lastMacPrintTime >= 3000)) {
    lastMacPrintTime = now;
    Serial.print("Slave Dokujący gotowy. Adres MAC: ");
    Serial.println(WiFi.macAddress());
  }

  if (now - lastBatReadTime >= 2000) {
    lastBatReadTime = now;
    updateBatteryReading();
  }

  if (masterKnown && !masterPeerAdded) {
    esp_now_peer_info_t peerInfo = {};
    memcpy(peerInfo.peer_addr, masterMac, 6);
    peerInfo.channel = WIFI_CHANNEL;
    peerInfo.encrypt = false;
    if (esp_now_add_peer(&peerInfo) == ESP_OK) {
      masterPeerAdded = true;
    }
  }

  if (masterPeerAdded && telemetryRequested && (now - lastTelemetrySendTime >= 2000)) {
    telemetryRequested = false;
    lastTelemetrySendTime = now;

    struct_telemetry tel;
    tel.msgType = 0xB1;
    tel.voltage_mv = currentVoltageMv;
    tel.percent = currentPercent;

    esp_now_send(masterMac, (uint8_t *)&tel, sizeof(tel));
  }
}