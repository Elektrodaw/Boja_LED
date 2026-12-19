/*
 * NADAJNIK (MASTER) ESP32-C3 (Super Mini / Super Mini Plus)
 * Skonfigurowany dla 8 odbiorników:
 *  - 7x standardowy Slave 1x RGB (DEV_SINGLE_RGB) z dotychczasowym trybem migania 1s/1s
 *  - 1x moduł dokujący 2x RGB (Dok L + Dok R) + Serwomechanizm 0°/95° (DEV_DOCK_SERVO)
 *    z 4 zapętlającymi się sekwencjami czasowymi zamiast starego migania
 */
#include <WiFi.h>
#include <WebServer.h>
#include <esp_now.h>

// =======================================================
// KONFIGURACJA SIECI NADAJNIKA
// =======================================================
const char* apSSID = "System_LED_Master";
const char* apPass = "SekretneHaslo123";
const int WIFI_CHANNEL = 1; // Sztywny kanał dla AP i ESP-NOW

// =======================================================
// KONFIGURACJA POMIARU AKUMULATORA 3S (GPIO 1)
// =======================================================
#define PIN_BAT 1

const float R_TOP = 4700.0;
const float R_BOTTOM = 1000.0;
const float DIVIDER_RATIO = (R_TOP + R_BOTTOM) / R_BOTTOM; // 5.7
const float ADC_CALIBRATION = 1.00;

const float BAT_MIN_V = 9.0;  // 0%
const float BAT_MAX_V = 12.6; // 100%

float masterBatVoltage = 0.0;
uint8_t masterBatPercent = 0;
unsigned long lastMasterBatTime = 0;

// =======================================================
// TYPY URZĄDZEŃ, TRYBY ANIMACJI I SEKWENCJE
// =======================================================
enum DeviceType {
  DEV_SINGLE_RGB = 0, // Standardowy Slave z 1 taśmą LED
  DEV_DOCK_SERVO = 1  // Slave z 2 taśmami (Dok L + Dok R) i serwomechanizmem
};

enum EffectMode {
  MODE_SOLID = 0,
  MODE_BLINK = 1, // Dotychczasowe miganie 1s/1s (tylko dla DEV_SINGLE_RGB)
  MODE_SIREN = 2, // Stroboskop policyjny
  MODE_SEQ_1 = 3, // 1s Niebieski -> 1s OFF -> 1s Niebieski -> 2s OFF
  MODE_SEQ_2 = 4, // 1s Niebieski -> 1s OFF -> 1s Czerwony  -> 2s OFF
  MODE_SEQ_3 = 5, // 1s Czerwony  -> 1s OFF -> 1s Czerwony  -> 2s OFF
  MODE_SEQ_4 = 6  // 1s Czerwony  -> 1s OFF -> 1s Niebieski -> 2s OFF
};

const unsigned long BLINK_INTERVAL_MS = 1000;

struct AnimFrame {
  uint8_t r;
  uint8_t g;
  uint8_t b;
  uint16_t duration;
};

// Wzór syreny policyjnej
const AnimFrame SIREN_PATTERN[] = {
  {255, 0, 0, 80},
  {0, 0, 0, 60},
  {255, 0, 0, 80},
  {0, 0, 0, 130},
  {0, 0, 255, 80},
  {0, 0, 0, 60},
  {0, 0, 255, 80},
  {0, 0, 0, 130}
};
const int SIREN_FRAMES_COUNT = sizeof(SIREN_PATTERN) / sizeof(SIREN_PATTERN[0]);

// 4 zapętlające się sekwencje dla nowego Slave'a dokującego (4 klatki każda)
const AnimFrame DOCK_SEQUENCES[4][4] = {
  // 1. 1s niebieski, 1s off, 1s niebieski, 2s off
  { {0, 0, 255, 1000}, {0, 0, 0, 1000}, {0, 0, 255, 1000}, {0, 0, 0, 2000} },
  // 2. 1s niebieski, 1s off, 1s czerwony, 2s off
  { {0, 0, 255, 1000}, {0, 0, 0, 1000}, {255, 0, 0, 1000}, {0, 0, 0, 2000} },
  // 3. 1s czerwony, 1s off, 1s czerwony, 2s off
  { {255, 0, 0, 1000}, {0, 0, 0, 1000}, {255, 0, 0, 1000}, {0, 0, 0, 2000} },
  // 4. 1s czerwony, 1s off, 1s niebieski, 2s off
  { {255, 0, 0, 1000}, {0, 0, 0, 1000}, {0, 0, 255, 1000}, {0, 0, 0, 2000} }
};
const int DOCK_SEQ_FRAMES_COUNT = 4;

// Stan pojedynczego kanału taśmy LED
struct StripChannel {
  uint8_t targetR;
  uint8_t targetG;
  uint8_t targetB;
  uint8_t outR;
  uint8_t outG;
  uint8_t outB;
  EffectMode mode;
  uint8_t animStep;
  unsigned long lastAnimTime;
};

struct SlaveDevice {
  uint8_t mac[6];
  String name;
  DeviceType type;
  bool online;
  float batVoltage;
  uint8_t batPercent;
  bool hasBatData;
  uint8_t servoAngle;     // 0° (Czerwony) lub 95° (Zielony)
  StripChannel strips[2]; // [0] = główna lub Dok L, [1] = Dok R
};

// =======================================================
// KONFIGURACJA ODBIORNIKÓW (7x SINGLE RGB + 1x DOK + SERWO)
// =======================================================
const int NUM_SLAVES = 8;
SlaveDevice slaves[NUM_SLAVES] = {
  // 1. Stary Slave #1
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xD8, 0xF0},
    "Strefa 1",
    DEV_SINGLE_RGB,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0},
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}
    }
  },
  // 2. Stary Slave #2
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xD8, 0x18},
    "Strefa 2",
    DEV_SINGLE_RGB,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0},
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}
    }
  },
  // 3. Stary Slave #3
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xD4, 0xEC},
    "Strefa 3",
    DEV_SINGLE_RGB,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0},
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}
    }
  },
  // 4. Stary Slave #4
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xD9, 0x24},
    "Strefa 4",
    DEV_SINGLE_RGB,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0},
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}
    }
  },
  // 5. Stary Slave #5
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xCB, 0x44},
    "Strefa 5",
    DEV_SINGLE_RGB,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0},
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}
    }
  },
  // 6. Stary Slave #6 (nowo dodany)
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xD7, 0xC8},
    "Strefa 6",
    DEV_SINGLE_RGB,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0},
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}
    }
  },
  // 7. Stary Slave #7 (nowo dodany)
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xD8, 0x8C},
    "Strefa 7",
    DEV_SINGLE_RGB,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0},
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}
    }
  },
  // 8. Nowy Slave dokujący (Dok L + Dok R + Serwo)
  {
    {0xE8, 0x3D, 0xC1, 0x84, 0xDA, 0x18},
    "Stacja Dokująca",
    DEV_DOCK_SERVO,
    false, 0.0, 0, false, 0,
    {
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}, // Dok L
      {0, 0, 0, 0, 0, 0, MODE_SOLID, 0, 0}  // Dok R
    }
  }
};

// =======================================================
// STRUKTURY PAKIETÓW ESP-NOW
// =======================================================
typedef struct struct_message {
  uint8_t r;
  uint8_t g;
  uint8_t b;
} struct_message;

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

WebServer server(80);
unsigned long lastPingTime = 0;
const unsigned long PING_INTERVAL = 3000;

// =======================================================
// POMIAR WŁASNEJ BATERII MASTERA (GPIO 1)
// =======================================================
void updateMasterBattery() {
  uint32_t sumMv = 0;
  for (int i = 0; i < 16; i++) {
    sumMv += analogReadMilliVolts(PIN_BAT);
  }
  float adcMv = sumMv / 16.0;
  masterBatVoltage = (adcMv / 1000.0) * DIVIDER_RATIO * ADC_CALIBRATION;

  float pct = ((masterBatVoltage - BAT_MIN_V) / (BAT_MAX_V - BAT_MIN_V)) * 100.0;
  if (pct < 0.0) pct = 0.0;
  if (pct > 100.0) pct = 100.0;
  masterBatPercent = (uint8_t)(pct + 0.5);
}

// =======================================================
// CALLBACKI ESP-NOW
// =======================================================
#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void onDataSent(const wifi_tx_info_t *info, esp_now_send_status_t status) {
  const uint8_t *mac_addr = info->des_addr;
#else
void onDataSent(const uint8_t *mac_addr, esp_now_send_status_t status) {
#endif
  for (int i = 0; i < NUM_SLAVES; i++) {
    if (memcmp(slaves[i].mac, mac_addr, 6) == 0) {
      slaves[i].online = (status == ESP_NOW_SEND_SUCCESS);
      break;
    }
  }
}

#if ESP_ARDUINO_VERSION >= ESP_ARDUINO_VERSION_VAL(3, 0, 0)
void onDataRecv(const esp_now_recv_info_t *info, const uint8_t *incomingData, int len) {
  const uint8_t *mac_addr = info->src_addr;
#else
void onDataRecv(const uint8_t *mac_addr, const uint8_t *incomingData, int len) {
#endif
  if (len == sizeof(struct_telemetry)) {
    struct_telemetry tel;
    memcpy(&tel, incomingData, sizeof(tel));
    if (tel.msgType == 0xB1) {
      for (int i = 0; i < NUM_SLAVES; i++) {
        if (memcmp(slaves[i].mac, mac_addr, 6) == 0) {
          slaves[i].batVoltage = tel.voltage_mv / 1000.0;
          slaves[i].batPercent = tel.percent;
          slaves[i].hasBatData = true;
          slaves[i].online = true;
          break;
        }
      }
    }
  }
}

// =======================================================
// WYSYŁANIE STANU DO ODBIORNIKA (Z UWZGLĘDNIENIEM TYPU)
// =======================================================
void transmitDeviceState(int id) {
  if (slaves[id].type == DEV_SINGLE_RGB) {
    struct_message payload;
    payload.r = slaves[id].strips[0].outR;
    payload.g = slaves[id].strips[0].outG;
    payload.b = slaves[id].strips[0].outB;
    esp_now_send(slaves[id].mac, (uint8_t *)&payload, sizeof(payload));
  } else {
    struct_dock_message payload;
    payload.msgType = 0xD2;
    payload.r1 = slaves[id].strips[0].outR;
    payload.g1 = slaves[id].strips[0].outG;
    payload.b1 = slaves[id].strips[0].outB;
    payload.r2 = slaves[id].strips[1].outR;
    payload.g2 = slaves[id].strips[1].outG;
    payload.b2 = slaves[id].strips[1].outB;
    payload.servoAngle = slaves[id].servoAngle;
    esp_now_send(slaves[id].mac, (uint8_t *)&payload, sizeof(payload));
  }
}

// =======================================================
// KOD HTML/JS FRONTENDU (PROGMEM)
// =======================================================
const char index_html[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="pl">
<head>
  <meta charset="UTF-8">
  <meta name="viewport" content="width=device-width, initial-scale=1.0">
  <title>System Oświetlenia LED</title>
  <style>
    body { font-family: 'Segoe UI', Tahoma, Geneva, Verdana, sans-serif; background: #121212; color: #ffffff; padding: 20px; max-width: 620px; margin: 0 auto; }
    h2 { text-align: center; color: #4CAF50; margin-bottom: 10px; }
    .master-bar { display: none; justify-content: center; margin-bottom: 20px; }
    .card { background: #1e1e1e; padding: 20px; margin-bottom: 20px; border-radius: 10px; box-shadow: 0 4px 6px rgba(0,0,0,0.3); }
    .header { display: flex; justify-content: space-between; align-items: center; border-bottom: 1px solid #333; padding-bottom: 10px; margin-bottom: 15px; gap: 8px; flex-wrap: wrap; }
    .header h3 { margin: 0; font-size: 1.15rem; }
    .badges { display: flex; align-items: center; gap: 8px; flex-wrap: wrap; }
    .status, .bat-badge { font-size: 0.82rem; font-weight: bold; display: flex; align-items: center; gap: 6px; padding: 4px 9px; border-radius: 12px; background: #2a2a2a; }
    .dot { width: 9px; height: 9px; border-radius: 50%; display: inline-block; }
    .online .dot { background: #4CAF50; box-shadow: 0 0 8px #4CAF50; }
    .online { color: #81c784; }
    .offline .dot { background: #f44336; box-shadow: 0 0 8px #f44336; }
    .offline { color: #e57373; }
    
    .bat-ok { color: #81c784; border: 1px solid #2e7d32; }
    .bat-warn { color: #ffb74d; border: 1px solid #ef6c00; }
    .bat-low { color: #ff5252; border: 1px solid #d32f2f; animation: lowBatPulse 1s infinite alternate; }
    .bat-unknown { color: #9e9e9e; }
    @keyframes lowBatPulse {
      from { background: #2a2a2a; }
      to { background: #4a1515; }
    }

    .strip-box { background: #171717; padding: 12px; border-radius: 8px; border: 1px solid #2c2c2c; margin-bottom: 12px; }
    .strip-title { font-size: 0.9rem; font-weight: bold; color: #90caf9; margin-bottom: 10px; letter-spacing: 0.4px; }
    .servo-box { background: #171717; padding: 12px; border-radius: 8px; border: 1px solid #2c2c2c; display: flex; align-items: center; justify-content: space-between; flex-wrap: wrap; gap: 10px; }
    .servo-title { font-size: 0.9rem; font-weight: bold; color: #ce93d8; }

    .controls { display: flex; align-items: center; justify-content: space-between; gap: 10px; flex-wrap: wrap; }
    .effects-row { margin-top: 10px; padding-top: 10px; border-top: 1px dashed #333; display: flex; align-items: center; justify-content: space-between; gap: 8px; flex-wrap: wrap; }
    .row-label { font-size: 0.75rem; color: #9e9e9e; text-transform: uppercase; letter-spacing: 0.5px; width: 100%; margin-bottom: 2px; }
    input[type="color"] { width: 52px; height: 40px; border: none; outline: none; background: transparent; cursor: pointer; }
    .btn-group { display: flex; gap: 6px; flex-wrap: wrap; }
    button { color: white; border: 1px solid transparent; padding: 8px 11px; border-radius: 6px; font-weight: bold; cursor: pointer; transition: 0.15s; font-size: 0.82rem; }
    button:active { transform: scale(0.94); }
    .btn-r { background: #c62828; }
    .btn-g { background: #2e7d32; }
    .btn-b { background: #1565c0; }
    .btn-blink-r { background: #7f1d1d; border-color: #ef5350; }
    .btn-blink-g { background: #1b5e20; border-color: #66bb6a; }
    .btn-blink-b { background: #0d47a1; border-color: #42a5f5; }
    .btn-blink-c { background: #37474f; border-color: #90a4ae; }
    .btn-siren { background: linear-gradient(135deg, #c62828 50%, #1565c0 50%); border-color: #666; }
    .btn-off { background: #424242; border-color: #616161; }

    /* Przyciski 4 sekwencji dla nowego Slave'a */
    .btn-seq-1 { background: #0d47a1; border-color: #42a5f5; }
    .btn-seq-2 { background: linear-gradient(90deg, #0d47a1 50%, #8e1919 50%); border-color: #90caf9; }
    .btn-seq-3 { background: #8e1919; border-color: #ef5350; }
    .btn-seq-4 { background: linear-gradient(90deg, #8e1919 50%, #0d47a1 50%); border-color: #ef9a9a; }

    /* Przyciski serwomechanizmu */
    .btn-servo-r { background: #6d1b1b; border-color: #e53935; }
    .btn-servo-g { background: #184d1b; border-color: #43a047; }
    .btn-servo-r.servo-selected { background: #d32f2f; border: 2px solid #ffffff; box-shadow: 0 0 10px rgba(244, 67, 54, 0.7); }
    .btn-servo-g.servo-selected { background: #2e7d32; border: 2px solid #ffffff; box-shadow: 0 0 10px rgba(76, 175, 80, 0.7); }

    button.active {
      border: 2px solid #ffffff !important;
      animation: btnPulse 1s infinite alternate;
    }
    @keyframes btnPulse {
      0% { opacity: 1; box-shadow: 0 0 10px rgba(255, 255, 255, 0.75); }
      100% { opacity: 0.65; box-shadow: 0 0 2px rgba(255, 255, 255, 0.2); }
    }

    .loader { text-align: center; margin-top: 50px; color: #888; }

    #connection-overlay {
      display: none;
      position: fixed;
      top: 0; left: 0; width: 100%; height: 100%;
      background: rgba(18, 18, 18, 0.92);
      backdrop-filter: blur(4px);
      z-index: 9999;
      flex-direction: column;
      justify-content: center;
      align-items: center;
      text-align: center;
      padding: 20px;
      box-sizing: border-box;
    }
    .error-box {
      background: #251616;
      border: 2px solid #d32f2f;
      padding: 30px 25px;
      border-radius: 12px;
      max-width: 400px;
      box-shadow: 0 10px 25px rgba(0,0,0,0.6);
    }
    .error-box h3 { color: #ff5252; margin-top: 0; font-size: 1.4rem; }
    .error-box p { color: #e0e0e0; font-size: 0.95rem; line-height: 1.5; margin-bottom: 0; }
    .spinner {
      width: 36px; height: 36px;
      border: 4px solid rgba(255, 82, 82, 0.2);
      border-top-color: #ff5252;
      border-radius: 50%;
      animation: spin 1s linear infinite;
      margin: 0 auto 15px auto;
    }
    @keyframes spin { to { transform: rotate(360deg); } }
  </style>
</head>
<body>
  <div id="connection-overlay">
    <div class="error-box">
      <div class="spinner"></div>
      <h3>Utracono połączenie!</h3>
      <p>Brak odpowiedzi z jednostki głównej (ESP32-C3) od ponad 5 sekund.<br><br>Sprawdź połączenie z siecią Wi-Fi <strong>System_LED_Master</strong>. Panel wróci automatycznie.</p>
    </div>
  </div>

  <h2>Zarządzanie Strefami LED</h2>
  <div id="master-bar" class="master-bar">
    <span id="master-bat" class="bat-badge bat-ok">🔋 Master: --.-V (--%)</span>
  </div>
  <div id="app"><div class="loader">Ładowanie konfiguracji...</div></div>

  <script>
    let lastCall = {};
    let timers = {};
    let lastSuccessTime = Date.now();
    let isInitialized = false;

    async function fetchWithTimeout(resource, options = {}) {
      const { timeout = 2000 } = options;
      const controller = new AbortController();
      const id = setTimeout(() => controller.abort(), timeout);
      const response = await fetch(resource, {
        ...options,
        signal: controller.signal  
      });
      clearTimeout(id);
      return response;
    }

    function rgbToHex(r, g, b) {
      return "#" + [r, g, b].map(x => x.toString(16).padStart(2, '0')).join('');
    }

    function formatBatteryBadge(hasBat, voltage, percent, prefix = '') {
      if (!hasBat) {
        return { cls: 'bat-badge bat-unknown', text: `🔋 ${prefix}--.-V` };
      }
      let levelCls = 'bat-ok';
      if (percent <= 20) levelCls = 'bat-low';
      else if (percent <= 50) levelCls = 'bat-warn';
      return {
        cls: `bat-badge ${levelCls}`,
        text: `🔋 ${prefix}${voltage.toFixed(2)}V (${percent}%)`
      };
    }

    function clearEffectHighlights(id, ch) {
      ['blink_r_', 'blink_g_', 'blink_b_', 'blink_c_', 'siren_', 'seq_1_', 'seq_2_', 'seq_3_', 'seq_4_'].forEach(prefix => {
        const el = document.getElementById(`${prefix}${id}_${ch}`);
        if (el) el.classList.remove('active');
      });
    }

    function applyEffectHighlights(id, ch, strip) {
      clearEffectHighlights(id, ch);
      if (strip.mode === 2) {
        document.getElementById(`siren_${id}_${ch}`)?.classList.add('active');
      } else if (strip.mode === 1) {
        if (strip.r === 255 && strip.g === 0 && strip.b === 0) {
          document.getElementById(`blink_r_${id}_${ch}`)?.classList.add('active');
        } else if (strip.r === 0 && strip.g === 255 && strip.b === 0) {
          document.getElementById(`blink_g_${id}_${ch}`)?.classList.add('active');
        } else if (strip.r === 0 && strip.g === 0 && strip.b === 255) {
          document.getElementById(`blink_b_${id}_${ch}`)?.classList.add('active');
        } else {
          document.getElementById(`blink_c_${id}_${ch}`)?.classList.add('active');
        }
      } else if (strip.mode >= 3 && strip.mode <= 6) {
        const seqNum = strip.mode - 2;
        document.getElementById(`seq_${seqNum}_${id}_${ch}`)?.classList.add('active');
      }
    }

    function applyServoHighlight(id, angle) {
      const btn0 = document.getElementById(`servo_0_${id}`);
      const btn95 = document.getElementById(`servo_95_${id}`);
      if (!btn0 || !btn95) return;
      btn0.classList.toggle('servo-selected', angle === 0);
      btn95.classList.toggle('servo-selected', angle === 95);
    }

    function sendColorRequest(id, ch, r, g, b) {
      clearEffectHighlights(id, ch);
      fetchWithTimeout(`/set?id=${id}&ch=${ch}&r=${r}&g=${g}&b=${b}`, { timeout: 1500 })
        .then(res => {
          if (res.ok) {
            lastSuccessTime = Date.now();
            checkConnectionHealth();
          }
        })
        .catch(err => console.warn("Błąd wysyłania koloru:", err));
    }

    function throttleSend(id, ch, hexColor) {
      const r = parseInt(hexColor.slice(1, 3), 16);
      const g = parseInt(hexColor.slice(3, 5), 16);
      const b = parseInt(hexColor.slice(5, 7), 16);
      
      const key = `${id}_${ch}`;
      const now = Date.now();
      if (!lastCall[key]) lastCall[key] = 0;
      
      if (now - lastCall[key] >= 50) {
        sendColorRequest(id, ch, r, g, b);
        lastCall[key] = now;
      } else {
        clearTimeout(timers[key]);
        timers[key] = setTimeout(() => {
          sendColorRequest(id, ch, r, g, b);
          lastCall[key] = Date.now();
        }, 50 - (now - lastCall[key]));
      }
    }

    function setQuickColor(id, ch, r, g, b, hex) {
      document.getElementById(`color_${id}_${ch}`).value = hex;
      sendColorRequest(id, ch, r, g, b);
    }

    function startBlink(id, ch, r, g, b, hex) {
      document.getElementById(`color_${id}_${ch}`).value = hex;
      fetchWithTimeout(`/blink?id=${id}&ch=${ch}&r=${r}&g=${g}&b=${b}`, { timeout: 1500 })
        .then(res => {
          if (res.ok) {
            lastSuccessTime = Date.now();
            checkConnectionHealth();
            syncWithMaster();
          }
        })
        .catch(err => console.warn("Błąd uruchamiania migania:", err));
    }

    function startBlinkFromPicker(id, ch) {
      let hex = document.getElementById(`color_${id}_${ch}`).value;
      if (hex === '#000000') {
        hex = '#ffffff';
        document.getElementById(`color_${id}_${ch}`).value = hex;
      }
      const r = parseInt(hex.slice(1, 3), 16);
      const g = parseInt(hex.slice(3, 5), 16);
      const b = parseInt(hex.slice(5, 7), 16);
      startBlink(id, ch, r, g, b, hex);
    }

    function toggleSequence(id, ch, num) {
      fetchWithTimeout(`/seq?id=${id}&ch=${ch}&num=${num}`, { timeout: 1500 })
        .then(res => {
          if (res.ok) {
            lastSuccessTime = Date.now();
            checkConnectionHealth();
            syncWithMaster();
          }
        })
        .catch(err => console.warn("Błąd przełączania sekwencji:", err));
    }

    function toggleSiren(id, ch) {
      fetchWithTimeout(`/siren?id=${id}&ch=${ch}`, { timeout: 1500 })
        .then(res => {
          if (res.ok) {
            lastSuccessTime = Date.now();
            checkConnectionHealth();
            syncWithMaster();
          }
        })
        .catch(err => console.warn("Błąd przełączania syreny:", err));
    }

    function setServo(id, angle) {
      applyServoHighlight(id, angle);
      fetchWithTimeout(`/servo?id=${id}&angle=${angle}`, { timeout: 1500 })
        .then(res => {
          if (res.ok) {
            lastSuccessTime = Date.now();
            checkConnectionHealth();
          }
        })
        .catch(err => console.warn("Błąd sterowania serwem:", err));
    }

    function buildStripControlsHTML(id, ch, strip, titleLabel, isDock) {
      const initialHex = rgbToHex(strip.r, strip.g, strip.b);
      const titleHtml = titleLabel ? `<div class="strip-title">${titleLabel}</div>` : '';

      const effectsButtonsHtml = isDock
        ? `
          <div class="row-label">Sekwencje (1s ON / 1s OFF / 1s ON / 2s OFF)</div>
          <div class="btn-group">
            <button id="seq_1_${id}_${ch}" class="btn-seq-1" onclick="toggleSequence(${id}, ${ch}, 1)">Sekw. 1 (N-N)</button>
            <button id="seq_2_${id}_${ch}" class="btn-seq-2" onclick="toggleSequence(${id}, ${ch}, 2)">Sekw. 2 (N-C)</button>
            <button id="seq_3_${id}_${ch}" class="btn-seq-3" onclick="toggleSequence(${id}, ${ch}, 3)">Sekw. 3 (C-C)</button>
            <button id="seq_4_${id}_${ch}" class="btn-seq-4" onclick="toggleSequence(${id}, ${ch}, 4)">Sekw. 4 (C-N)</button>
            <button id="siren_${id}_${ch}" class="btn-siren" onclick="toggleSiren(${id}, ${ch})">POLICJA</button>
          </div>
        `
        : `
          <div class="row-label">Tryby migania (1s ON / 1s OFF) i efekty</div>
          <div class="btn-group">
            <button id="blink_r_${id}_${ch}" class="btn-blink-r" onclick="startBlink(${id}, ${ch}, 255, 0, 0, '#ff0000')">Migaj R</button>
            <button id="blink_g_${id}_${ch}" class="btn-blink-g" onclick="startBlink(${id}, ${ch}, 0, 255, 0, '#00ff00')">Migaj G</button>
            <button id="blink_b_${id}_${ch}" class="btn-blink-b" onclick="startBlink(${id}, ${ch}, 0, 0, 255, '#0000ff')">Migaj B</button>
            <button id="blink_c_${id}_${ch}" class="btn-blink-c" onclick="startBlinkFromPicker(${id}, ${ch})">Migaj Kolor</button>
            <button id="siren_${id}_${ch}" class="btn-siren" onclick="toggleSiren(${id}, ${ch})">POLICJA</button>
          </div>
        `;

      return `
        <div class="${isDock ? 'strip-box' : ''}">
          ${titleHtml}
          <div class="controls">
            <input type="color" id="color_${id}_${ch}" value="${initialHex}" oninput="throttleSend(${id}, ${ch}, this.value)">
            <div class="btn-group">
              <button class="btn-r" onclick="setQuickColor(${id}, ${ch}, 255, 0, 0, '#ff0000')">R</button>
              <button class="btn-g" onclick="setQuickColor(${id}, ${ch}, 0, 255, 0, '#00ff00')">G</button>
              <button class="btn-b" onclick="setQuickColor(${id}, ${ch}, 0, 0, 255, '#0000ff')">B</button>
              <button class="btn-off" onclick="setQuickColor(${id}, ${ch}, 0, 0, 0, '#000000')">WYŁĄCZ</button>
            </div>
          </div>
          <div class="effects-row">
            ${effectsButtonsHtml}
          </div>
        </div>
      `;
    }

    function updateMasterBatteryUI(master) {
      const bar = document.getElementById('master-bar');
      const badge = document.getElementById('master-bat');
      if (master && master.voltage > 5.0) {
        bar.style.display = 'flex';
        const info = formatBatteryBadge(true, master.voltage, master.percent, 'Master: ');
        badge.className = info.cls;
        badge.textContent = info.text;
      } else {
        bar.style.display = 'none';
      }
    }

    function renderDevices(devices) {
      const app = document.getElementById('app');
      app.innerHTML = '';
      devices.forEach(dev => {
        const statusClass = dev.online ? 'online' : 'offline';
        const statusText = dev.online ? 'Online' : 'Offline';
        const batInfo = formatBatteryBadge(dev.hasBat, dev.batV, dev.batPct);

        let bodyHtml = '';
        if (dev.type === 1) {
          bodyHtml += buildStripControlsHTML(dev.id, 0, dev.s0, 'Taśma Dok L (GPIO 2 / 3 / 4)', true);
          bodyHtml += buildStripControlsHTML(dev.id, 1, dev.s1, 'Taśma Dok R (GPIO 10 / 20 / 21)', true);
          bodyHtml += `
            <div class="servo-box">
              <span class="servo-title">Serwomechanizm (GPIO 5)</span>
              <div class="btn-group">
                <button id="servo_0_${dev.id}" class="btn-servo-r" onclick="setServo(${dev.id}, 0)">0° (Czerwony)</button>
                <button id="servo_95_${dev.id}" class="btn-servo-g" onclick="setServo(${dev.id}, 95)">95° (Zielony)</button>
              </div>
            </div>
          `;
        } else {
          bodyHtml += buildStripControlsHTML(dev.id, 0, dev.s0, null, false);
        }

        app.innerHTML += `
          <div class="card">
            <div class="header">
              <h3>${dev.name}</h3>
              <div class="badges">
                <span id="bat_${dev.id}" class="${batInfo.cls}">${batInfo.text}</span>
                <span id="status_${dev.id}" class="status ${statusClass}">
                  <span class="dot"></span>${statusText}
                </span>
              </div>
            </div>
            ${bodyHtml}
          </div>
        `;

        applyEffectHighlights(dev.id, 0, dev.s0);
        if (dev.type === 1) {
          applyEffectHighlights(dev.id, 1, dev.s1);
          applyServoHighlight(dev.id, dev.servo);
        }
      });
      isInitialized = true;
    }

    function syncWithMaster() {
      fetchWithTimeout('/api/devices', { timeout: 2000 })
        .then(res => {
          if (!res.ok) throw new Error('HTTP Error');
          return res.json();
        })
        .then(payload => {
          lastSuccessTime = Date.now();
          checkConnectionHealth();

          updateMasterBatteryUI(payload.master);

          if (!isInitialized) {
            renderDevices(payload.devices);
          } else {
            payload.devices.forEach(dev => {
              const badge = document.getElementById('status_' + dev.id);
              if (badge) {
                badge.className = 'status ' + (dev.online ? 'online' : 'offline');
                badge.innerHTML = `<span class="dot"></span>${dev.online ? 'Online' : 'Offline'}`;
              }
              const batEl = document.getElementById('bat_' + dev.id);
              if (batEl) {
                const batInfo = formatBatteryBadge(dev.hasBat, dev.batV, dev.batPct);
                batEl.className = batInfo.cls;
                batEl.textContent = batInfo.text;
              }
              applyEffectHighlights(dev.id, 0, dev.s0);
              if (dev.type === 1) {
                applyEffectHighlights(dev.id, 1, dev.s1);
                applyServoHighlight(dev.id, dev.servo);
              }
            });
          }
        })
        .catch(() => {
          checkConnectionHealth();
        });
    }

    function checkConnectionHealth() {
      const overlay = document.getElementById('connection-overlay');
      if (Date.now() - lastSuccessTime > 5000) {
        overlay.style.display = 'flex';
      } else {
        overlay.style.display = 'none';
      }
    }

    syncWithMaster();
    setInterval(syncWithMaster, 2000);
    setInterval(checkConnectionHealth, 1000);
  </script>
</body>
</html>
)rawliteral";

// =======================================================
// INICJALIZACJA SYSTEMU
// =======================================================
void setup() {
  Serial.begin(115200);

  // Konfiguracja ADC na GPIO 1
  analogReadResolution(12);
  analogSetAttenuation(ADC_11db);
  updateMasterBattery();

  // 1. Konfiguracja Wi-Fi (Access Point + ESP-NOW)
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(false);
  WiFi.setSleep(false);
  WiFi.softAP(apSSID, apPass, WIFI_CHANNEL, 0, 4);
  WiFi.setTxPower(WIFI_POWER_19_5dBm);

  Serial.print("\nMaster ESP32-C3 uruchomiony. IP panelu: http://");
  Serial.println(WiFi.softAPIP());

  // 2. Inicjalizacja ESP-NOW
  if (esp_now_init() != ESP_OK) {
    Serial.println("Błąd inicjalizacji ESP-NOW!");
    return;
  }

  esp_now_register_send_cb(onDataSent);
  esp_now_register_recv_cb(onDataRecv);

  // 3. Rejestracja Odbiorników (Peers)
  esp_now_peer_info_t peerInfo = {};
  peerInfo.channel = WIFI_CHANNEL;
  peerInfo.encrypt = false;

  for (int i = 0; i < NUM_SLAVES; i++) {
    memcpy(peerInfo.peer_addr, slaves[i].mac, 6);
    if (esp_now_add_peer(&peerInfo) != ESP_OK) {
      Serial.printf("Nie udalo sie dodac odbiornika %d\n", i);
    }
  }

  // 4. Endpointy serwera WWW
  server.on("/", HTTP_GET, []() {
    server.send_P(200, "text/html", index_html);
  });

  server.on("/api/devices", HTTP_GET, []() {
    String json = "{\"master\":{\"voltage\":" + String(masterBatVoltage, 2) +
                  ",\"percent\":" + String(masterBatPercent) + "},\"devices\":[";
    for (int i = 0; i < NUM_SLAVES; i++) {
      json += "{\"id\":" + String(i) +
              ",\"type\":" + String((int)slaves[i].type) +
              ",\"name\":\"" + slaves[i].name + "\"" +
              ",\"online\":" + (slaves[i].online ? "true" : "false") +
              ",\"batV\":" + String(slaves[i].batVoltage, 2) +
              ",\"batPct\":" + String(slaves[i].batPercent) +
              ",\"hasBat\":" + (slaves[i].hasBatData ? "true" : "false") +
              ",\"servo\":" + String(slaves[i].servoAngle) +
              ",\"s0\":{\"mode\":" + String((int)slaves[i].strips[0].mode) +
              ",\"r\":" + String(slaves[i].strips[0].targetR) +
              ",\"g\":" + String(slaves[i].strips[0].targetG) +
              ",\"b\":" + String(slaves[i].strips[0].targetB) + "}";

      if (slaves[i].type == DEV_DOCK_SERVO) {
        json += ",\"s1\":{\"mode\":" + String((int)slaves[i].strips[1].mode) +
                ",\"r\":" + String(slaves[i].strips[1].targetR) +
                ",\"g\":" + String(slaves[i].strips[1].targetG) +
                ",\"b\":" + String(slaves[i].strips[1].targetB) + "}";
      }
      json += "}";
      if (i < NUM_SLAVES - 1) json += ",";
    }
    json += "]}";
    server.send(200, "application/json", json);
  });

  // Ustawienie stałego koloru (wyłącza sekwencje, miganie oraz syrenę)
  server.on("/set", HTTP_GET, []() {
    if (!server.hasArg("id") || !server.hasArg("r") || !server.hasArg("g") || !server.hasArg("b")) {
      server.send(400, "text/plain", "Bad Request");
      return;
    }

    int id = server.arg("id").toInt();
    int ch = server.hasArg("ch") ? server.arg("ch").toInt() : 0;

    if (id >= 0 && id < NUM_SLAVES && (ch == 0 || (ch == 1 && slaves[id].type == DEV_DOCK_SERVO))) {
      StripChannel &st = slaves[id].strips[ch];
      st.mode = MODE_SOLID;
      st.targetR = constrain(server.arg("r").toInt(), 0, 255);
      st.targetG = constrain(server.arg("g").toInt(), 0, 255);
      st.targetB = constrain(server.arg("b").toInt(), 0, 255);
      st.outR = st.targetR;
      st.outG = st.targetG;
      st.outB = st.targetB;

      transmitDeviceState(id);
      server.send(200, "text/plain", "OK");
    } else {
      server.send(400, "text/plain", "Invalid ID or Channel");
    }
  });

  // Miganie 1s ON / 1s OFF (tylko dla starszych odbiorników DEV_SINGLE_RGB)
  server.on("/blink", HTTP_GET, []() {
    if (!server.hasArg("id") || !server.hasArg("r") || !server.hasArg("g") || !server.hasArg("b")) {
      server.send(400, "text/plain", "Bad Request");
      return;
    }

    int id = server.arg("id").toInt();
    int ch = server.hasArg("ch") ? server.arg("ch").toInt() : 0;

    if (id >= 0 && id < NUM_SLAVES && slaves[id].type == DEV_SINGLE_RGB && ch == 0) {
      StripChannel &st = slaves[id].strips[0];
      st.mode = MODE_BLINK;
      st.targetR = constrain(server.arg("r").toInt(), 0, 255);
      st.targetG = constrain(server.arg("g").toInt(), 0, 255);
      st.targetB = constrain(server.arg("b").toInt(), 0, 255);
      st.animStep = 0;
      st.lastAnimTime = millis();
      st.outR = st.targetR;
      st.outG = st.targetG;
      st.outB = st.targetB;

      transmitDeviceState(id);
      server.send(200, "text/plain", "OK");
    } else {
      server.send(400, "text/plain", "Invalid ID or Unsupported Mode");
    }
  });

  // Przełączanie 4 sekwencji dla nowego Slave'a dokującego (num = 1..4)
  server.on("/seq", HTTP_GET, []() {
    if (!server.hasArg("id") || !server.hasArg("num")) {
      server.send(400, "text/plain", "Bad Request");
      return;
    }

    int id = server.arg("id").toInt();
    int ch = server.hasArg("ch") ? server.arg("ch").toInt() : 0;
    int num = server.arg("num").toInt();

    if (id >= 0 && id < NUM_SLAVES && slaves[id].type == DEV_DOCK_SERVO &&
        (ch == 0 || ch == 1) && (num >= 1 && num <= 4)) {
      StripChannel &st = slaves[id].strips[ch];
      EffectMode targetMode = (EffectMode)(MODE_SEQ_1 + (num - 1));

      if (st.mode == targetMode) {
        // Ponowne kliknięcie wyłącza sekwencję i wraca do koloru bazowego
        st.mode = MODE_SOLID;
        st.outR = st.targetR;
        st.outG = st.targetG;
        st.outB = st.targetB;
      } else {
        int seqIdx = num - 1;
        st.mode = targetMode;
        st.animStep = 0;
        st.lastAnimTime = millis();
        st.outR = DOCK_SEQUENCES[seqIdx][0].r;
        st.outG = DOCK_SEQUENCES[seqIdx][0].g;
        st.outB = DOCK_SEQUENCES[seqIdx][0].b;
      }

      transmitDeviceState(id);
      server.send(200, "text/plain", "OK");
    } else {
      server.send(400, "text/plain", "Invalid ID, Channel or Sequence");
    }
  });

  // Przełączanie trybu Syreny Policyjnej
  server.on("/siren", HTTP_GET, []() {
    if (!server.hasArg("id")) {
      server.send(400, "text/plain", "Bad Request");
      return;
    }

    int id = server.arg("id").toInt();
    int ch = server.hasArg("ch") ? server.arg("ch").toInt() : 0;

    if (id >= 0 && id < NUM_SLAVES && (ch == 0 || (ch == 1 && slaves[id].type == DEV_DOCK_SERVO))) {
      StripChannel &st = slaves[id].strips[ch];
      if (st.mode == MODE_SIREN) {
        st.mode = MODE_SOLID;
        st.outR = st.targetR;
        st.outG = st.targetG;
        st.outB = st.targetB;
      } else {
        st.mode = MODE_SIREN;
        st.animStep = 0;
        st.lastAnimTime = millis();
        st.outR = SIREN_PATTERN[0].r;
        st.outG = SIREN_PATTERN[0].g;
        st.outB = SIREN_PATTERN[0].b;
      }

      transmitDeviceState(id);
      server.send(200, "text/plain", "OK");
    } else {
      server.send(400, "text/plain", "Invalid ID or Channel");
    }
  });

  // Sterowanie pozycją serwomechanizmu (0° = Czerwony, 95° = Zielony)
  server.on("/servo", HTTP_GET, []() {
    if (!server.hasArg("id") || !server.hasArg("angle")) {
      server.send(400, "text/plain", "Bad Request");
      return;
    }

    int id = server.arg("id").toInt();
    int angle = constrain(server.arg("angle").toInt(), 0, 180);

    if (id >= 0 && id < NUM_SLAVES && slaves[id].type == DEV_DOCK_SERVO) {
      slaves[id].servoAngle = (uint8_t)angle;
      transmitDeviceState(id);
      server.send(200, "text/plain", "OK");
    } else {
      server.send(400, "text/plain", "Invalid ID or Device Type");
    }
  });

  server.begin();
  Serial.println("Serwer HTTP wystartował.");
}

void loop() {
  server.handleClient();
  unsigned long now = millis();

  // 1. Pomiar własnego akumulatora Mastera co 2 sekundy
  if (now - lastMasterBatTime >= 2000) {
    lastMasterBatTime = now;
    updateMasterBattery();
  }

  // 2. Obsługa aktywnych animacji i sekwencji dla wszystkich urządzeń
  for (int i = 0; i < NUM_SLAVES; i++) {
    int numChannels = (slaves[i].type == DEV_DOCK_SERVO) ? 2 : 1;
    bool stateChanged = false;

    for (int ch = 0; ch < numChannels; ch++) {
      StripChannel &st = slaves[i].strips[ch];

      if (st.mode == MODE_BLINK) {
        if (now - st.lastAnimTime >= BLINK_INTERVAL_MS) {
          st.lastAnimTime = now;
          st.animStep = (st.animStep == 0) ? 1 : 0;

          if (st.animStep == 0) {
            st.outR = st.targetR;
            st.outG = st.targetG;
            st.outB = st.targetB;
          } else {
            st.outR = 0;
            st.outG = 0;
            st.outB = 0;
          }
          stateChanged = true;
        }
      } else if (st.mode == MODE_SIREN) {
        if (now - st.lastAnimTime >= SIREN_PATTERN[st.animStep].duration) {
          st.animStep = (st.animStep + 1) % SIREN_FRAMES_COUNT;
          st.lastAnimTime = now;
          st.outR = SIREN_PATTERN[st.animStep].r;
          st.outG = SIREN_PATTERN[st.animStep].g;
          st.outB = SIREN_PATTERN[st.animStep].b;
          stateChanged = true;
        }
      } else if (st.mode >= MODE_SEQ_1 && st.mode <= MODE_SEQ_4) {
        int seqIdx = st.mode - MODE_SEQ_1;
        if (now - st.lastAnimTime >= DOCK_SEQUENCES[seqIdx][st.animStep].duration) {
          st.animStep = (st.animStep + 1) % DOCK_SEQ_FRAMES_COUNT;
          st.lastAnimTime = now;
          st.outR = DOCK_SEQUENCES[seqIdx][st.animStep].r;
          st.outG = DOCK_SEQUENCES[seqIdx][st.animStep].g;
          st.outB = DOCK_SEQUENCES[seqIdx][st.animStep].b;
          stateChanged = true;
        }
      }
    }

    if (stateChanged) {
      transmitDeviceState(i);
    }
  }

  // 3. Heartbeat co 3 sekundy (podtrzymuje stan i odświeża Online/Offline)
  if (now - lastPingTime >= PING_INTERVAL) {
    lastPingTime = now;
    for (int i = 0; i < NUM_SLAVES; i++) {
      bool anyAnimating = (slaves[i].strips[0].mode != MODE_SOLID) ||
                          (slaves[i].type == DEV_DOCK_SERVO && slaves[i].strips[1].mode != MODE_SOLID);
      if (!anyAnimating) {
        transmitDeviceState(i);
      }
    }
  }
}