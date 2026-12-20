/*
 * ============================================================
 * ESP32 DUAL-PLANE BMS GATEWAY  (rev 8)
 * AWS IoT Core (mTLS, 443 ALPN) + Local HMI + Nano UART link
 * ============================================================
 * Core 1 (loop)      : analog scan, protection, relays, HMI, Nano UART, diagnostics
 * Core 0 (cloudTask) : Wi-Fi supervision, NTP, TLS/MQTT, publish
 *
 * CHANGES IN THIS REVISION
 *   - Pack voltage = the scaled voltage at MUX1 C0 ((V(C0) - ref) x CELL_DIVIDER_RATIO).
 *     This is what the OLED, protection, power, the Nano frame and AWS call packVoltage.
 *     The A2 divider is still read as packVoltageA2 and is only a cross-check
 *     (FAULT_CELL_SENSOR if C0 and A2 differ by more than PACK_VS_TAP_MAX_ERR_V).
 *   - Cell 2 and cell 3 read negative, so both are multiplied by -1 (CELL2_SIGN, CELL3_SIGN)
 *     at the source: the OLED, protection, Nano frame and AWS all see the positive values.
 *   - The Nano frame carries pack voltage plus cellVoltage[0..2] separately.
 *   - secrets.h is gone: Wi-Fi credentials, AWS endpoint and certificates are now defined in
 *     the "CONNECTION SETTINGS" block below. Fill them in there. Do not share this file
 *     publicly once the password and the private key are in it.
 *   - The 3 WS2812 status LEDs are on the NANO (D13), not on the ESP32. The ESP32 no longer
 *     drives any LED pin; it sends "SET LEDS RRGGBB RRGGBB RRGGBB" (hex colour per LED) over
 *     the UART link whenever a colour changes, and again every 3 s. GPIO33 is now free.
 *   - MUX2 kept: S0=13 S1=12 S2=14 S3=27 SIG=26. MUX2 EN is NOT driven by the ESP32
 *     any more (GPIO25 is now the aux relay). Tie MUX2 EN (pin /E) to GND = always enabled.
 *   - Buzzer removed from the ESP32. The Nano owns the buzzer; the ESP32 sends
 *     "SET BUZZER 1" / "SET BUZZER 0" over the UART link.
 *   - DHT22 on GPIO32 (ambient temperature / humidity).
 *   - Aux relay module on GPIO25 (local button-less control: AWS "auxRelay", serial 'x').
 *   - Cell taps: ground-referenced cumulative taps, ratio 4.04, no C3 reference, no sign flips.
 *   - Wi-Fi: event logging with disconnect reason, boot scan, gentler reconnect, modem sleep off.
 *
 * DIAGNOSTICS (115200 baud USB serial)
 *   d dump now | v toggle [SCAN] lines | a toggle auto dump | i full I2C scan
 *   c I2C check now | r I2C bus recover | u UART check now | t DS18B20 raw
 *   x toggle aux relay | w Wi-Fi scan + status | h help
 *
 * NOTE: MUX2 SIG is on GPIO26 (ADC2). ADC2 cannot be read once Wi-Fi is
 * started, so MUX2 raw values are only available in the BOOT dump.
 * ============================================================
 */

#include <Arduino.h>
#include <Wire.h>
#include <Adafruit_ADS1X15.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <ArduinoJson.h>
#include <time.h>
#include <driver/gpio.h>
#include <OneWire.h>
#include <DallasTemperature.h>
#include <DHT.h>

/* ============================================================
 * CONNECTION SETTINGS  (replaces secrets.h)
 * ============================================================ */
/* Wi-Fi: 2.4 GHz only, names are case-sensitive */
#define WIFI_SSID_STR     "YOUR_WIFI_SSID"
#define WIFI_PASSWORD_STR "YOUR_WIFI_PASSWORD"

/* AWS IoT Core: Settings > Device data endpoint */
#define AWS_IOT_ENDPOINT  "xxxxxxxxxxxxxx-ats.iot.us-east-1.amazonaws.com"

/* Amazon Root CA 1 (public). Paste the contents of AmazonRootCA1.pem */
static const char AWS_CERT_CA[] PROGMEM = R"EOF(
-----BEGIN CERTIFICATE-----
PASTE_AMAZON_ROOT_CA_1_HERE
-----END CERTIFICATE-----
)EOF";

/* Device certificate from AWS IoT */
static const char AWS_CERT_CRT[] PROGMEM = R"EOF(
-----BEGIN CERTIFICATE-----
PASTE_NEW_DEVICE_CERT_HERE
-----END CERTIFICATE-----
)EOF";

/* Device private key from AWS IoT */
static const char AWS_CERT_PRIVATE[] PROGMEM = R"EOF(
-----BEGIN RSA PRIVATE KEY-----
PASTE_NEW_PRIVATE_KEY_HERE
-----END RSA PRIVATE KEY-----
)EOF";

#define DEVICE_ID "NANO_ESP_BMS_NODE_01"
#define AWS_IOT_PORT 443
#define AWS_IOT_TOPIC_TELEMETRY "telemetry/bms/node_01"
#define AWS_IOT_TOPIC_COMMANDS  "commands/bms/node_01"

/* ---------------- Diagnostic configuration ---------------- */
#define DIAG_RAW_VERBOSE_DEFAULT 1
#define DIAG_AUTO_DUMP_MS        10000
#define DIAG_BOOT_DUMP           1
#define I2C_CHECK_INTERVAL_MS    5000
#define I2C_RECOVER_AFTER_FAILS  3
#define UART_CHECK_INTERVAL_MS   5000
#define UART_CHECK_TIMEOUT_MS    1500
/* 1 = boot loopback test. Needs GPIO16 jumpered to GPIO17 and the Nano DISCONNECTED. */
#define UART_LOOPBACK_TEST       0
/* 1 = the Nano's "GET|SNAPSHOT" request lines count as "Nano alive" and are answered with an
 * immediate telemetry frame. Set 0 once the Nano runs the ACK protocol. */
#define NANO_ACCEPT_GET_SNAPSHOT 1

/* ---------------- DS18B20 (two 1-Wire buses, one sensor on each) ---------------- */
#define DS18B20_PIN_1          2
#define DS18B20_PIN_2          15
#define DS18B20_RESOLUTION     12
#define DS18B20_CONVERT_MS     800
#define DS18B20_PERIOD_MS      2000
#define DS18B20_REQUIRED       0
#define DS18B20_IN_PROTECTION  1

/* ---------------- DHT22 + aux relay ---------------- */
#define DHT_PIN                32      /* 10k pull-up DATA -> 3V3 on a bare sensor */
#define DHT_TYPE               DHT22
#define DHT_PERIOD_MS          2500
#define RELAY_AUX_PIN          25      /* relay module IN pin (coil powered from 5 V) */
#define RELAY_AUX_ACTIVE_LOW   1       /* most relay modules are active-low */

/* ---------------- Packed Nano frame (51 bytes) ---------------- */
#pragma pack(push, 1)
struct BmsTelemetryPayload {
    uint8_t  startByte;
    float    packVoltage;
    float    packCurrent;
    float    packPower;
    float    remainingCapacity;
    uint32_t cycleCount;
    float    cellVoltage[3];
    float    temperature[3];
    uint8_t  soc;
    uint16_t faultFlags;
    uint16_t statusFlags;
    uint8_t  checksum;
} __attribute__((packed));
#pragma pack(pop)
static_assert(sizeof(BmsTelemetryPayload) == 51, "BmsTelemetryPayload must be 51 bytes");

/* ---------------- Pins ---------------- */
#define UART_BAUD   38400
#define UART_RX_PIN 16      /* Nano TX is 5 V: level-shift (1k/2k divider) */
#define UART_TX_PIN 17

#define I2C_SDA       21
#define I2C_SCL       22
#define ADS1115_ADDR  0x48
#define OLED_ADDR     0x3C
#define OLED_WIDTH    128
#define OLED_HEIGHT   64

#define ADS_CH_A0    0   /* current sensor */
#define ADS_CH_A1    1   /* aux (unused by firmware, dumped for diagnostics) */
#define ADS_CH_A2    2   /* pack divider   */
#define ADS_CH_MUX   3   /* MUX1 SIG       */

#define ADC_MUX_SWITCH_US  2500U
#define ADC_SAMPLES        4

#define MUX1_S0 4
#define MUX1_S1 5
#define MUX1_S2 18
#define MUX1_S3 19
#define MUX1_EN_PIN  23

#define MUX2_S0 13
#define MUX2_S1 12          /* GPIO12 is a strapping pin: must be LOW at boot */
#define MUX2_S2 14
#define MUX2_S3 27
#define MUX2_SIG_PIN 26     /* ADC2: unusable with Wi-Fi. MUX2 EN is tied to GND (no GPIO). */

/* HMI: buttons on input-only pins (external 10k pull-ups to 3V3). No buzzer and no LEDs here: both are on the Nano. */
#define BTN_UP_PIN      36
#define BTN_DOWN_PIN    39
#define BTN_SELECT_PIN  34
#define BTN_ACK_PIN     35
#define LED_COUNT       3   /* 3 WS2812 LEDs, wired to Nano D13 (commanded over UART) */

#define MUX_CH_CELL0 0
#define MUX_CH_CELL1 1
#define MUX_CH_CELL2 2
#define MUX_CH_RTD0  4
#define MUX_CH_RTD1  5
#define MUX_CH_RTD2  6
#define MUX2_CH_CELL0_GND 0
#define MUX2_CH_CELL1_GND 1
#define MUX2_CH_CELL2_GND 2

/*
 * CELL_TAP_CUMULATIVE = 1 : MUX1 C0/C1/C2 carry cumulative taps (4.2 / 8.4 / 12.6 V full)
 *   through three identical dividers referenced to pack negative; cells by subtraction.
 */
#define CELL_TAP_CUMULATIVE 1

/* ---------------- Scaling ---------------- */
/* A2 pack divider: 12.00 V in -> 2.99 V out */
#define PACK_DIVIDER_RATIO (12.00f / 2.99f)
/* Tap dividers: 12.6 V -> 3.12 V, 8.4 V -> 2.08 V, 4.2 V -> 1.04 V  => ratio 4.04 */
#define CELL_DIVIDER_RATIO 4.04f
/* Ground-referenced taps: no common-positive reference channel. */
#define CELL_USE_REF       0
#define CELL_REF_CHANNEL   3

/* Current sensor. Set these for YOUR sensor. */
#define CURRENT_INPUT_DIVIDER 1.0f
#define CURRENT_AMP_PER_VOLT  10.0f
#define CURRENT_ZERO_PIN_DEFAULT 2.50f
#define CURRENT_PIN_MIN_V   0.05f
#define CURRENT_PIN_MAX_V   3.25f
constexpr uint8_t CURRENT_ZERO_CAL_SAMPLES = 16;
constexpr float   CURRENT_ZERO_CAL_MIN_V   = 0.50f;
constexpr float   CURRENT_ZERO_CAL_MAX_V   = 3.00f;

#define RTD_OFFSET_C      -20.0f
#define RTD_DEG_PER_VOLT   30.0f

#define MIN_PACK_VOLTS   5.0f
#define MIN_CELL_VOLTS   1.0f
#define PACK_VS_TAP_MAX_ERR_V 0.60f

#define BATTERY_DESIGN_CAPACITY_AH 10.0f

/* Protection thresholds (3S Li-ion class, verify against pack datasheet) */
#define CELL_OV_VOLT      4.25f
#define CELL_UV_VOLT      2.80f
#define PACK_OV_VOLT      12.80f
#define PACK_UV_VOLT      9.00f
#define CHARGE_OC_AMP     10.00f
#define DISCHARGE_OC_AMP  20.00f
#define SHORT_AMP         40.00f
#define CHARGE_OT_C       45.0f
#define DISCHARGE_OT_C    60.0f
#define CHARGE_UT_C       0.0f
#define RTD_OPEN_VOLT     0.05f

/* Nano link supervision (Nano sends a line containing "ACK") */
#define NANO_LINK_FAULT_ENABLE 1
constexpr uint32_t NANO_ACK_TIMEOUT_MS = 5000;
constexpr uint32_t NANO_STARTUP_GRACE_MS = 10000;

/* ---------------- Faults / status ---------------- */
enum FaultFlags : uint16_t {
    FAULT_NONE           = 0,
    FAULT_CELL_OV        = (1 << 0),
    FAULT_CELL_UV        = (1 << 1),
    FAULT_PACK_OV        = (1 << 2),
    FAULT_PACK_UV        = (1 << 3),
    FAULT_CHARGE_OC      = (1 << 4),
    FAULT_DISCHARGE_OC   = (1 << 5),
    FAULT_SHORT          = (1 << 6),
    FAULT_CHARGE_OT      = (1 << 7),
    FAULT_DISCHARGE_OT   = (1 << 8),
    FAULT_CHARGE_UT      = (1 << 9),
    FAULT_TEMP_SENSOR    = (1 << 10),
    FAULT_CELL_SENSOR    = (1 << 11),
    FAULT_CURRENT_SENSOR = (1 << 12),
    FAULT_CONFIG         = (1 << 13),
    FAULT_NANO_LINK      = (1 << 14)
};

enum StatusFlags : uint16_t {
    STATUS_CHARGER_RELAY   = (1 << 0),
    STATUS_LOAD_RELAY      = (1 << 1),
    STATUS_CHARGER_DETECT  = (1 << 2),
    STATUS_LOAD_DETECT     = (1 << 3),
    STATUS_CHARGING        = (1 << 4),
    STATUS_WIFI            = (1 << 5),
    STATUS_AWS             = (1 << 6),
    STATUS_NANO            = (1 << 7),
    STATUS_AUX_RELAY       = (1 << 8)
};

#define SENSOR_FAULTS (FAULT_TEMP_SENSOR | FAULT_CELL_SENSOR | FAULT_CURRENT_SENSOR | FAULT_CONFIG | FAULT_NANO_LINK)
#define CHARGE_BLOCK_MASK  (FAULT_CELL_OV | FAULT_PACK_OV | FAULT_CHARGE_OC | FAULT_SHORT | \
                            FAULT_CHARGE_OT | FAULT_CHARGE_UT | SENSOR_FAULTS)
#define LOAD_BLOCK_MASK    (FAULT_CELL_UV | FAULT_PACK_UV | FAULT_DISCHARGE_OC | FAULT_SHORT | \
                            FAULT_DISCHARGE_OT | SENSOR_FAULTS)

/* ---------------- State ---------------- */
struct BmsState {
    float packVoltage, packCurrent, packPower;
    float packVoltageA2;          /* A2 divider reading: cross-check only */
    uint8_t soc;
    float remainingCapacity;
    uint32_t cycleCount;
    float cellVoltage[3];
    float maxCellVoltage, minCellVoltage, cellDelta;
    float temperature[3];
    float dsTemp[2];
    bool  dsValid[2];
    float ambientC, humidity;
    bool  dhtValid;
    bool  auxRelay;
    bool chargerRelay, loadRelay, chargerDetected, loadDetected, charging;
    bool cellCharging[3], cellFull[3];
    uint16_t faultFlags;
    float ampHoursIn, ampHoursOut, energyInWh, energyOutWh;
    float fullCapacityAh, soh;
    uint32_t faultCount, lastFaultTime;
    uint16_t lastFaultFlags;
    bool bmsOnline, esp32Online, wifiOnline, awsOnline;
};
static BmsState bms;

/* Cross-core shared data */
static SemaphoreHandle_t g_snapMutex;
static BmsState  g_snap;
static uint16_t  g_snapStatus = 0;
static volatile bool g_wifiUp = false;
static volatile bool g_awsUp  = false;
static volatile int8_t g_reqCharger = -1;  /* -1 none, 0 off, 1 on */
static volatile int8_t g_reqLoad    = -1;
static volatile int8_t g_reqAux     = -1;
static volatile bool   g_reqMute    = false;

/* Peripherals */
HardwareSerial NanoUART(2);
WiFiClientSecure netClient;
PubSubClient mqttClient(netClient);
Adafruit_ADS1115 ads;
Adafruit_SSD1306 display(OLED_WIDTH, OLED_HEIGHT, &Wire, -1);
static DHT dht(DHT_PIN, DHT_TYPE);
static const char *AWS_ALPN_PROTOS[] = { "x-amzn-mqtt-ca", nullptr };

/* Timing */
constexpr uint16_t RX_BUFFER_SIZE = 128;
static char rxBuffer[RX_BUFFER_SIZE];
static uint16_t rxIndex = 0;
constexpr uint32_t ANALOG_READ_INTERVAL_MS = 1000;
constexpr uint32_t AWS_PUBLISH_INTERVAL_MS = 15000;
constexpr uint32_t OLED_REFRESH_MS = 250;
constexpr uint32_t HMI_POLL_MS     = 20;
constexpr uint32_t LED_REFRESH_MS  = 100;
constexpr uint32_t NANO_TX_INTERVAL_MS = 1000;
constexpr uint32_t BUZZER_REFRESH_MS   = 3000;   /* resend buzzer state to the Nano */
constexpr uint32_t MQTT_RECONNECT_MS   = 5000;
static uint32_t lastAnalogRead = 0, lastEnergyMs = 0, lastOledMs = 0,
                lastHmiMs = 0, lastLedMs = 0, lastNanoTxMs = 0, lastNanoAckMs = 0,
                lastI2cCheckMs = 0, lastAutoDumpMs = 0, lastDhtMs = 0, lastBuzzTxMs = 0;

static float    g_currentZeroPin = CURRENT_ZERO_PIN_DEFAULT;
static uint16_t g_prevFaultFlags = 0;
static uint16_t g_cfgFaults = 0;
static bool     g_adsOk = false;
static bool     g_oledOk = false;
static bool     g_wifiStarted = false;   /* ADC2 (MUX2 SIG) unusable once true */
static uint8_t  g_i2cFails = 0;

enum OledPage : uint8_t { PAGE_OVERVIEW = 0, PAGE_CELLS, PAGE_TEMP, PAGE_ENERGY, PAGE_CLOUD, PAGE_DIAG, PAGE_COUNT };
static uint8_t g_oledPage = PAGE_OVERVIEW;
static bool g_buzzerLatched = false, g_buzzerMuted = false, g_buzzerSent = false;
static bool g_btnPrev[4] = {true, true, true, true};
static uint32_t g_btnDebounceMs[4] = {0, 0, 0, 0};

/* Raw capture of the last normal scan */
enum RawIdx : uint8_t { RAW_A0 = 0, RAW_A2, RAW_TAP0, RAW_TAP1, RAW_TAP2, RAW_RTD0, RAW_RTD1, RAW_RTD2, RAW_REF, RAW_N };
struct RawCapture { float cnt[RAW_N]; float volt[RAW_N]; };
static RawCapture g_raw;
static float g_tapScaled[3];
static bool g_diagVerbose = DIAG_RAW_VERBOSE_DEFAULT;
static bool g_dgAuto = (DIAG_AUTO_DUMP_MS > 0);

/* UART link statistics */
struct UartStats {
    uint32_t rxBytes, rxBadBytes, rxLines, ackLines, reqLines, txFrames, txCmds;
    uint32_t lastRxMs, lastAckMs, lastLatencyMs;
    uint32_t pass, fail, consecFail;
    uint32_t pingSentMs, lastCheckMs, ackAtPing, rxAtPing;
    bool pending, lastOk;
};
static UartStats g_u;
static bool g_snapReq = false;

/* ---------------- Helpers ---------------- */
static uint8_t xorChecksum(const uint8_t* d, size_t n) {
    uint8_t x = 0;
    for (size_t i = 0; i < n; i++) x ^= d[i];
    return x;
}
static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

static void bitsStr(uint8_t v, char* out) {      /* 4 bits, MSB (S3) first */
    for (int i = 0; i < 4; i++) out[i] = ((v >> (3 - i)) & 1) ? '1' : '0';
    out[4] = '\0';
}

/* ============================================================
 * ANALOG FRONT END
 * ============================================================ */
static float readAdcChannel(uint8_t ch, float* avgCounts = nullptr) {
    (void)ads.readADC_SingleEnded(ch);          /* discard: input settling after channel change */
    int32_t csum = 0;
    float vsum = 0.0f;
    for (uint8_t i = 0; i < ADC_SAMPLES; i++) {
        const int16_t c = ads.readADC_SingleEnded(ch);
        csum += c;
        vsum += ads.computeVolts(c);
    }
    if (avgCounts) *avgCounts = (float)csum / (float)ADC_SAMPLES;
    return vsum / (float)ADC_SAMPLES;
}

static void mux1SetAddress(uint8_t c) {
    digitalWrite(MUX1_S0, c & 1); digitalWrite(MUX1_S1, (c >> 1) & 1);
    digitalWrite(MUX1_S2, (c >> 2) & 1); digitalWrite(MUX1_S3, (c >> 3) & 1);
}
static void mux2SetAddress(uint8_t c) {
    digitalWrite(MUX2_S0, c & 1); digitalWrite(MUX2_S1, (c >> 1) & 1);
    digitalWrite(MUX2_S2, (c >> 2) & 1); digitalWrite(MUX2_S3, (c >> 3) & 1);
}
static uint8_t mux1ReadbackAddress() {
    return (uint8_t)(digitalRead(MUX1_S0) | (digitalRead(MUX1_S1) << 1) |
                     (digitalRead(MUX1_S2) << 2) | (digitalRead(MUX1_S3) << 3));
}
static uint8_t mux2ReadbackAddress() {
    return (uint8_t)(digitalRead(MUX2_S0) | (digitalRead(MUX2_S1) << 1) |
                     (digitalRead(MUX2_S2) << 2) | (digitalRead(MUX2_S3) << 3));
}

static float readPrimaryMux(uint8_t channel, float* cnt = nullptr) {
    digitalWrite(MUX1_EN_PIN, LOW);
    mux1SetAddress(channel);
    delayMicroseconds(ADC_MUX_SWITCH_US);
    return readAdcChannel(ADS_CH_MUX, cnt);
}

#if !CELL_TAP_CUMULATIVE
/* MUX2 EN is hard-wired to GND, so MUX2 is always enabled; only its address is set here. */
static float readCellWithMuxGround(uint8_t cellCh, uint8_t gndCh, float* cnt = nullptr) {
    digitalWrite(MUX1_EN_PIN, LOW);
    mux1SetAddress(cellCh);
    mux2SetAddress(gndCh);
    delayMicroseconds(ADC_MUX_SWITCH_US);
    return readAdcChannel(ADS_CH_MUX, cnt);
}
#endif

/* Current polarity: -1.0f flips a reversed sensor. After the flip: positive = charging. */
#define PACK_CURRENT_SIGN  (1.0f)
/* Cell polarity: cell 2 and cell 3 read negative, so they are multiplied by -1 here, before
 * protection, the OLED, the Nano frame and AWS see them. */
#define CELL1_SIGN         (1.0f)
#define CELL2_SIGN         (-1.0f)
#define CELL3_SIGN         (1.0f)

static float currentFromPinVolts(float pinV) {
    return PACK_CURRENT_SIGN * (pinV - g_currentZeroPin) * CURRENT_INPUT_DIVIDER * CURRENT_AMP_PER_VOLT;
}
static float rtdFromMuxVolts(float v) { return RTD_OFFSET_C + v * RTD_DEG_PER_VOLT; }

/* Call ONLY with charger and load relays open. */
static bool calibrateCurrentZero() {
    float sum = 0.0f;
    for (uint8_t i = 0; i < CURRENT_ZERO_CAL_SAMPLES; i++) {
        sum += readAdcChannel(ADS_CH_A0);
        delay(5);
    }
    const float z = sum / (float)CURRENT_ZERO_CAL_SAMPLES;
    if (z >= CURRENT_ZERO_CAL_MIN_V && z <= CURRENT_ZERO_CAL_MAX_V) {
        g_currentZeroPin = z;
        Serial.printf("[I-CAL] A0 idle = %.3f V (installed)\n", z);
        return true;
    }
    Serial.printf("[I-CAL] A0 idle = %.3f V out of window, keeping %.3f V\n", z, g_currentZeroPin);
    return false;
}

static void scanAnalogFrontEnd() {
    if (!g_adsOk) {
        bms.faultFlags |= FAULT_CONFIG;
        return;
    }
    float c, v;

    v = readAdcChannel(ADS_CH_A2, &c);
    g_raw.cnt[RAW_A2] = c; g_raw.volt[RAW_A2] = v;
    bms.packVoltageA2 = v * PACK_DIVIDER_RATIO;   /* cross-check only; packVoltage = cell sum below */

    const float iPin = readAdcChannel(ADS_CH_A0, &c);
    g_raw.cnt[RAW_A0] = c; g_raw.volt[RAW_A0] = iPin;
    bms.packCurrent = currentFromPinVolts(iPin);
    if (iPin < CURRENT_PIN_MIN_V || iPin > CURRENT_PIN_MAX_V) {
        bms.faultFlags |= FAULT_CURRENT_SENSOR;
    }

    const uint8_t cellCh[3] = {MUX_CH_CELL0, MUX_CH_CELL1, MUX_CH_CELL2};
    const uint8_t rtdCh[3]  = {MUX_CH_RTD0, MUX_CH_RTD1, MUX_CH_RTD2};

#if CELL_TAP_CUMULATIVE
    float tap[3];
    float refV = 0.0f;
#if CELL_USE_REF
    refV = readPrimaryMux(CELL_REF_CHANNEL, &c);
    g_raw.cnt[RAW_REF] = c; g_raw.volt[RAW_REF] = refV;
#endif
    for (uint8_t i = 0; i < 3; i++) {
        v = readPrimaryMux(cellCh[i], &c);
        g_raw.cnt[RAW_TAP0 + i] = c; g_raw.volt[RAW_TAP0 + i] = v;
        tap[i] = (v - refV) * CELL_DIVIDER_RATIO;
        g_tapScaled[i] = tap[i];
    }
    bms.cellVoltage[0] = tap[0];
    bms.cellVoltage[1] = tap[1] - tap[0];
    bms.cellVoltage[2] = tap[2] - tap[1];
#else
    const uint8_t gndCh[3] = {MUX2_CH_CELL0_GND, MUX2_CH_CELL1_GND, MUX2_CH_CELL2_GND};
    for (uint8_t i = 0; i < 3; i++) {
        v = readCellWithMuxGround(cellCh[i], gndCh[i], &c);
        g_raw.cnt[RAW_TAP0 + i] = c; g_raw.volt[RAW_TAP0 + i] = v;
        bms.cellVoltage[i] = v * CELL_DIVIDER_RATIO;
        g_tapScaled[i] = bms.cellVoltage[i];
    }
#endif
    bms.cellVoltage[0] *= CELL1_SIGN;
    bms.cellVoltage[1] *= CELL2_SIGN;
    bms.cellVoltage[2] *= CELL3_SIGN;
    for (uint8_t i = 0; i < 3; i++) {
        if (bms.cellVoltage[i] < MIN_CELL_VOLTS) bms.faultFlags |= FAULT_CELL_SENSOR;
    }

    /* Pack voltage = scaled voltage at MUX1 C0. */
    bms.packVoltage = g_tapScaled[0];
    if (fabsf(bms.packVoltage - bms.packVoltageA2) > PACK_VS_TAP_MAX_ERR_V) {
        bms.faultFlags |= FAULT_CELL_SENSOR;       /* C0 must agree with the A2 divider */
    }

    for (uint8_t i = 0; i < 3; i++) {
        const float tv = readPrimaryMux(rtdCh[i], &c);
        g_raw.cnt[RAW_RTD0 + i] = c; g_raw.volt[RAW_RTD0 + i] = tv;
        bms.temperature[i] = rtdFromMuxVolts(tv);
        if (tv < RTD_OPEN_VOLT) bms.faultFlags |= FAULT_TEMP_SENSOR;
    }

    digitalWrite(MUX1_EN_PIN, HIGH);

    if (bms.packVoltage < MIN_PACK_VOLTS) bms.faultFlags |= FAULT_CELL_SENSOR;
}

static void printRawCapture() {
    Serial.printf("[SCAN] ADS A0(I)    cnt=%8.1f V=%7.4f | A2(pack) cnt=%8.1f V=%7.4f\n",
                  g_raw.cnt[RAW_A0], g_raw.volt[RAW_A0], g_raw.cnt[RAW_A2], g_raw.volt[RAW_A2]);
#if CELL_USE_REF
    Serial.printf("[SCAN] MUX1 C%u (ref, common +) cnt=%8.1f V=%7.4f\n",
                  CELL_REF_CHANNEL, g_raw.cnt[RAW_REF], g_raw.volt[RAW_REF]);
#endif
    for (uint8_t i = 0; i < 3; i++) {
        const float ref = CELL_USE_REF ? g_raw.volt[RAW_REF] : 0.0f;
        Serial.printf("[SCAN] MUX1 C%u cnt=%8.1f V=%7.4f  ref=%7.4f V  x%.3f => tap %7.3f V\n",
                      i, g_raw.cnt[RAW_TAP0 + i], g_raw.volt[RAW_TAP0 + i],
                      ref, CELL_DIVIDER_RATIO, g_tapScaled[i]);
    }
    Serial.printf("[SCAN] MUX1 C4..C6 RTD1 %8.1f/%7.4fV %6.1fC  RTD2 %8.1f/%7.4fV %6.1fC  RTD3 %8.1f/%7.4fV %6.1fC\n",
                  g_raw.cnt[RAW_RTD0], g_raw.volt[RAW_RTD0], bms.temperature[0],
                  g_raw.cnt[RAW_RTD1], g_raw.volt[RAW_RTD1], bms.temperature[1],
                  g_raw.cnt[RAW_RTD2], g_raw.volt[RAW_RTD2], bms.temperature[2]);
    Serial.printf("[SCAN] => Vpack(C0)=%.3f V (A2 check %.3f V) cells=%.3f/%.3f/%.3f I=%+.3fA flt=0x%04X\n",
                  bms.packVoltage, bms.packVoltageA2,
                  bms.cellVoltage[0], bms.cellVoltage[1], bms.cellVoltage[2],
                  bms.packCurrent, bms.faultFlags);
}

/* ============================================================
 * DERIVED VALUES / PROTECTION
 * ============================================================ */
static void updateDerivedValues() {
    bms.maxCellVoltage = bms.minCellVoltage = bms.cellVoltage[0];
    for (uint8_t i = 1; i < 3; i++) {
        if (bms.cellVoltage[i] > bms.maxCellVoltage) bms.maxCellVoltage = bms.cellVoltage[i];
        if (bms.cellVoltage[i] < bms.minCellVoltage) bms.minCellVoltage = bms.cellVoltage[i];
    }
    bms.cellDelta = bms.maxCellVoltage - bms.minCellVoltage;
    bms.packPower = bms.packVoltage * bms.packCurrent;
    bms.charging = bms.packCurrent > 0.15f;
    bms.chargerDetected = bms.charging || bms.chargerRelay;
    bms.loadDetected = bms.packCurrent < -0.15f || bms.loadRelay;

    for (uint8_t i = 0; i < 3; i++) {
        bms.cellFull[i] = bms.cellVoltage[i] >= 4.18f;
        bms.cellCharging[i] = bms.charging && !bms.cellFull[i];
    }

    if (bms.fullCapacityAh < 0.1f) bms.fullCapacityAh = BATTERY_DESIGN_CAPACITY_AH;
    bms.soh = clampf((bms.fullCapacityAh / BATTERY_DESIGN_CAPACITY_AH) * 100.0f, 0.0f, 110.0f);
    bms.soc = (uint8_t)clampf((bms.remainingCapacity / bms.fullCapacityAh) * 100.0f, 0.0f, 100.0f);

    bms.esp32Online = true;
    bms.wifiOnline = g_wifiUp;
    bms.awsOnline  = g_awsUp;
}

static void evaluateProtection() {
    uint16_t f = bms.faultFlags & SENSOR_FAULTS;

    if (bms.maxCellVoltage > CELL_OV_VOLT) f |= FAULT_CELL_OV;
    if (bms.minCellVoltage < CELL_UV_VOLT && bms.minCellVoltage > 0.5f) f |= FAULT_CELL_UV;
    if (bms.packVoltage > PACK_OV_VOLT) f |= FAULT_PACK_OV;
    if (bms.packVoltage < PACK_UV_VOLT && bms.packVoltage > MIN_PACK_VOLTS) f |= FAULT_PACK_UV;

    if (bms.packCurrent > CHARGE_OC_AMP) f |= FAULT_CHARGE_OC;
    if (bms.packCurrent < -DISCHARGE_OC_AMP) f |= FAULT_DISCHARGE_OC;
    if (fabsf(bms.packCurrent) > SHORT_AMP) f |= FAULT_SHORT;

    float tmax = bms.temperature[0], tmin = bms.temperature[0];
    for (uint8_t i = 1; i < 3; i++) {
        if (bms.temperature[i] > tmax) tmax = bms.temperature[i];
        if (bms.temperature[i] < tmin) tmin = bms.temperature[i];
    }
#if DS18B20_IN_PROTECTION
    for (uint8_t i = 0; i < 2; i++) {
        if (!bms.dsValid[i]) continue;
        if (bms.dsTemp[i] > tmax) tmax = bms.dsTemp[i];
        if (bms.dsTemp[i] < tmin) tmin = bms.dsTemp[i];
    }
#endif
    if (bms.charging && tmax > CHARGE_OT_C) f |= FAULT_CHARGE_OT;
    if (!bms.charging && tmax > DISCHARGE_OT_C) f |= FAULT_DISCHARGE_OT;
    if (bms.charging && tmin < CHARGE_UT_C) f |= FAULT_CHARGE_UT;

    bms.faultFlags = f;
}

static void updateFaultHistory() {
    const uint16_t newly = (uint16_t)(bms.faultFlags & (uint16_t)~g_prevFaultFlags);
    if (newly) {
        bms.faultCount++;
        bms.lastFaultFlags = newly;
        time_t now = time(nullptr);
        bms.lastFaultTime = (now > 1600000000) ? (uint32_t)now : millis() / 1000;
        g_buzzerLatched = true;
        g_buzzerMuted = false;
        Serial.printf("[FAULT] new=0x%04X all=0x%04X\n", newly, bms.faultFlags);
    }
    if (bms.faultFlags == FAULT_NONE) g_buzzerLatched = false;
    g_prevFaultFlags = bms.faultFlags;
}

static void integrateEnergy(float dtSec) {
    if (dtSec <= 0.0f || dtSec > 5.0f) return;
    const float i = bms.packCurrent;
    const float dAh = (i * dtSec) / 3600.0f;
    const float dWh = (bms.packPower * dtSec) / 3600.0f;
    if (i > 0.02f) {
        bms.ampHoursIn += dAh;
        bms.energyInWh += dWh;
    } else if (i < -0.02f) {
        bms.ampHoursOut += -dAh;
        bms.energyOutWh += -dWh;
    } else {
        return;
    }
    bms.remainingCapacity = clampf(bms.remainingCapacity + dAh, 0.0f, bms.fullCapacityAh * 1.05f);
    bms.cycleCount = (uint32_t)(bms.ampHoursOut / bms.fullCapacityAh);
}

static float socFromRestingCellVolts(float v) {
    static const float V[] = {3.00f, 3.30f, 3.60f, 3.70f, 3.80f, 3.90f, 4.00f, 4.10f, 4.20f};
    static const float S[] = {0.0f,  5.0f, 20.0f, 40.0f, 60.0f, 75.0f, 85.0f, 93.0f, 100.0f};
    if (v <= V[0]) return 0.0f;
    if (v >= V[8]) return 100.0f;
    for (int i = 1; i < 9; i++) {
        if (v <= V[i]) return S[i-1] + (S[i] - S[i-1]) * (v - V[i-1]) / (V[i] - V[i-1]);
    }
    return 100.0f;
}

/* ============================================================
 * NANO LINK + RELAY CONTROL (main thread only)
 * ============================================================ */
static void sendAsciiCommandToNano(const char* cmd, bool quiet = false) {
    NanoUART.println(cmd);
    g_u.txCmds++;
    if (!quiet) Serial.printf("[NANO TX] %s\n", cmd);
}

static uint16_t packStatusFlags() {
    uint16_t s = 0;
    if (bms.chargerRelay)    s |= STATUS_CHARGER_RELAY;
    if (bms.loadRelay)       s |= STATUS_LOAD_RELAY;
    if (bms.chargerDetected) s |= STATUS_CHARGER_DETECT;
    if (bms.loadDetected)    s |= STATUS_LOAD_DETECT;
    if (bms.charging)        s |= STATUS_CHARGING;
    if (bms.wifiOnline)      s |= STATUS_WIFI;
    if (bms.awsOnline)       s |= STATUS_AWS;
    if (bms.bmsOnline)       s |= STATUS_NANO;
    if (bms.auxRelay)        s |= STATUS_AUX_RELAY;
    return s;
}

/* 1 = DS18B20 values shown/sent to the displays as absolute values. Protection and AWS use signed. */
#define DS_DISPLAY_ABS 1
static inline float dsShown(float t) { return DS_DISPLAY_ABS ? fabsf(t) : t; }

static void sendSnapshotToNano() {
    BmsTelemetryPayload tx = {};
    tx.startByte = 0xAA;
    tx.packVoltage = bms.packVoltage;            /* scaled voltage at MUX1 C0 */
    tx.packCurrent = bms.packCurrent;
    tx.packPower = bms.packPower;
    tx.remainingCapacity = bms.remainingCapacity;
    tx.cycleCount = bms.cycleCount;
    for (uint8_t i = 0; i < 3; i++) {
        tx.cellVoltage[i] = bms.cellVoltage[i];
    }
    /* Nano temperature page: slot 1/2 = DS18B20 #1/#2, slot 3 = DHT22 ambient. Invalid = 0. */
    tx.temperature[0] = bms.dsValid[0] ? dsShown(bms.dsTemp[0]) : 0.0f;
    tx.temperature[1] = bms.dsValid[1] ? dsShown(bms.dsTemp[1]) : 0.0f;
    tx.temperature[2] = bms.dhtValid ? bms.ambientC : 0.0f;
    tx.soc = bms.soc;
    tx.faultFlags = bms.faultFlags;
    tx.statusFlags = packStatusFlags();
    tx.checksum = xorChecksum(reinterpret_cast<const uint8_t*>(&tx), sizeof(tx) - 1);
    NanoUART.write(reinterpret_cast<const uint8_t*>(&tx), sizeof(tx));
    g_u.txFrames++;
}

/* Single gate for every relay change. Turning OFF is always allowed. */
static void setRelay(bool charger, bool on) {
    if (on) {
        const uint16_t mask = charger ? CHARGE_BLOCK_MASK : LOAD_BLOCK_MASK;
        if (bms.faultFlags & mask) {
            Serial.printf("[RELAY] %s ON refused, faults=0x%04X\n",
                          charger ? "CHARGER" : "LOAD", bms.faultFlags & mask);
            return;
        }
    }
    if (charger) {
        bms.chargerRelay = on;
        sendAsciiCommandToNano(on ? "SET CHARGER 1" : "SET CHARGER 0");
    } else {
        bms.loadRelay = on;
        sendAsciiCommandToNano(on ? "SET LOAD 1" : "SET LOAD 0");
    }
}

/* Aux relay module on GPIO25 (local to the ESP32). */
static void auxRelaySet(bool on) {
    bms.auxRelay = on;
    const bool level = on ? !RELAY_AUX_ACTIVE_LOW : RELAY_AUX_ACTIVE_LOW;
    digitalWrite(RELAY_AUX_PIN, level ? HIGH : LOW);
    Serial.printf("[AUX] relay %s\n", on ? "ON" : "OFF");
}

static void applyRequests() {
    const int8_t c = g_reqCharger, l = g_reqLoad, a = g_reqAux;
    if (c >= 0) { g_reqCharger = -1; setRelay(true,  c == 1); }
    if (l >= 0) { g_reqLoad    = -1; setRelay(false, l == 1); }
    if (a >= 0) { g_reqAux     = -1; auxRelaySet(a == 1); }
    if (g_reqMute) {
        g_reqMute = false;
        g_buzzerMuted = true;
        g_buzzerLatched = false;
    }
}

static void enforceRelays() {
    if (bms.chargerRelay && (bms.faultFlags & CHARGE_BLOCK_MASK)) {
        Serial.println(F("[TRIP] charger opened"));
        setRelay(true, false);
    }
    if (bms.loadRelay && (bms.faultFlags & LOAD_BLOCK_MASK)) {
        Serial.println(F("[TRIP] load opened"));
        setRelay(false, false);
    }
}

/* Buzzer lives on the Nano: send the wanted state on change, and refresh every few seconds
 * so a Nano reset cannot leave it in the wrong state. */
static void updateBuzzer() {
    const bool want = g_buzzerLatched && !g_buzzerMuted && bms.faultFlags;
    const uint32_t now = millis();
    if (want != g_buzzerSent || (now - lastBuzzTxMs) >= BUZZER_REFRESH_MS) {
        const bool changed = (want != g_buzzerSent);
        lastBuzzTxMs = now;
        g_buzzerSent = want;
        sendAsciiCommandToNano(want ? "SET BUZZER 1" : "SET BUZZER 0", !changed);
    }
}

static void pollNanoUart() {
    while (NanoUART.available()) {
        const uint8_t b = (uint8_t)NanoUART.read();
        const uint32_t now = millis();
        g_u.rxBytes++;
        g_u.lastRxMs = now;
        if (!(b == '\n' || b == '\r' || (b >= 0x20 && b < 0x7F))) g_u.rxBadBytes++;

        const char c = (char)b;
        if (c == '\n' || c == '\r') {
            if (rxIndex == 0) continue;
            rxBuffer[rxIndex] = '\0';
            g_u.rxLines++;
            Serial.printf("[NANO RX] %s\n", rxBuffer);
            if (strstr(rxBuffer, "ACK")) {
                bms.bmsOnline = true;
                lastNanoAckMs = now;
                g_u.ackLines++;
                g_u.lastAckMs = now;
            }
#if NANO_ACCEPT_GET_SNAPSHOT
            if (strstr(rxBuffer, "GET|SNAPSHOT")) {
                g_u.reqLines++;
                g_snapReq = true;
                bms.bmsOnline = true;
                lastNanoAckMs = now;
                g_u.ackLines++;
                g_u.lastAckMs = now;
            }
#endif
            if (strstr(rxBuffer, "CHARGER=1")) bms.chargerRelay = true;
            if (strstr(rxBuffer, "CHARGER=0")) bms.chargerRelay = false;
            if (strstr(rxBuffer, "LOAD=1")) bms.loadRelay = true;
            if (strstr(rxBuffer, "LOAD=0")) bms.loadRelay = false;
            rxIndex = 0;
        } else if (rxIndex < (RX_BUFFER_SIZE - 1)) {
            rxBuffer[rxIndex++] = c;
        } else {
            rxIndex = 0;
        }
    }
}

/* ============================================================
 * UART CHECK CYCLE
 * ============================================================ */
static void uartCheckStart(uint32_t now) {
    g_u.pending = true;
    g_u.pingSentMs = now;
    g_u.ackAtPing = g_u.ackLines;
    g_u.rxAtPing = g_u.rxBytes;
    sendAsciiCommandToNano("PING");
}

static void uartCheckReport(bool ok, const char* why) {
    g_u.lastOk = ok;
    if (ok) { g_u.pass++; g_u.consecFail = 0; }
    else    { g_u.fail++; g_u.consecFail++; }
    Serial.printf("[UART] %s lat=%lums | txFrames=%lu txCmds=%lu | rxBytes=%lu lines=%lu ack=%lu req=%lu bad=%lu | lastRx=%lums ago | pass=%lu fail=%lu\n",
                  ok ? "PASS" : "FAIL",
                  (unsigned long)g_u.lastLatencyMs,
                  (unsigned long)g_u.txFrames, (unsigned long)g_u.txCmds,
                  (unsigned long)g_u.rxBytes, (unsigned long)g_u.rxLines,
                  (unsigned long)g_u.ackLines, (unsigned long)g_u.reqLines, (unsigned long)g_u.rxBadBytes,
                  (unsigned long)(g_u.rxBytes ? millis() - g_u.lastRxMs : 0),
                  (unsigned long)g_u.pass, (unsigned long)g_u.fail);
    if (!ok && why) Serial.printf("[UART] diagnosis: %s\n", why);
}

static void uartCheckPoll(uint32_t now) {
    if (!g_u.pending) {
        if (now - g_u.lastCheckMs >= UART_CHECK_INTERVAL_MS) {
            g_u.lastCheckMs = now;
            uartCheckStart(now);
        }
        return;
    }
    if (g_u.ackLines != g_u.ackAtPing) {
        g_u.lastLatencyMs = now - g_u.pingSentMs;
        g_u.pending = false;
        uartCheckReport(true, nullptr);
    } else if (now - g_u.pingSentMs > UART_CHECK_TIMEOUT_MS) {
        g_u.pending = false;
        g_u.lastLatencyMs = 0;
        const char* why;
        if (g_u.rxBytes == 0)
            why = "no byte ever received: check Nano power, TX/RX swapped, common GND, divider on Nano D1 -> GPIO16";
        else if (g_u.rxBytes == g_u.rxAtPing)
            why = "link went silent: Nano hung/reset, wire loose, or Nano not parsing";
        else if (g_u.rxBadBytes > g_u.rxBytes / 4)
            why = "garbled data: baud mismatch (both ends must be 38400) or noise on the line";
        else
            why = "bytes arriving but no ACK: Nano firmware not answering PING/frames";
        uartCheckReport(false, why);
    }
}

#if UART_LOOPBACK_TEST
static void uartLoopbackTest() {
    const uint8_t pat[] = {0x55, 0xAA, 0x00, 0xFF, 0x0F, 0xF0};
    uint8_t got[sizeof(pat)] = {0};
    while (NanoUART.available()) NanoUART.read();
    NanoUART.write(pat, sizeof(pat));
    NanoUART.flush();
    delay(30);
    size_t n = 0;
    while (NanoUART.available() && n < sizeof(got)) got[n++] = (uint8_t)NanoUART.read();
    const bool ok = (n == sizeof(pat)) && memcmp(pat, got, sizeof(pat)) == 0;
    Serial.printf("[UART] loopback %s (sent %u, got %u)\n", ok ? "PASS" : "FAIL",
                  (unsigned)sizeof(pat), (unsigned)n);
    while (NanoUART.available()) NanoUART.read();
}
#endif

/* ============================================================
 * I2C CHECK CYCLE
 * ============================================================ */
static const char* i2cErrStr(uint8_t e) {
    switch (e) {
        case 0: return "ok";
        case 1: return "data too long";
        case 2: return "NACK on address";
        case 3: return "NACK on data";
        case 4: return "other error";
        case 5: return "timeout";
        default: return "?";
    }
}

static uint8_t i2cProbe(uint8_t addr) {
    Wire.beginTransmission(addr);
    return Wire.endTransmission();
}

static int32_t adsReadConfigReg() {
    Wire.beginTransmission(ADS1115_ADDR);
    Wire.write((uint8_t)0x01);
    if (Wire.endTransmission() != 0) return -1;
    if (Wire.requestFrom((uint8_t)ADS1115_ADDR, (uint8_t)2) != 2) return -2;
    const uint16_t hi = Wire.read();
    const uint16_t lo = Wire.read();
    return (int32_t)((hi << 8) | lo);
}

static bool adsInit() {
    if (!ads.begin(ADS1115_ADDR, &Wire)) return false;
    ads.setGain(GAIN_ONE);                     /* +/-4.096 V */
    ads.setDataRate(RATE_ADS1115_860SPS);
    return true;
}

static bool oledInit() {
    if (!display.begin(SSD1306_SWITCHCAPVCC, OLED_ADDR)) return false;
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    display.println(F("BMS Gateway"));
    display.println(F("booting..."));
    display.display();
    return true;
}

static void i2cFullScan() {
    Serial.println(F("[I2C] full scan 0x01..0x7E"));
    uint8_t found = 0;
    for (uint8_t a = 1; a < 127; a++) {
        const uint8_t e = i2cProbe(a);
        if (e == 0) {
            const char* name = "unknown";
            if (a >= 0x48 && a <= 0x4B) name = "ADS1115 range";
            else if (a == 0x3C || a == 0x3D) name = "SSD1306 range";
            Serial.printf("[I2C]  0x%02X found (%s)\n", a, name);
            found++;
        } else if (e == 4 || e == 5) {
            Serial.printf("[I2C]  0x%02X error: %s\n", a, i2cErrStr(e));
        }
    }
    Serial.printf("[I2C] scan done, %u device(s)\n", found);
}

static void i2cBusRecover() {
    Serial.println(F("[I2C] bus recovery: 9 SCL pulses + STOP"));
    Wire.end();
    pinMode(I2C_SDA, INPUT_PULLUP);
    pinMode(I2C_SCL, OUTPUT_OPEN_DRAIN);
    digitalWrite(I2C_SCL, HIGH);
    for (uint8_t i = 0; i < 9; i++) {
        digitalWrite(I2C_SCL, LOW);  delayMicroseconds(5);
        digitalWrite(I2C_SCL, HIGH); delayMicroseconds(5);
        if (digitalRead(I2C_SDA)) break;
    }
    pinMode(I2C_SDA, OUTPUT_OPEN_DRAIN);
    digitalWrite(I2C_SDA, LOW);  delayMicroseconds(5);
    digitalWrite(I2C_SCL, HIGH); delayMicroseconds(5);
    digitalWrite(I2C_SDA, HIGH); delayMicroseconds(5);

    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.setClock(400000);
    Wire.setTimeOut(20);
    Serial.printf("[I2C] after recovery: SDA=%s SCL=%s\n",
                  digitalRead(I2C_SDA) ? "H" : "L", digitalRead(I2C_SCL) ? "H" : "L");
}

static void i2cCheck() {
    const bool sdaHi = digitalRead(I2C_SDA);
    const bool sclHi = digitalRead(I2C_SCL);
    const uint8_t eAds  = i2cProbe(ADS1115_ADDR);
    const int32_t cfg   = (eAds == 0) ? adsReadConfigReg() : -1;
    const bool adsPresent = (eAds == 0) && (cfg >= 0);
    const uint8_t eOled = i2cProbe(OLED_ADDR);
    const bool oledPresent = (eOled == 0);

    char cfgStr[12];
    if (cfg >= 0) snprintf(cfgStr, sizeof(cfgStr), "0x%04X", (unsigned)cfg);
    else          snprintf(cfgStr, sizeof(cfgStr), "n/a");
    Serial.printf("[I2C] SDA=%s SCL=%s | ADS 0x%02X %s cfg=%s (%s) | OLED 0x%02X %s (%s) | fails=%u\n",
                  sdaHi ? "H" : "L", sclHi ? "H" : "L",
                  ADS1115_ADDR, adsPresent ? "OK" : "MISSING", cfgStr, i2cErrStr(eAds),
                  OLED_ADDR, oledPresent ? "OK" : "MISSING", i2cErrStr(eOled), g_i2cFails);

    if (adsPresent && !g_adsOk) {
        if (adsInit()) {
            g_adsOk = true;
            g_cfgFaults &= (uint16_t)~FAULT_CONFIG;
            Serial.println(F("[I2C] ADS1115 recovered"));
        }
    } else if (!adsPresent && g_adsOk) {
        g_adsOk = false;
        g_cfgFaults |= FAULT_CONFIG;
        Serial.println(F("[I2C] ADS1115 LOST -> FAULT_CONFIG"));
    }

    if (oledPresent && !g_oledOk) {
        g_oledOk = oledInit();
        Serial.printf("[I2C] OLED re-init %s\n", g_oledOk ? "ok" : "failed");
    } else if (!oledPresent) {
        g_oledOk = false;
    }

    if (!adsPresent || !sdaHi || !sclHi) g_i2cFails++;
    else g_i2cFails = 0;

    if (g_i2cFails >= I2C_RECOVER_AFTER_FAILS) {
        g_i2cFails = 0;
        i2cBusRecover();
    }
}

/* ============================================================
 * DS18B20 x2 : one sensor on each of two 1-Wire buses (GPIO2, GPIO15).
 * ============================================================ */
static OneWire ow1(DS18B20_PIN_1);
static OneWire ow2(DS18B20_PIN_2);
static DallasTemperature ds1(&ow1);
static DallasTemperature ds2(&ow2);
static DallasTemperature* const dsBus[2] = { &ds1, &ds2 };
static const uint8_t dsPin[2] = { DS18B20_PIN_1, DS18B20_PIN_2 };
static DeviceAddress dsAddr[2];
static bool dsPresent[2] = { false, false };
static bool dsConverting = false;
static uint32_t dsLastReqMs = 0;

static void dsAddrStr(const uint8_t* a, char* out) {      /* out needs 17 bytes */
    for (uint8_t i = 0; i < 8; i++) snprintf(out + 2 * i, 3, "%02X", a[i]);
}

static bool dsFind(uint8_t i) {
    dsBus[i]->begin();
    if (dsBus[i]->getAddress(dsAddr[i], 0)) {
        dsBus[i]->setResolution(dsAddr[i], DS18B20_RESOLUTION);
        dsBus[i]->setWaitForConversion(false);
        return true;
    }
    return false;
}

static void ds18b20Init() {
    for (uint8_t i = 0; i < 2; i++) {
        dsPresent[i] = dsFind(i);
        char a[17] = "n/a";
        if (dsPresent[i]) dsAddrStr(dsAddr[i], a);
        Serial.printf("[DS18B20] #%u GPIO%u %s addr=%s\n", i + 1, dsPin[i],
                      dsPresent[i] ? "found" : "NOT FOUND (4.7k pull-up to 3V3?)", a);
    }
}

static void ds18b20Poll(uint32_t now) {
    if (!dsConverting) {
        if (now - dsLastReqMs < DS18B20_PERIOD_MS) return;
        dsLastReqMs = now;
        bool any = false;
        for (uint8_t i = 0; i < 2; i++) {
            if (!dsPresent[i]) dsPresent[i] = dsFind(i);
            if (dsPresent[i]) {
                dsBus[i]->requestTemperatures();
                any = true;
            } else {
                bms.dsValid[i] = false;
            }
        }
        dsConverting = any;
    } else if (now - dsLastReqMs >= DS18B20_CONVERT_MS) {
        dsConverting = false;
        for (uint8_t i = 0; i < 2; i++) {
            if (!dsPresent[i]) continue;
            const float t = dsBus[i]->getTempC(dsAddr[i]);
            const bool ok = (t > -55.0f && t < 125.0f && t != 85.0f);
            bms.dsValid[i] = ok;
            if (ok) {
                bms.dsTemp[i] = t;
            } else {
                Serial.printf("[DS18B20] #%u GPIO%u invalid reading (%.2f), will re-search\n", i + 1, dsPin[i], t);
                dsPresent[i] = false;
            }
        }
    }
}

static void ds18b20PrintScan() {
    char t0[16], t1[16];
    if (bms.dsValid[0]) snprintf(t0, sizeof(t0), "%.2f C", bms.dsTemp[0]); else snprintf(t0, sizeof(t0), "---");
    if (bms.dsValid[1]) snprintf(t1, sizeof(t1), "%.2f C", bms.dsTemp[1]); else snprintf(t1, sizeof(t1), "---");
    Serial.printf("[SCAN] DS18B20 #1 GPIO%u %s | #2 GPIO%u %s\n", DS18B20_PIN_1, t0, DS18B20_PIN_2, t1);
    if (bms.dhtValid) Serial.printf("[SCAN] DHT22 GPIO%u %.1f C  %.0f %%RH | aux relay %s\n",
                                    DHT_PIN, bms.ambientC, bms.humidity, bms.auxRelay ? "ON" : "OFF");
    else              Serial.printf("[SCAN] DHT22 GPIO%u --- | aux relay %s\n", DHT_PIN, bms.auxRelay ? "ON" : "OFF");
}

static void ds18b20PrintRaw() {
    for (uint8_t i = 0; i < 2; i++) {
        char a[17] = "n/a";
        char t[20];
        if (dsPresent[i]) dsAddrStr(dsAddr[i], a);
        if (bms.dsValid[i]) snprintf(t, sizeof(t), "%.3f C", bms.dsTemp[i]); else snprintf(t, sizeof(t), "invalid");
        Serial.printf("[RAW] DS18B20 #%u GPIO%u %s addr=%s T=%s\n", i + 1, dsPin[i],
                      dsPresent[i] ? "present" : "missing", a, t);
    }
    if (bms.dhtValid) Serial.printf("[RAW] DHT22 GPIO%u T=%.1f C RH=%.1f %%\n", DHT_PIN, bms.ambientC, bms.humidity);
    else              Serial.printf("[RAW] DHT22 GPIO%u invalid\n", DHT_PIN);
}

/* ============================================================
 * DHT22 (GPIO32)
 * ============================================================ */
static void dhtPoll(uint32_t now) {
    if (now - lastDhtMs < DHT_PERIOD_MS) return;
    lastDhtMs = now;
    const float h = dht.readHumidity();
    const float t = dht.readTemperature();
    if (isnan(h) || isnan(t)) {
        if (bms.dhtValid) Serial.println(F("[DHT22] read failed"));
        bms.dhtValid = false;
        return;
    }
    bms.ambientC = t;
    bms.humidity = h;
    bms.dhtValid = true;
}

/* ============================================================
 * RAW CHANNEL DUMP (incremental: one channel per call)
 * ============================================================ */
enum DumpStage : uint8_t { DG_IDLE = 0, DG_ADS, DG_MUX1, DG_MUX2 };
static uint8_t  g_dgStage = DG_IDLE;
static uint8_t  g_dgIdx = 0;
static uint32_t g_dgCount = 0;

static void diagStartDump() {
    if (g_dgStage != DG_IDLE) return;
    g_dgCount++;
    Serial.printf("\n[RAW] ======== dump #%lu t=%lus  ADS gain +/-4.096V (125 uV/count) ========\n",
                  (unsigned long)g_dgCount, (unsigned long)(millis() / 1000));
    Serial.println(F("[RAW] --- ADS1115 direct inputs ---"));
    g_dgStage = DG_ADS;
    g_dgIdx = 0;
}

static void diagAds(uint8_t ch) {
    float cnt;
    const float v = readAdcChannel(ch, &cnt);
    char note[64];
    switch (ch) {
        case 0: snprintf(note, sizeof(note), "current sensor -> I=%+.3f A", currentFromPinVolts(v)); break;
        case 1: snprintf(note, sizeof(note), "aux (unused by firmware)"); break;
        case 2: snprintf(note, sizeof(note), "pack divider -> %.3f V", v * PACK_DIVIDER_RATIO); break;
        default: snprintf(note, sizeof(note), "MUX1 SIG, mux disabled (floating is normal)"); break;
    }
    Serial.printf("[RAW] ADS A%u  cnt=%8.1f  V=%7.4f  %s\n", ch, cnt, v, note);
}

static float g_dgRef = 0.0f;

static void diagMux1(uint8_t c) {
#if CELL_USE_REF
    if (c == 0) g_dgRef = readPrimaryMux(CELL_REF_CHANNEL);
#endif
    digitalWrite(MUX1_EN_PIN, LOW);
    mux1SetAddress(c);
    delayMicroseconds(ADC_MUX_SWITCH_US);
    const uint8_t rb = mux1ReadbackAddress();
    float cnt;
    const float v = readAdcChannel(ADS_CH_MUX, &cnt);
    digitalWrite(MUX1_EN_PIN, HIGH);

    char sel[5], rbs[5], note[64];
    bitsStr(c, sel);
    bitsStr(rb, rbs);
    switch (c) {
        case MUX_CH_CELL0:
        case MUX_CH_CELL1:
        case MUX_CH_CELL2:
            snprintf(note, sizeof(note), "TAP%u: %.4f V x%.3f => %.3f V", c + 1,
                     v - g_dgRef, CELL_DIVIDER_RATIO, (v - g_dgRef) * CELL_DIVIDER_RATIO);
            break;
#if CELL_USE_REF
        case CELL_REF_CHANNEL:
            snprintf(note, sizeof(note), "REF (common +), subtracted from C0..C2");
            break;
#endif
        case MUX_CH_RTD0:
        case MUX_CH_RTD1:
        case MUX_CH_RTD2:
            snprintf(note, sizeof(note), "RTD%u -> %.1f C%s", c - MUX_CH_RTD0 + 1, rtdFromMuxVolts(v),
                     v < RTD_OPEN_VOLT ? "  ** OPEN/SHORT **" : "");
            break;
        default:
            snprintf(note, sizeof(note), "unassigned");
            break;
    }
    Serial.printf("[RAW] MUX1 C%02u sel=%s rb=%s%s cnt=%8.1f V=%7.4f  %s\n",
                  c, sel, rbs, (rb == c) ? "" : " MISMATCH", cnt, v, note);
}

/* MUX2: EN is tied to GND so the channel is always connected. Only the address is stepped. */
static void diagMux2(uint8_t c) {
    mux2SetAddress(c);
    delayMicroseconds(ADC_MUX_SWITCH_US);
    const uint8_t rb = mux2ReadbackAddress();

    char sel[5], rbs[5], note[40];
    bitsStr(c, sel);
    bitsStr(rb, rbs);
    if (c <= MUX2_CH_CELL2_GND) snprintf(note, sizeof(note), "CELL%u GND switch", c + 1);
    else snprintf(note, sizeof(note), "unassigned");

    if (g_wifiStarted) {
        Serial.printf("[RAW] MUX2 C%02u sel=%s rb=%s%s SIG=n/a (ADC2 blocked by Wi-Fi; see boot dump)  %s\n",
                      c, sel, rbs, (rb == c) ? "" : " MISMATCH", note);
    } else {
        uint32_t mv = 0;
        for (uint8_t i = 0; i < ADC_SAMPLES; i++) {
            mv += analogReadMilliVolts(MUX2_SIG_PIN);
            delayMicroseconds(100);
        }
        mv /= ADC_SAMPLES;
        Serial.printf("[RAW] MUX2 C%02u sel=%s rb=%s%s SIG(GPIO%d)=%4lu mV  V=%6.3f  %s\n",
                      c, sel, rbs, (rb == c) ? "" : " MISMATCH", MUX2_SIG_PIN,
                      (unsigned long)mv, mv / 1000.0f, note);
    }
}

static void diagStep() {
    switch (g_dgStage) {
        case DG_ADS:
            if (!g_adsOk) {
                Serial.println(F("[RAW] ADS1115 missing: skipping ADS and MUX1"));
                g_dgStage = DG_MUX2;
                g_dgIdx = 0;
                Serial.println(F("[RAW] --- MUX2 (SIG on GPIO26 / ADC2, EN tied to GND) ---"));
                break;
            }
            diagAds(g_dgIdx);
            if (++g_dgIdx >= 4) {
                g_dgIdx = 0;
                g_dgStage = DG_MUX1;
                Serial.println(F("[RAW] --- MUX1 (SIG -> ADS A3), S3..S0 select, rb = pin readback ---"));
            }
            break;
        case DG_MUX1:
            diagMux1(g_dgIdx);
            if (++g_dgIdx >= 16) {
                g_dgIdx = 0;
                g_dgStage = DG_MUX2;
                Serial.println(F("[RAW] --- MUX2 (SIG on GPIO26 / ADC2, EN tied to GND) ---"));
            }
            break;
        case DG_MUX2:
            diagMux2(g_dgIdx);
            if (++g_dgIdx >= 16) {
                g_dgIdx = 0;
                g_dgStage = DG_IDLE;
                digitalWrite(MUX1_EN_PIN, HIGH);
                ds18b20PrintRaw();
                Serial.println(F("[RAW] ======== dump end ========\n"));
            }
            break;
        default:
            break;
    }
}

/* ============================================================
 * WI-FI DIAGNOSTICS
 * ============================================================ */
static void wifiScanReport() {
    Serial.println(F("[WiFi] scanning..."));
    const int n = WiFi.scanNetworks();
    bool found = false;
    for (int i = 0; i < n; i++) {
        const bool match = (WiFi.SSID(i) == WIFI_SSID_STR);
        if (match) found = true;
        Serial.printf("[WiFi]  %s%-24s ch%-2d %4ddBm  %s\n", match ? "> " : "  ",
                      WiFi.SSID(i).c_str(), WiFi.channel(i), WiFi.RSSI(i),
                      WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "open" : "secured");
    }
    Serial.printf("[WiFi] %d network(s). Target \"%s\" %s\n", n, WIFI_SSID_STR,
                  found ? "FOUND" : "NOT FOUND (5 GHz only, hidden, out of range or wrong name)");
    WiFi.scanDelete();
}

static void wifiStatusReport() {
    Serial.printf("[WiFi] status=%d  IP=%s  RSSI=%d  ch=%d\n", (int)WiFi.status(),
                  WiFi.localIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
}

static void onWifiEvent(arduino_event_id_t event, arduino_event_info_t info) {
    switch (event) {
        case ARDUINO_EVENT_WIFI_STA_CONNECTED:
            Serial.printf("[WiFi] associated, ch%u\n", info.wifi_sta_connected.channel);
            break;
        case ARDUINO_EVENT_WIFI_STA_GOT_IP:
            Serial.printf("[WiFi] got IP %s RSSI %d\n", WiFi.localIP().toString().c_str(), WiFi.RSSI());
            break;
        case ARDUINO_EVENT_WIFI_STA_DISCONNECTED: {
            const uint8_t r = info.wifi_sta_disconnected.reason;
            const char* hint = "";
            switch (r) {
                case 2: case 15: case 202: hint = " (auth/handshake: wrong password or WPA3-only)"; break;
                case 201: hint = " (AP not found: 5 GHz, hidden, out of range or wrong SSID)"; break;
                case 200: hint = " (beacon timeout: weak signal)"; break;
                case 205: hint = " (connection failed)"; break;
                case 8:   hint = " (left by AP)"; break;
                default: break;
            }
            Serial.printf("[WiFi] disconnected, reason=%u%s\n", r, hint);
            break;
        }
        default: break;
    }
}

/* ============================================================
 * SERIAL COMMANDS
 * ============================================================ */
static void printHelp() {
    Serial.println(F("Commands: d=raw dump  v=toggle [SCAN] lines  a=toggle auto dump  i=I2C full scan"));
    Serial.println(F("          c=I2C check  r=I2C bus recover  u=UART check  t=DS18B20/DHT22  x=toggle aux relay"));
    Serial.println(F("          w=Wi-Fi scan + status  h=help"));
}

static void pollSerialCommands() {
    while (Serial.available()) {
        const char c = (char)Serial.read();
        switch (c) {
            case 'd': diagStartDump(); break;
            case 'v': g_diagVerbose = !g_diagVerbose; Serial.printf("[DIAG] [SCAN] lines %s\n", g_diagVerbose ? "ON" : "OFF"); break;
            case 'a': g_dgAuto = !g_dgAuto; Serial.printf("[DIAG] auto dump %s\n", g_dgAuto ? "ON" : "OFF"); break;
            case 'i': i2cFullScan(); break;
            case 'c': i2cCheck(); break;
            case 'r': i2cBusRecover(); break;
            case 'u': if (!g_u.pending) uartCheckStart(millis()); break;
            case 't': ds18b20PrintRaw(); break;
            case 'x': g_reqAux = bms.auxRelay ? 0 : 1; break;
            case 'w': wifiStatusReport(); wifiScanReport(); break;
            case 'h':
            case '?': printHelp(); break;
            default: break;
        }
    }
}

/* ============================================================
 * CLOUD (runs on core 0, never touches I2C/UART/relays)
 * ============================================================ */
static void mqttCallback(char* topic, byte* payload, unsigned int length) {
    char buf[256];
    unsigned int n = (length < sizeof(buf) - 1) ? length : (sizeof(buf) - 1);
    memcpy(buf, payload, n);
    buf[n] = '\0';
    Serial.printf("[AWS CMD] %s : %s\n", topic, buf);

    JsonDocument doc;
    if (deserializeJson(doc, buf)) {
        Serial.println(F("[AWS CMD] bad json"));
        return;
    }
    if (doc["chargerRelay"].is<bool>()) g_reqCharger = doc["chargerRelay"].as<bool>() ? 1 : 0;
    if (doc["loadRelay"].is<bool>())    g_reqLoad    = doc["loadRelay"].as<bool>() ? 1 : 0;
    if (doc["auxRelay"].is<bool>())     g_reqAux     = doc["auxRelay"].as<bool>() ? 1 : 0;
    if (doc["muteBuzzer"].is<bool>() && doc["muteBuzzer"].as<bool>()) g_reqMute = true;
}

static bool connectAwsMqtt() {
    Serial.printf("[AWS] connecting %s:%d as %s\n", AWS_IOT_ENDPOINT, AWS_IOT_PORT, DEVICE_ID);
    if (mqttClient.connect(DEVICE_ID)) {
        mqttClient.subscribe(AWS_IOT_TOPIC_COMMANDS);
        Serial.println(F("[AWS] MQTT connected"));
        return true;
    }
    Serial.printf("[AWS] MQTT failed rc=%d\n", mqttClient.state());
    return false;
}

static void publishTelemetryToAWS() {
    BmsState s;
    uint16_t status;
    xSemaphoreTake(g_snapMutex, portMAX_DELAY);
    s = g_snap;
    status = g_snapStatus;
    xSemaphoreGive(g_snapMutex);

    JsonDocument doc;
    doc["deviceId"] = DEVICE_ID;
    doc["ts"] = (uint32_t)time(nullptr);
    doc["packVoltage"] = s.packVoltage;          /* scaled C0 */
    doc["packVoltageA2"] = s.packVoltageA2;
    doc["packCurrent"] = s.packCurrent;
    doc["packPower"] = s.packPower;
    doc["soc"] = s.soc;
    doc["soh"] = s.soh;
    doc["remainingAh"] = s.remainingCapacity;
    doc["cycleCount"] = s.cycleCount;
    doc["faultFlags"] = s.faultFlags;
    doc["statusFlags"] = status;
    JsonArray cells = doc["cellVoltage"].to<JsonArray>();
    JsonArray temps = doc["temperature"].to<JsonArray>();
    for (uint8_t i = 0; i < 3; i++) { cells.add(s.cellVoltage[i]); temps.add(s.temperature[i]); }
    JsonArray dsArr = doc["dsTemp"].to<JsonArray>();      /* -127 = missing/invalid */
    for (uint8_t i = 0; i < 2; i++) dsArr.add(s.dsValid[i] ? s.dsTemp[i] : -127.0f);
    doc["ambientC"] = s.dhtValid ? s.ambientC : -127.0f;
    doc["humidity"] = s.dhtValid ? s.humidity : -1.0f;
    doc["auxRelay"] = s.auxRelay;
    doc["ahIn"] = s.ampHoursIn;
    doc["ahOut"] = s.ampHoursOut;
    doc["whIn"] = s.energyInWh;
    doc["whOut"] = s.energyOutWh;

    char json[896];
    if (measureJson(doc) >= sizeof(json)) {
        Serial.println(F("[AWS] payload too large"));
        return;
    }
    size_t n = serializeJson(doc, json, sizeof(json));
    if (!mqttClient.publish(AWS_IOT_TOPIC_TELEMETRY, (const uint8_t*)json, n, false)) {
        Serial.println(F("[AWS] publish failed"));
    }
}

static void cloudTask(void*) {
    bool ntpStarted = false;
    uint32_t lastWifiKick = millis(), lastTry = 0, lastPub = 0;
    uint8_t kicks = 0;
    bool awsWarned = false;
    /* While the endpoint/certificates are still the placeholders above, skip TLS entirely so the
     * log shows only real Wi-Fi status instead of endless MQTT failures. */
    const bool awsConfigured = !strstr(AWS_IOT_ENDPOINT, "xxxx") &&
                               !strstr(AWS_CERT_CA, "PASTE_") &&
                               !strstr(AWS_CERT_CRT, "PASTE_") &&
                               !strstr(AWS_CERT_PRIVATE, "PASTE_");

    netClient.setCACert(AWS_CERT_CA);
    netClient.setCertificate(AWS_CERT_CRT);
    netClient.setPrivateKey(AWS_CERT_PRIVATE);
    netClient.setAlpnProtocols(AWS_ALPN_PROTOS);
    netClient.setHandshakeTimeout(10);
    mqttClient.setServer(AWS_IOT_ENDPOINT, AWS_IOT_PORT);
    mqttClient.setCallback(mqttCallback);
    mqttClient.setBufferSize(1024);
    mqttClient.setKeepAlive(60);

    for (;;) {
        const uint32_t now = millis();

        if (WiFi.status() != WL_CONNECTED) {
            g_wifiUp = false;
            g_awsUp = false;
            if (mqttClient.connected()) mqttClient.disconnect();
            if (now - lastWifiKick > 20000) {
                lastWifiKick = now;
                kicks++;
                if (kicks % 3 == 0) {
                    /* every third attempt: full restart of the station */
                    Serial.println(F("[WiFi] full restart"));
                    WiFi.disconnect(false, false);
                    vTaskDelay(pdMS_TO_TICKS(200));
                    WiFi.begin(WIFI_SSID_STR, WIFI_PASSWORD_STR);
                } else {
                    Serial.println(F("[WiFi] reconnect"));
                    WiFi.reconnect();      /* no disconnect(): lets a slow association finish */
                }
            }
            vTaskDelay(pdMS_TO_TICKS(500));
            continue;
        }

        g_wifiUp = true;
        lastWifiKick = now;
        kicks = 0;

        if (!ntpStarted) {
            configTime(0, 0, "pool.ntp.org", "time.nist.gov");
            ntpStarted = true;
            Serial.println(F("[NTP] started"));
        }
        if (time(nullptr) < 1600000000) {
            vTaskDelay(pdMS_TO_TICKS(250));
            continue;
        }

        if (!awsConfigured) {
            if (!awsWarned) {
                awsWarned = true;
                Serial.println(F("[AWS] endpoint/certificates are still placeholders: running Wi-Fi only"));
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            continue;
        }

        if (!mqttClient.connected()) {
            g_awsUp = false;
            if (now - lastTry >= MQTT_RECONNECT_MS) {
                lastTry = now;
                g_awsUp = connectAwsMqtt();
            }
        } else {
            g_awsUp = true;
            mqttClient.loop();
            if (now - lastPub >= AWS_PUBLISH_INTERVAL_MS) {
                lastPub = now;
                publishTelemetryToAWS();
            }
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
}

/* ============================================================
 * LOCAL HMI
 * ============================================================ */
static bool buttonPressed(uint8_t idx, uint8_t pin, uint32_t now) {
    const bool level = digitalRead(pin);
    bool falling = false;
    if (level != g_btnPrev[idx] && (now - g_btnDebounceMs[idx]) > 40) {
        g_btnDebounceMs[idx] = now;
        g_btnPrev[idx] = level;
        if (level == LOW) falling = true;
    }
    return falling;
}

static void pollButtons() {
    const uint32_t now = millis();
    if (buttonPressed(0, BTN_UP_PIN, now))   g_oledPage = (uint8_t)((g_oledPage + PAGE_COUNT - 1) % PAGE_COUNT);
    if (buttonPressed(1, BTN_DOWN_PIN, now)) g_oledPage = (uint8_t)((g_oledPage + 1) % PAGE_COUNT);
    if (buttonPressed(2, BTN_SELECT_PIN, now)) g_reqLoad = bms.loadRelay ? 0 : 1;   /* goes through interlock */
    if (buttonPressed(3, BTN_ACK_PIN, now))  g_reqMute = true;
}

static void drawOled() {
    if (!g_oledOk) return;
    display.clearDisplay();
    display.setTextColor(SSD1306_WHITE);
    display.setTextSize(1);
    display.setCursor(0, 0);
    switch (g_oledPage) {
        case PAGE_OVERVIEW:
            display.println(F("BMS OVERVIEW"));
            display.printf("V:%5.2f I:%5.2f\n", bms.packVoltage, bms.packCurrent);
            display.printf("P:%5.1fW SOC:%3u%%\n", bms.packPower, bms.soc);
            display.printf("Ah:%4.2f F:0x%04X\n", bms.remainingCapacity, bms.faultFlags);
            display.printf("CHG:%d LD:%d AUX:%d\n", bms.chargerRelay, bms.loadRelay, bms.auxRelay);
            break;
        case PAGE_CELLS:
            display.println(F("CELLS (3S)"));
            for (uint8_t i = 0; i < 3; i++) {
                display.printf("C%u %5.3fV %s\n", i + 1, bms.cellVoltage[i],
                               bms.cellFull[i] ? "FULL" : (bms.cellCharging[i] ? "CHG" : "   "));
            }
            display.printf("dV:%5.0fmV\n", bms.cellDelta * 1000.0f);
            break;
        case PAGE_TEMP:
            display.println(F("TEMPERATURE"));
            for (uint8_t i = 0; i < 2; i++) {
                if (bms.dsValid[i]) display.printf("T%u (GPIO%u) %6.2f C\n", i + 1, dsPin[i], dsShown(bms.dsTemp[i]));
                else display.printf("T%u (GPIO%u)    --- C\n", i + 1, dsPin[i]);
            }
            if (bms.dhtValid) display.printf("Amb %4.1fC RH %3.0f%%\n", bms.ambientC, bms.humidity);
            else display.println(F("Amb --- RH ---"));
            display.printf("Aux relay %s\n", bms.auxRelay ? "ON" : "OFF");
            break;
        case PAGE_ENERGY:
            display.println(F("ENERGY / SOH"));
            display.printf("In  %6.2f Ah\n", bms.ampHoursIn);
            display.printf("Out %6.2f Ah\n", bms.ampHoursOut);
            display.printf("SOH %5.1f%%\n", bms.soh);
            display.printf("Cyc %lu\n", (unsigned long)bms.cycleCount);
            break;
        case PAGE_CLOUD:
            display.println(F("CLOUD / LINK"));
            display.printf("WiFi %s\n", bms.wifiOnline ? "UP" : "DOWN");
            display.printf("AWS  %s\n", bms.awsOnline ? "UP" : "DOWN");
            display.printf("Nano %s\n", bms.bmsOnline ? "ACK" : "---");
            display.printf("IP %s\n", bms.wifiOnline ? WiFi.localIP().toString().c_str() : "-");
            break;
        case PAGE_DIAG:
            display.println(F("DIAG I2C / UART"));
            display.printf("ADS %s OLED %s\n", g_adsOk ? "OK" : "--", g_oledOk ? "OK" : "--");
            display.printf("UART %s %lums\n", g_u.lastOk ? "PASS" : "FAIL", (unsigned long)g_u.lastLatencyMs);
            display.printf("ok/fail %lu/%lu\n", (unsigned long)g_u.pass, (unsigned long)g_u.fail);
            display.printf("rx %lu bad %lu\n", (unsigned long)g_u.rxBytes, (unsigned long)g_u.rxBadBytes);
            break;
        default: break;
    }
    display.display();
}

/* The 3 WS2812 LEDs live on the Nano (D13). The ESP32 decides the colours and sends them as
 *   "SET LEDS RRGGBB RRGGBB RRGGBB"   (hex, LED0 LED1 LED2)
 * only when a colour changes (fault blink = about 4 messages/s) and every 3 s as a refresh.
 *   LED0: green = Wi-Fi up, orange = Wi-Fi down, blue = AWS connected
 *   LED1: green = charging, amber = discharging, off = idle
 *   LED2: blinking red = any fault, off = healthy */
static void updateLeds() {
    constexpr uint32_t LED_RESEND_MS = 3000;
    static uint32_t last[LED_COUNT] = {0xFFFFFFFFUL, 0xFFFFFFFFUL, 0xFFFFFFFFUL};
    static uint32_t lastTxMs = 0;
    const uint32_t now = millis();
    const bool blink = ((now / 250) % 2) == 0;

    uint32_t c[LED_COUNT];
    c[0] = 0x002800UL;                                   /* green  */
    if (!bms.wifiOnline) c[0] = 0x281400UL;              /* orange */
    if (bms.awsOnline)   c[0] = 0x000028UL;              /* blue   */
    c[1] = 0;
    if (bms.charging) c[1] = 0x002800UL;                 /* green  */
    else if (bms.packCurrent < -0.15f) c[1] = 0x281900UL;/* amber  */
    c[2] = 0;
    if (bms.faultFlags) c[2] = blink ? 0x500000UL : 0x0A0000UL;

    bool changed = false;
    for (uint8_t i = 0; i < LED_COUNT; i++) if (c[i] != last[i]) changed = true;
    if (!changed && (now - lastTxMs) < LED_RESEND_MS) return;

    char cmd[40];
    snprintf(cmd, sizeof(cmd), "SET LEDS %06lX %06lX %06lX",
             (unsigned long)c[0], (unsigned long)c[1], (unsigned long)c[2]);
    sendAsciiCommandToNano(cmd, true);                   /* quiet: no serial spam */
    for (uint8_t i = 0; i < LED_COUNT; i++) last[i] = c[i];
    lastTxMs = now;
}

/* ============================================================
 * SETUP / LOOP
 * ============================================================ */
static void initMuxPins() {
    /* MUX2 EN is tied to GND on the board, so only MUX1 EN is a GPIO. */
    const uint8_t outs[] = {MUX1_S0, MUX1_S1, MUX1_S2, MUX1_S3, MUX1_EN_PIN,
                            MUX2_S0, MUX2_S1, MUX2_S2, MUX2_S3};
    for (uint8_t p : outs) pinMode(p, OUTPUT);
    /* Enable the input buffer on these outputs so digitalRead() reports the real pin level. */
    for (uint8_t p : outs) gpio_set_direction((gpio_num_t)p, GPIO_MODE_INPUT_OUTPUT);
    pinMode(MUX2_SIG_PIN, INPUT);
    analogSetPinAttenuation(MUX2_SIG_PIN, ADC_11db);
    mux1SetAddress(0);
    mux2SetAddress(0);
    digitalWrite(MUX1_EN_PIN, HIGH);   /* MUX1 disabled */
}

static void initHmiPins() {
    pinMode(BTN_UP_PIN, INPUT);      /* GPIO36/39/34/35: input-only, external pull-ups */
    pinMode(BTN_DOWN_PIN, INPUT);
    pinMode(BTN_SELECT_PIN, INPUT);
    pinMode(BTN_ACK_PIN, INPUT);
}

void setup() {
    /* Aux relay first: drive the OFF level before the pin becomes an output (no glitch). */
    digitalWrite(RELAY_AUX_PIN, RELAY_AUX_ACTIVE_LOW ? HIGH : LOW);
    pinMode(RELAY_AUX_PIN, OUTPUT);

    Serial.begin(115200);
    delay(200);
    Serial.println(F("\nESP32 Dual-Plane BMS Gateway (rev 5)"));
    printHelp();

    memset(&bms, 0, sizeof(bms));
    bms.fullCapacityAh = BATTERY_DESIGN_CAPACITY_AH;
    bms.esp32Online = true;
    g_snapMutex = xSemaphoreCreateMutex();

    initMuxPins();
    initHmiPins();
    dht.begin();

    Wire.begin(I2C_SDA, I2C_SCL);
    Wire.setClock(400000);
    Wire.setTimeOut(20);

    /* ---- I2C boot check ---- */
    Serial.printf("[I2C] idle levels: SDA=%s SCL=%s (both should be H)\n",
                  digitalRead(I2C_SDA) ? "H" : "L", digitalRead(I2C_SCL) ? "H" : "L");
    i2cFullScan();
    g_adsOk = adsInit();
    if (!g_adsOk) {
        Serial.println(F("[ADS] not found at 0x48"));
        g_cfgFaults |= FAULT_CONFIG;
    } else {
        Serial.println(F("[ADS] GAIN_ONE +/-4.096 V, 860 SPS"));
    }
    g_oledOk = oledInit();
    if (!g_oledOk) Serial.println(F("[OLED] init failed"));
    ds18b20Init();

    NanoUART.begin(UART_BAUD, SERIAL_8N1, UART_RX_PIN, UART_TX_PIN);
#if UART_LOOPBACK_TEST
    uartLoopbackTest();
#endif

    /* Open both relays and silence the Nano buzzer so auto-zero sees true 0 A */
    sendAsciiCommandToNano("SET CHARGER 0");
    sendAsciiCommandToNano("SET LOAD 0");
    sendAsciiCommandToNano("SET BUZZER 0");
    delay(300);
    if (g_adsOk) calibrateCurrentZero();

#if DIAG_BOOT_DUMP
    /* Wi-Fi is not started yet, so ADC2 (MUX2 SIG) is readable here */
    diagStartDump();
    while (g_dgStage != DG_IDLE) diagStep();
#endif

    /* First scan: initialise SOC from resting voltage (valid only if ~0 A) */
    if (g_adsOk) {
        bms.faultFlags = g_cfgFaults;
        scanAnalogFrontEnd();
        const float avgCell = (bms.cellVoltage[0] + bms.cellVoltage[1] + bms.cellVoltage[2]) / 3.0f;
        float soc = socFromRestingCellVolts(avgCell);
        Serial.printf("[SOC] boot avg cell %.3f V -> %.0f%%\n", avgCell, soc);
        bms.remainingCapacity = bms.fullCapacityAh * soc / 100.0f;
    } else {
        bms.remainingCapacity = 0.0f;
    }

    /* ---- Wi-Fi (ADC2 is unusable from here on) ---- */
    g_wifiStarted = true;
    WiFi.persistent(false);
    WiFi.onEvent(onWifiEvent);
    WiFi.mode(WIFI_STA);
    WiFi.setSleep(false);              /* modem sleep off: more reliable association */
    WiFi.setAutoReconnect(true);
    WiFi.disconnect(false, false);
    delay(100);
    wifiScanReport();                  /* shows whether the SSID is visible at all (2.4 GHz) */
    WiFi.begin(WIFI_SSID_STR, WIFI_PASSWORD_STR);
    xTaskCreatePinnedToCore(cloudTask, "cloud", 12288, nullptr, 1, nullptr, 0);

    lastEnergyMs = lastAnalogRead = millis();
    lastNanoAckMs = millis();
    lastI2cCheckMs = millis();
    lastAutoDumpMs = millis();
    g_u.lastCheckMs = millis();
    Serial.println(F("[BOOT] ready"));
}

void loop() {
    const uint32_t now = millis();

    pollNanoUart();
    if (g_snapReq) {
        g_snapReq = false;
        sendSnapshotToNano();
    }
    pollSerialCommands();

    if (now - lastHmiMs >= HMI_POLL_MS) {
        lastHmiMs = now;
        pollButtons();
        applyRequests();
        updateBuzzer();
    }

    if (now - lastAnalogRead >= ANALOG_READ_INTERVAL_MS) {
        lastAnalogRead = now;

        bms.faultFlags = g_cfgFaults;
#if NANO_LINK_FAULT_ENABLE
        if (bms.bmsOnline && (now - lastNanoAckMs) > NANO_ACK_TIMEOUT_MS) bms.bmsOnline = false;
        if (!bms.bmsOnline && now > NANO_STARTUP_GRACE_MS) bms.faultFlags |= FAULT_NANO_LINK;
#endif
        scanAnalogFrontEnd();
#if DS18B20_REQUIRED
        if (now > 5000 && (!bms.dsValid[0] || !bms.dsValid[1])) bms.faultFlags |= FAULT_TEMP_SENSOR;
#endif
        updateDerivedValues();
        evaluateProtection();
        updateFaultHistory();
        enforceRelays();
        if (g_diagVerbose) { printRawCapture(); ds18b20PrintScan(); }

        const float dt = (now - lastEnergyMs) / 1000.0f;
        lastEnergyMs = now;
        integrateEnergy(dt);

        xSemaphoreTake(g_snapMutex, portMAX_DELAY);
        g_snap = bms;
        g_snapStatus = packStatusFlags();
        xSemaphoreGive(g_snapMutex);
    }

    if (now - lastNanoTxMs >= NANO_TX_INTERVAL_MS) {
        lastNanoTxMs = now;
        sendSnapshotToNano();
    }

    /* ---- sensors + diagnostics ---- */
    dhtPoll(now);
    if (now - lastI2cCheckMs >= I2C_CHECK_INTERVAL_MS) {
        lastI2cCheckMs = now;
        i2cCheck();
    }
    uartCheckPoll(now);
    ds18b20Poll(now);
    if (g_dgAuto && DIAG_AUTO_DUMP_MS > 0 && g_dgStage == DG_IDLE &&
        (now - lastAutoDumpMs) >= DIAG_AUTO_DUMP_MS) {
        lastAutoDumpMs = now;
        diagStartDump();
    }
    if (g_dgStage != DG_IDLE) diagStep();      /* one channel per loop pass */

    if (now - lastOledMs >= OLED_REFRESH_MS) {
        lastOledMs = now;
        drawOled();
    }

    if (now - lastLedMs >= LED_REFRESH_MS) {
        lastLedMs = now;
        updateLeds();
    }
}
