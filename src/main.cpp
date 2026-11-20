#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <PubSubClient.h>
#include <Preferences.h>
#include <Wire.h>
#include <Adafruit_MPU6050.h>
#include <Adafruit_Sensor.h>
#include <SparkFun_ATECCX08a_Arduino_Library.h>
#include <mbedtls/md.h>
#include <math.h>
#include "iot_common.h"
#include "iot_display.h"
#include "iot_provision.h"
#include "iot_ca_certs.h"

// ---------------- Team settings (not secret) ----------------
#define TEAM_ID "T23"   // your team number from Canvas, e.g. "T07"

constexpr uint16_t MQTT_PORT        = 8883;    // MQTT over TLS
constexpr uint16_t MQTT_KEEPALIVE_S = 15;
constexpr uint32_t WIFI_RETRY_MS    = 20000;
constexpr uint32_t BACKOFF_START_MS = 1000;
constexpr uint32_t BACKOFF_MAX_MS   = 30000;
constexpr uint32_t PERIOD_MS        = 5000;   // publish rate (1 s)
constexpr uint32_t MPU_SAMPLE_MS    = 20;      // 50 Hz vibration sampling (> 2x 21 Hz DLPF)
constexpr uint8_t  MPU6050_ADDR     = 0x68;    // 0x68 when AD0=LOW (default), 0x69 when AD0=HIGH

// ---------------- Globals ----------------
struct Credentials {
  String wifiSsid, wifiPass;
  String mqttHost;
  String mqttUser, mqttPass;
};
Credentials creds;

Preferences prefs;
constexpr const char* NVS_NAMESPACE = "laundry";

WiFiClientSecure net;          // TLS socket
PubSubClient mqtt(net);        // MQTT on top of the TLS socket

const String TOPIC_TELEMETRY = String("iot/") + TEAM_ID + "/telemetry";
const String TOPIC_SIG       = String("iot/") + TEAM_ID + "/telemetry/sig";
const String TOPIC_PUBKEY    = String("iot/") + TEAM_ID + "/pubkey";
const String TOPIC_STATUS    = String("iot/") + TEAM_ID + "/status";
String clientId;

Adafruit_MPU6050 mpu;
bool mpuOk = false;

// Latest MPU6050 snapshot & Welford online RMS accumulator
sensors_event_t lastAccel, lastGyro, lastTemp;
bool hasMpuSample = false;

uint32_t vibCount = 0;
double vibMeanX = 0.0, vibMeanY = 0.0, vibMeanZ = 0.0;
double vibM2X   = 0.0, vibM2Y   = 0.0, vibM2Z   = 0.0;
float  lastRms  = 0.0f;
bool   hasRms   = false;

ATECCX08A atecc;
bool eccSigning = false;       // true only if the chip is locked (provisioned) and we read the key
uint8_t devicePubKey[64];      // X||Y of the slot 0 key
uint32_t sigOk = 0, sigFail = 0;

bool useWrongCa = false;       // "CA WRONG" demo: verification must make the handshake fail

uint32_t backoffMs   = BACKOFF_START_MS;
uint32_t lastMqttTry = 0;
uint32_t seqNo       = 0;
uint32_t pubOk = 0, pubFail = 0, reconnects = 0;

// Bytes -> lowercase hex. out needs 2*len+1 chars.
void toHex(const uint8_t* data, size_t len, char* out) {
  static const char* digits = "0123456789abcdef";
  for (size_t i = 0; i < len; i++) {
    out[2 * i]     = digits[data[i] >> 4];
    out[2 * i + 1] = digits[data[i] & 0x0F];
  }
  out[2 * len] = '\0';
}

bool loadCredentials() {
  prefs.begin(NVS_NAMESPACE, true);    // read-only
  creds.wifiSsid = prefs.getString("wifi_ssid", "");
  creds.wifiPass = prefs.getString("wifi_pass", "");
  creds.mqttHost = prefs.getString("mqtt_host", "");
  creds.mqttUser = prefs.getString("mqtt_user", "");
  creds.mqttPass = prefs.getString("mqtt_pass", "");
  prefs.end();
  return creds.wifiSsid.length() > 0 && creds.mqttHost.length() > 0 &&
         creds.mqttUser.length() > 0;
}

void saveCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.putString("wifi_ssid", creds.wifiSsid);
  prefs.putString("wifi_pass", creds.wifiPass);
  prefs.putString("mqtt_host", creds.mqttHost);
  prefs.putString("mqtt_user", creds.mqttUser);
  prefs.putString("mqtt_pass", creds.mqttPass);
  prefs.end();
}

void forgetCredentials() {
  prefs.begin(NVS_NAMESPACE, false);
  prefs.clear();
  prefs.end();
  creds = Credentials();
  Serial.println("Credentials erased from NVS.");
}

void printCredentials() {
  Serial.print("  Wi-Fi SSID    : "); Serial.println(creds.wifiSsid);
  Serial.print("  Wi-Fi password: "); Serial.println(iotMasked(creds.wifiPass));
  Serial.print("  MQTT host     : "); Serial.println(creds.mqttHost);
  Serial.print("  MQTT username : "); Serial.println(creds.mqttUser);
  Serial.print("  MQTT password : "); Serial.println(iotMasked(creds.mqttPass));
}

void runProvisioning() {
  Serial.println();
  Serial.println("=== Provisioning ===");
  Serial.println("Values are stored in this board's NVS flash, never in your source code.");
  do {
    creds.wifiSsid = iotAsk("Wi-Fi SSID:");
  } while (creds.wifiSsid.length() == 0);
  creds.wifiPass = iotAsk("Wi-Fi password (leave empty for an open network):");
  do {
    creds.mqttHost = iotCleanHost(iotAsk("MQTT host (HiveMQ Cluster URL, e.g. abc123.s1.eu.hivemq.cloud):"));
  } while (creds.mqttHost.length() == 0);
  do {
    creds.mqttUser = iotAsk("MQTT username:");
  } while (creds.mqttUser.length() == 0);
  creds.mqttPass = iotAsk("MQTT password:");
  saveCredentials();
  Serial.println("Saved to NVS:");
  printCredentials();
}

void configureMqtt() {
  if (useWrongCa) {
    net.setCACert(WRONG_CA_PEM);
    Serial.println("TLS: verifying broker with ISRG Root X1");
  } else {
    net.setCACert(DIGICERT_GLOBAL_ROOT_G2_PEM);
    Serial.println("TLS: verifying broker with DigiCert Global Root G2");
  }

  mqtt.setServer(creds.mqttHost.c_str(), MQTT_PORT);   // pointer kept: creds must stay put
  mqtt.setKeepAlive(MQTT_KEEPALIVE_S);
  mqtt.setSocketTimeout(5);
  mqtt.setBufferSize(512);   // telemetry + topic overhead
}

const char* mqttStateText(int s) {
  switch (s) {
    case MQTT_CONNECTION_TIMEOUT:      return "-4 CONNECTION_TIMEOUT (no answer: host/port/firewall?)";
    case MQTT_CONNECTION_LOST:         return "-3 CONNECTION_LOST (network dropped)";
    case MQTT_CONNECT_FAILED:          return "-2 CONNECT_FAILED (TCP/TLS failed: see the TLS error line)";
    case MQTT_DISCONNECTED:            return "-1 DISCONNECTED";
    case MQTT_CONNECTED:               return "0 CONNECTED";
    case MQTT_CONNECT_BAD_PROTOCOL:    return "1 BAD_PROTOCOL";
    case MQTT_CONNECT_BAD_CLIENT_ID:   return "2 BAD_CLIENT_ID";
    case MQTT_CONNECT_UNAVAILABLE:     return "3 UNAVAILABLE (broker busy)";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "4 BAD_CREDENTIALS (username/password)";
    case MQTT_CONNECT_UNAUTHORIZED:    return "5 UNAUTHORIZED (credential lacks permission)";
    default:                           return "unknown";
  }
}

bool mqttConnect() {
  Serial.print("MQTT: connecting to ");
  Serial.print(creds.mqttHost);
  Serial.print(":");
  Serial.print(MQTT_PORT);
  Serial.print(" as ");
  Serial.println(clientId);
  bool ok = mqtt.connect(clientId.c_str(),
                         creds.mqttUser.c_str(), creds.mqttPass.c_str(),
                         TOPIC_STATUS.c_str(), 1, true, "offline");
  if (!ok) {
    // Why did TLS fail? With the wrong CA this prints an X509 verification error.
    char err[128];
    int code = net.lastError(err, sizeof err);
    if (code != 0) {
      Serial.print("TLS error ");
      Serial.print(code);
      Serial.print(": ");
      Serial.println(err);
    }
    return false;
  }
  mqtt.publish(TOPIC_STATUS.c_str(), "online", true);
  if (eccSigning) {
    char hex[129];
    toHex(devicePubKey, 64, hex);
    mqtt.publish(TOPIC_PUBKEY.c_str(), hex, true);   // retained, so a verifier can find it
  }
  return true;
}

void maintainWiFi() {
  static uint32_t lastBegin = 0;
  static bool started = false, wasUp = false;
  const bool up = (WiFi.status() == WL_CONNECTED);
  if (up && !wasUp) { Serial.print("Wi-Fi: connected, IP "); Serial.println(WiFi.localIP()); }
  if (!up && wasUp) Serial.println("Wi-Fi: connection lost");
  wasUp = up;
  if (!up && (!started || millis() - lastBegin >= WIFI_RETRY_MS)) {
    started = true;
    lastBegin = millis();
    Serial.print("Wi-Fi: connecting to ");
    Serial.println(creds.wifiSsid);
    WiFi.begin(creds.wifiSsid.c_str(), creds.wifiPass.c_str());
  }
}

void maintainMqtt() {
  if (WiFi.status() != WL_CONNECTED || mqtt.connected()) return;
  const uint32_t now = millis();
  if (now - lastMqttTry < backoffMs) return;
  lastMqttTry = now;
  if (mqttConnect()) {
    Serial.println("MQTT: connected over TLS, broker certificate verified");
    backoffMs = BACKOFF_START_MS;
    reconnects++;
  } else {
    Serial.print("MQTT: failed, state ");
    Serial.println(mqttStateText(mqtt.state()));
    backoffMs = std::min<uint32_t>(backoffMs * 2, BACKOFF_MAX_MS) + (millis() % 500);
    Serial.print("MQTT: next try in ");
    Serial.print(backoffMs / 1000.0f, 1);
    Serial.println(" s");
  }
}

void initSecureElement() {
  if (!atecc.begin(IoTPins::ATECC608A_ADDR, Wire, Serial)) {
    Serial.println("ATECC608A not found at 0x60 (check the Qwiic cable). Continuing without signing.");
    return;
  }

  if (!atecc.readConfigZone(false)) {
    Serial.println("ATECC608A: failed to read config zone. Continuing without signing.");
    return;
  }

  char snHex[SERIAL_NUMBER_SIZE * 2 + 1];
  toHex(atecc.serialNumber, SERIAL_NUMBER_SIZE, snHex);
  Serial.print("ATECC608A serial: ");
  Serial.println(snHex);
  Serial.print("ATECC608A locks: config=");
  Serial.print(atecc.configLockStatus ? "locked" : "unlocked");
  Serial.print(" dataOTP=");
  Serial.print(atecc.dataOTPLockStatus ? "locked" : "unlocked");
  Serial.print(" slot0=");
  Serial.println(atecc.slot0LockStatus ? "locked" : "unlocked");

  if (!atecc.configLockStatus || !atecc.dataOTPLockStatus) {
    Serial.println("ATECC608A NOT PROVISIONED — ask a TA (do not lock it yourself)");
    return;
  }
  if (!atecc.generatePublicKey(0, false)) {
    Serial.println("ATECC608A: failed to read public key from slot 0. Continuing without signing.");
    return;
  }

  memcpy(devicePubKey, atecc.publicKey64Bytes, sizeof(devicePubKey));
  char pubHex[129];
  toHex(devicePubKey, sizeof(devicePubKey), pubHex);
  Serial.print("ATECC608A slot 0 pubkey: ");
  Serial.println(pubHex);
  eccSigning = true;
}

// Sign the exact payload bytes. sigHex needs 129 chars. Returns false on any error.
bool signPayload(const char* payload, char* sigHex) {
  if (!eccSigning || payload == nullptr || sigHex == nullptr) {
    return false;
  }

  uint8_t digest[32] = {0};
  const mbedtls_md_info_t* mdInfo = mbedtls_md_info_from_type(MBEDTLS_MD_SHA256);
  if (mdInfo == nullptr) {
    return false;
  }
  if (mbedtls_md(mdInfo, reinterpret_cast<const unsigned char*>(payload), strlen(payload), digest) != 0) {
    return false;
  }

  if (!atecc.createSignature(digest, 0)) {
    return false;
  }

  toHex(atecc.signature, 64, sigHex);
  return true;
}

// ============================================================================================
// MPU6050 Vibration Sampling (Welford 3D AC RMS) & Telemetry
// ============================================================================================

void resetRmsAccumulator() {
  vibCount = 0;
  vibMeanX = vibMeanY = vibMeanZ = 0.0;
  vibM2X   = vibM2Y   = vibM2Z   = 0.0;
}

void sampleMpu() {
  if (!mpuOk) return;
  if (!mpu.getEvent(&lastAccel, &lastGyro, &lastTemp)) return;
  hasMpuSample = true;

  const double x = lastAccel.acceleration.x;
  const double y = lastAccel.acceleration.y;
  const double z = lastAccel.acceleration.z;

  vibCount++;

  const double dx = x - vibMeanX;
  vibMeanX += dx / vibCount;
  vibM2X   += dx * (x - vibMeanX);

  const double dy = y - vibMeanY;
  vibMeanY += dy / vibCount;
  vibM2Y   += dy * (y - vibMeanY);

  const double dz = z - vibMeanZ;
  vibMeanZ += dz / vibCount;
  vibM2Z   += dz * (z - vibMeanZ);
}

void finalizeRmsWindow() {
  if (vibCount >= 2) {
    const double varX = vibM2X / vibCount;
    const double varY = vibM2Y / vibCount;
    const double varZ = vibM2Z / vibCount;
    lastRms = (float)sqrt(fmax(0.0, varX + varY + varZ));  // m/s^2 (gravity removed)
    hasRms = true;
    resetRmsAccumulator();
  }
}

int readPotPercent() {
  return constrain((int)map(analogRead(IoTPins::POT_ADC), 0, 4095, 0, 100), 0, 100);
}

bool publishTelemetry() {
  if (!mqtt.connected()) return false;

  if (mpuOk && !hasMpuSample) {
    sampleMpu();
  }
  finalizeRmsWindow();

  char ax[16] = "null", ay[16] = "null", az[16] = "null";
  char gx[16] = "null", gy[16] = "null", gz[16] = "null";
  char temp[16] = "null", rms[16] = "null";

  if (mpuOk && hasMpuSample) {
    snprintf(ax,   sizeof ax,   "%.3f", lastAccel.acceleration.x);  // m/s^2
    snprintf(ay,   sizeof ay,   "%.3f", lastAccel.acceleration.y);
    snprintf(az,   sizeof az,   "%.3f", lastAccel.acceleration.z);
    snprintf(gx,   sizeof gx,   "%.3f", lastGyro.gyro.x);           // rad/s
    snprintf(gy,   sizeof gy,   "%.3f", lastGyro.gyro.y);
    snprintf(gz,   sizeof gz,   "%.3f", lastGyro.gyro.z);
    snprintf(temp, sizeof temp, "%.2f", lastTemp.temperature);      // deg C
  }
  if (mpuOk && hasRms) {
    snprintf(rms,  sizeof rms,  "%.4f", lastRms);                   // m/s^2 (3D AC RMS)
  }

  char buf[384];
  snprintf(buf, sizeof buf,
           "{\"seq\":%lu,\"ax\":%s,\"ay\":%s,\"az\":%s,"
           "\"gx\":%s,\"gy\":%s,\"gz\":%s,\"temp_c\":%s,"
           "\"rms\":%s,\"pot_pct\":%d,\"rssi\":%d,\"uptime_s\":%lu}",
           (unsigned long)(++seqNo), ax, ay, az, gx, gy, gz, temp, rms,
           readPotPercent(), (int)WiFi.RSSI(), (unsigned long)(millis() / 1000));
  bool ok = mqtt.publish(TOPIC_TELEMETRY.c_str(), buf, false);
  Serial.print(ok ? "PUB " : "PUB FAILED ");
  Serial.print(TOPIC_TELEMETRY);
  Serial.print("  ");
  Serial.println(buf);

  if (ok && eccSigning) {
    char sigHex[129];
    if (signPayload(buf, sigHex)) {
      char sigMsg[200];
      snprintf(sigMsg, sizeof sigMsg, "{\"seq\":%lu,\"alg\":\"ES256\",\"sig\":\"%s\"}",
               (unsigned long)seqNo, sigHex);
      mqtt.publish(TOPIC_SIG.c_str(), sigMsg, false);
      Serial.print("SIG ");
      Serial.println(sigHex);
      sigOk++;
    } else {
      Serial.println("SIG FAILED (ATECC608A did not sign)");
      sigFail++;
    }
  }
  return ok;
}

// ============================================================================================
// Serial console (given)
// ============================================================================================

void printHelp() {
  Serial.println("Commands: HELP | STATUS | PUB | PUBKEY | CA GOOD | CA WRONG | PROVISION | FORGET");
}

void printStatus() {
  Serial.print("Team "); Serial.print(TEAM_ID); Serial.print("  client id "); Serial.println(clientId);
  printCredentials();
  Serial.print("  Wi-Fi: "); Serial.println(WiFi.status() == WL_CONNECTED ? "connected" : "down");
  Serial.print("  MQTT : "); Serial.println(mqttStateText(mqtt.state()));
  Serial.print("  TLS CA: "); Serial.println(useWrongCa ? "WRONG CA (demo)" : "DigiCert Global Root G2");
  Serial.print("  MPU6050: "); Serial.println(mpuOk ? "ok" : "not found");
  Serial.print("  signing: "); Serial.println(eccSigning ? "ATECC608A slot 0" : "off");
  Serial.print("  published ok/failed: "); Serial.print(pubOk); Serial.print("/"); Serial.print(pubFail);
  Serial.print("  signed ok/failed: "); Serial.print(sigOk); Serial.print("/"); Serial.println(sigFail);
}

void goOfflineCleanly() {
  if (mqtt.connected()) {
    mqtt.publish(TOPIC_STATUS.c_str(), "offline", true);
    mqtt.disconnect();
  }
}

void handleCommand(String line) {
  line.trim();
  line.toUpperCase();
  if (line.length() == 0) return;
  if (line == "HELP")   { printHelp(); return; }
  if (line == "STATUS") { printStatus(); return; }
  if (line == "PUB") {
    if (!mqtt.connected()) { Serial.println("ERR not connected to the broker"); return; }
    if (publishTelemetry()) pubOk++; else pubFail++;
    return;
  }
  if (line == "PUBKEY") {
    if (!eccSigning) { Serial.println("ERR no device key (chip missing or not provisioned)"); return; }
    char hex[129];
    toHex(devicePubKey, 64, hex);
    Serial.println(hex);
    return;
  }
  if (line == "CA WRONG" || line == "CA GOOD") {
    useWrongCa = (line == "CA WRONG");
    goOfflineCleanly();
    net.stop();
    configureMqtt();
    backoffMs = BACKOFF_START_MS;
    lastMqttTry = millis() - backoffMs;   // try again right away
    Serial.println("OK reconnecting with the selected CA");
    return;
  }
  if (line == "FORGET") { goOfflineCleanly(); forgetCredentials(); Serial.println("Rebooting..."); ESP.restart(); return; }
  if (line == "PROVISION") { goOfflineCleanly(); runProvisioning(); Serial.println("Rebooting..."); ESP.restart(); return; }
  Serial.println("ERR unknown command. Type HELP");
}

void pollConsole() {
  static String buf;
  while (Serial.available()) {
    char c = (char)Serial.read();
    if (c == '\r') continue;
    if (c == '\n') { handleCommand(buf); buf = ""; continue; }
    if (buf.length() < 60) buf += c;
  }
}

// ============================================================================================

void setup() {
  iotStartSerial("Laundry Monitor");
  iotInitI2C();   // default 100 kHz: the ATECC608A wake-up pulse relies on it
  iotInitSPI();
  iotInitDisplay();
  pinMode(IoTPins::POT_ADC, INPUT);

  mpuOk = mpu.begin(MPU6050_ADDR, &Wire);
  if (mpuOk) {
    mpu.setAccelerometerRange(MPU6050_RANGE_4_G);
    mpu.setGyroRange(MPU6050_RANGE_250_DEG);
    mpu.setFilterBandwidth(MPU6050_BAND_21_HZ);
    Serial.println("MPU6050 OK at 0x68");
    sampleMpu();
  } else {
    Serial.println("MPU6050 not found at 0x68 (accel/gyro/temp/rms will be null)");
  }

  initSecureElement();

  uint64_t chip = ESP.getEfuseMac();
  char idbuf[32];
  snprintf(idbuf, sizeof idbuf, "iot-%s-%08lX", TEAM_ID, (unsigned long)(chip & 0xFFFFFFFF));
  clientId = idbuf;

  Serial.println("Type PROVISION (new credentials) or FORGET (erase) within 3 s...");
  iotDisplayLines("Laundry Monitor", "PROVISION/FORGET?", "(3 s, Serial)");
  String cmd = iotReadLine(3000);
  cmd.toUpperCase();
  if (cmd == "FORGET") forgetCredentials();

  bool haveCreds = loadCredentials();
  if (cmd == "PROVISION" || !haveCreds) {
    if (!haveCreds) Serial.println("No credentials in NVS yet.");
    iotDisplayLines("Laundry Monitor", "Provisioning:", "use Serial Monitor");
    runProvisioning();
  } else {
    Serial.println("Credentials loaded from NVS:");
    printCredentials();
  }

  WiFi.mode(WIFI_STA);
  configureMqtt();
  printHelp();
}

void loop() {
  pollConsole();
  maintainWiFi();
  maintainMqtt();
  mqtt.loop();

  static uint32_t lastSample = 0;
  if (iotEvery(MPU_SAMPLE_MS, lastSample)) {
    sampleMpu();
  }

  static uint32_t lastPub = 0;
  if (iotEvery(PERIOD_MS, lastPub)) {
    if (mqtt.connected()) {
      if (publishTelemetry()) pubOk++; else pubFail++;
    } else {
      finalizeRmsWindow();   // keep window fresh and avoid accumulating stale samples while offline
    }
  }

  static uint32_t lastDraw = 0;
  if (iotEvery(1000, lastDraw)) {
    const bool w = (WiFi.status() == WL_CONNECTED);
    iotDisplayLines(String("Laundry Monitor"),
                    w ? String("WiFi ok") : String("WiFi: down"),
                    mqtt.connected() ? String("TLS verified") : String("MQTT: retrying"),
                    eccSigning ? "signed " + String((unsigned long)sigOk) : String("not signing"));
  }
}