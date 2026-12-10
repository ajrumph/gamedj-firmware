/*
  Game Watching DJ — camera + relay firmware with phone-based Wi-Fi setup
  -------------------------------------------------------------------
  Board: AI Thinker ESP32-CAM.

  Libraries: WiFiManager by tzapu (v2.0.17 or newer).
             Everything else ships with the ESP32 board package.

  What the customer does:
    1. Plug in. LED blinks slowly = setup mode.
    2. On their phone, join the Wi-Fi network "GameDJ-Setup-XXXX".
    3. A setup page opens. Pick home Wi-Fi, type password, tap Save.
    4. LED goes solid = connected. The unit registers itself with the website.
    5. On the same Wi-Fi, they sign in at the website and tap "Add my Game DJ".
       (No pairing code. Until it's added to an account, the unit keeps TV audio.)

  Re-entering setup later (new router or new Wi-Fi password):
    Unplug, plug back in, and within 3 seconds unplug and plug in again
    (or press the reset button twice). LED blinks slowly = setup mode.
    This keeps the unit on its account.

  LED:
    quick double-blink = booting (press reset again now to enter setup)
    slow blink         = setup mode, join GameDJ-Setup-XXXX from your phone
    solid              = connected and running
    fast blink         = problem (Wi-Fi down or server unreachable)

  Bench tools (Serial Monitor, 115200 baud, line ending "Newline"):
    factory  -> erase Wi-Fi + device token, reboot into setup. The next time it
                registers, the website releases it from any account, so the
                customer can add it. Run before boxing a unit you tested.
    status   -> print board, device ID, Wi-Fi, registration state
    music    -> switch relay to music (wiring check; next snapshot may switch back)
    tv       -> switch relay to TV audio
*/

// ============================ BOARD =================================
// The only supported board is the AI Thinker ESP32-CAM (the flash command may
// still pass -DBOARD_AI_THINKER; without it this default applies).
#if !defined(BOARD_AI_THINKER)
  #define BOARD_AI_THINKER
#endif
// =====================================================================

#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiMulti.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Preferences.h>
#include <HTTPUpdate.h>
#include "esp_camera.h"
#include "soc/soc.h"
#include "soc/rtc_cntl_reg.h"
#include <WiFiServer.h>
#include <WiFiUdp.h>
#include "mdns.h"
#include "mbedtls/pk.h"
#include "mbedtls/rsa.h"
#include "esp_random.h"
void remoteLog(const String& msg);
void checkForUpdate();

// ====================== SETTINGS — CHANGE THESE ======================
// Base44 function addresses (custom domain mygamedj.com)
const char* REGISTER_URL = "https://mygamedj.com/functions/registerDevice";
const char* SNAPSHOT_URL = "https://mygamedj.com/functions/analyzeFrame";
// PIN_TEST=1 builds a bench-test firmware: after boot and the update check it
// cycles relay pins 13, 14, 15 and 2 together (2 s on, 2 s off) and logs readbacks.
// A normal power cycle re-checks for updates first, so it can be replaced by a normal release.
#define PIN_TEST 0
const char* FIRMWARE_VERSION = "1.11.0";

// Over-the-air updates. Each board reads <MANIFEST_BASE><board folder>/manifest.json:
//   {"version":"1.3.1","url":"https://.../GameWatchingDJ-1.3.1.bin"}
// To move updates to Base44 later, ship one release that changes MANIFEST_BASE.
const char* MANIFEST_BASE = "https://raw.githubusercontent.com/ajrumph/gamedj-updates/main/";
const unsigned long UPDATE_CHECK_MS = 6UL * 60 * 60 * 1000;   // every 6 hours

// Remote diagnostics: short event messages (boot, audio switches, errors) go to
// this private ntfy.sh topic so problems can be read without a USB cable.
// Set REMOTE_LOG to false to turn it off.
const bool  REMOTE_LOG     = true;
const char* REMOTE_LOG_URL = "https://ntfy.sh/gamedj-ajrumph-8e597536";

// AEDIKO 2-channel relay module: turns ON (music) when its IN pin is pulled LOW
// (confirmed Nov 19: red light on with LOW). For OFF (TV) the pin is released
// (input, no drive) so 3.3 V logic can't leave a 5 V module half-on.
const int RELAY_ON  = LOW;


const unsigned long DOUBLE_RESET_WINDOW_MS = 3000;
const int           MAX_FAILURES_BEFORE_TV = 5;   // fall back to TV audio if server stops answering
// =====================================================================

#if defined(BOARD_AI_THINKER)
  const char* BOARD_NAME = "AI Thinker ESP32-CAM";
  const char* BOARD_FOLDER = "esp32cam";
  // Avoid GPIO12 (can stop the board booting) and GPIO0/GPIO4.
  const int RELAY_PIN_L = 13;
  const int RELAY_PIN_R = 14;
  const int STATUS_LED  = 33;   // red LED on back of board, ON when LOW
  const int LED_ON_LEVEL = LOW;
  const int FLASH_LED   = 4;    // bright white flash LED — keep off

  #define PWDN_GPIO_NUM     32
  #define RESET_GPIO_NUM    -1
  #define XCLK_GPIO_NUM      0
  #define SIOD_GPIO_NUM     26
  #define SIOC_GPIO_NUM     27
  #define Y9_GPIO_NUM       35
  #define Y8_GPIO_NUM       34
  #define Y7_GPIO_NUM       39
  #define Y6_GPIO_NUM       36
  #define Y5_GPIO_NUM       21
  #define Y4_GPIO_NUM       19
  #define Y3_GPIO_NUM       18
  #define Y2_GPIO_NUM        5
  #define VSYNC_GPIO_NUM    25
  #define HREF_GPIO_NUM     23
  #define PCLK_GPIO_NUM     22

#else
  #error "Pick a board in the BOARD section at the top of the sketch."
#endif

const int LED_OFF_LEVEL = (LED_ON_LEVEL == HIGH) ? LOW : HIGH;

// ---------------------------------------------------------------------
enum LedMode { LED_BOOT, LED_SETUP, LED_OK, LED_ERROR };
volatile LedMode ledMode = LED_BOOT;

enum AudioSource { AUDIO_TV, AUDIO_MUSIC };
AudioSource audioSource = AUDIO_TV;

Preferences prefs;
WiFiManager wm;

String deviceId;      // unique per board, from the chip's MAC
String apName;        // "GameDJ-Setup-XXXX"
String deviceToken;   // issued by Base44 when the unit registers

WiFiClientSecure tlsClient;
HTTPClient snapHttp;
int consecutiveFailures = 0;
int failsSinceGood = 0;          // failed uploads since the last good answer (successes reset it)

// ============================ LED ====================================
void ledSet(bool on) { digitalWrite(STATUS_LED, on ? LED_ON_LEVEL : LED_OFF_LEVEL); }

void ledTask(void*) {
  bool on = false;
  for (;;) {
    switch (ledMode) {
      case LED_OK:
        ledSet(true);
        vTaskDelay(pdMS_TO_TICKS(200));
        break;
      case LED_SETUP:
        on = !on; ledSet(on);
        vTaskDelay(pdMS_TO_TICKS(600));
        break;
      case LED_ERROR:
        on = !on; ledSet(on);
        vTaskDelay(pdMS_TO_TICKS(120));
        break;
      case LED_BOOT:
      default:
        ledSet(true);  vTaskDelay(pdMS_TO_TICKS(80));
        ledSet(false); vTaskDelay(pdMS_TO_TICKS(120));
        ledSet(true);  vTaskDelay(pdMS_TO_TICKS(80));
        ledSet(false); vTaskDelay(pdMS_TO_TICKS(700));
        break;
    }
  }
}

// =========================== AUDIO ===================================
// Music: drive the pin LOW (proven to switch the relay on in 1.3.2).
// TV: release the pin (input) so the module's own 5V pull-up turns it fully off
// (proven off in 1.3.1). Order matters: set OUTPUT first, then LOW.
// Relay boards come as "low-trigger" (jumper on Low, or active-low boards) and
// "high-trigger" (jumper on High). Auto-detected at boot from the released pins:
// a low-trigger board holds the input high (reads 1 with the internal pull-up AND
// pull-down); a high-trigger board holds it low (reads 0 on both). Anything else
// (unconnected, ambiguous) defaults to low-trigger.
bool relayActiveLow = true;
String relayPolarityInfo = "";
void detectRelayPolarity() {
  const int pins[2] = {RELAY_PIN_L, RELAY_PIN_R};
  int up = 0, down = 0;
  for (int i = 0; i < 2; i++) {
    pinMode(pins[i], INPUT_PULLUP);   delay(30); up   += digitalRead(pins[i]);
    pinMode(pins[i], INPUT_PULLDOWN); delay(30); down += digitalRead(pins[i]);
    pinMode(pins[i], INPUT);
  }
  relayActiveLow = !(up == 0 && down == 0);
  relayPolarityInfo = String("relay polarity: ") + (relayActiveLow ? "low-trigger" : "HIGH-trigger") +
                      " (pull-up reads " + up + "/2, pull-down reads " + down + "/2)";
}

void relayPin(int pin, bool on) {
  if (on) {
    pinMode(pin, OUTPUT);
    digitalWrite(pin, relayActiveLow ? LOW : HIGH);
  } else {
    pinMode(pin, INPUT);
  }
}

void setAudio(AudioSource src) {
  bool on = (src == AUDIO_MUSIC);
  relayPin(RELAY_PIN_L, on);
  relayPin(RELAY_PIN_R, on);
  bool changed = (src != audioSource);
  audioSource = src;
  if (changed) remoteLog(String("audio -> ") + (src == AUDIO_MUSIC ? "MUSIC" : "TV") +
                         " (pins " + RELAY_PIN_L + "=" + digitalRead(RELAY_PIN_L) + ", " + RELAY_PIN_R + "=" + digitalRead(RELAY_PIN_R) + ")");
}

// ========================== HELPERS ==================================
// Pulls "value" out of {"key":"value"} without needing a JSON library.
String jsonString(const String& body, const char* key) {
  String needle = String("\"") + key + "\"";
  int k = body.indexOf(needle);
  if (k < 0) return "";
  int colon = body.indexOf(':', k + needle.length());
  if (colon < 0) return "";
  int q1 = body.indexOf('"', colon + 1);
  if (q1 < 0) return "";
  int q2 = body.indexOf('"', q1 + 1);
  if (q2 < 0) return "";
  return body.substring(q1 + 1, q2);
}

// Pulls a number out of {"key":12} (or "key":"12"); returns -1 if missing.
long jsonNumber(const String& body, const char* key) {
  String needle = String("\"") + key + "\"";
  int k = body.indexOf(needle);
  if (k < 0) return -1;
  int colon = body.indexOf(':', k + needle.length());
  if (colon < 0) return -1;
  int i = colon + 1;
  while (i < (int)body.length() && (body[i] == ' ' || body[i] == '"')) i++;
  if (i >= (int)body.length() || body[i] < '0' || body[i] > '9') return -1;
  return body.substring(i).toInt();
}

// Pulls a decimal number such as 1.3 out of {"key":1.3}; returns the value in
// milliseconds, or -1 if missing. (1.5.0: the server may now ask for sub-2-second checks.)
long jsonSecondsAsMs(const String& body, const char* key) {
  String needle = String("\"") + key + "\"";
  int k = body.indexOf(needle);
  if (k < 0) return -1;
  int colon = body.indexOf(':', k + needle.length());
  if (colon < 0) return -1;
  int i = colon + 1;
  while (i < (int)body.length() && (body[i] == ' ' || body[i] == '"')) i++;
  if (i >= (int)body.length() || body[i] < '0' || body[i] > '9') return -1;
  float v = body.substring(i).toFloat();
  if (v <= 0) return -1;
  return (long)(v * 1000.0f);
}

// How often to ask the server. The server may stretch this (steady game
// footage) via "next_in_seconds"; clamped so a bad reply can never starve
// or flood it. Missing field -> the original 3 s cadence.
unsigned long snapshotIntervalMs = 3000;
const unsigned long MIN_INTERVAL_MS = 1000, MAX_INTERVAL_MS = 30000;  // 1.8.0: ceiling raised to 30 s for smart pacing

void remoteLog(const String& msg) {
  Serial.println("[log] " + msg);
  if (!REMOTE_LOG || WiFi.status() != WL_CONNECTED) return;
  WiFiClientSecure c;
  c.setInsecure();
  HTTPClient h;
  h.setTimeout(5000);
  if (!h.begin(c, REMOTE_LOG_URL)) return;
  h.addHeader("Content-Type", "text/plain");
  h.POST(deviceId.substring(8) + " v" + FIRMWARE_VERSION + ": " + msg);
  h.end();
}

void factoryReset() {
  Serial.println("Factory reset: erasing Wi-Fi and device token...");
  prefs.clear();
  wm.resetSettings();
  delay(500);
  ESP.restart();
}

void printStatus() {
  Serial.printf("Board: %s\n", BOARD_NAME);
  Serial.printf("Firmware: %s\n", FIRMWARE_VERSION);
  Serial.printf("Device ID: %s\n", deviceId.c_str());
  Serial.printf("Setup network: %s\n", apName.c_str());
  Serial.printf("Wi-Fi: %s (%s)\n", WiFi.SSID().c_str(),
                WiFi.status() == WL_CONNECTED ? WiFi.localIP().toString().c_str() : "not connected");
  Serial.printf("Registered: %s\n", deviceToken.length() ? "yes" : "no");
  Serial.printf("Audio: %s\n", audioSource == AUDIO_MUSIC ? "MUSIC" : "TV");
}

void handleSerial() {
  if (!Serial.available()) return;
  String cmd = Serial.readStringUntil('\n');
  cmd.trim();
  if (cmd == "factory") factoryReset();
  else if (cmd == "status") printStatus();
  else if (cmd == "music") setAudio(AUDIO_MUSIC);
  else if (cmd == "tv") setAudio(AUDIO_TV);
  else if (cmd == "update") checkForUpdate();
}

// ======================= DOUBLE RESET ================================
// A flag is written to flash at boot and cleared after 3 seconds.
// If the board boots again while the flag is still set, the user
// reset/replugged twice quickly -> open the setup portal.
bool checkDoubleReset() {
  if (prefs.getBool("drd", false)) {
    prefs.putBool("drd", false);
    Serial.println("Double reset detected -> setup mode");
    return true;
  }
  prefs.putBool("drd", true);
  ledMode = LED_BOOT;
  delay(DOUBLE_RESET_WINDOW_MS);
  prefs.putBool("drd", false);
  return false;
}

// ======================== REGISTRATION ===============================
// The unit introduces itself to the website. No pairing code: the website
// creates a Device record the first time it sees this device ID, and the
// customer claims it from their account while on the same home Wi-Fi.
//   Sends:   {"device_id","token","firmware","board"}  (token empty if new or factory reset)
//   Returns: {"token":"...","claimed":true|false}
// An empty token tells the website this is a fresh start, so it issues a new
// token and releases the unit from any previous account.
bool registerDevice() {
  WiFiClientSecure client;
  client.setInsecure();  // TODO for wide release: pin Base44's root certificate
  HTTPClient http;
  http.setTimeout(15000);
  if (!http.begin(client, REGISTER_URL)) return false;
  http.addHeader("Content-Type", "application/json");

  String body = String("{\"device_id\":\"") + deviceId +
                "\",\"token\":\"" + deviceToken +
                "\",\"firmware\":\"" + FIRMWARE_VERSION +
                "\",\"board\":\"" + BOARD_NAME + "\"}";
  int status = http.POST(body);
  String resp = http.getString();
  http.end();
  Serial.printf("Register response %d\n", status);

  if (status != 200) return false;
  String token = jsonString(resp, "token");
  if (token.length() == 0) return false;
  if (token != deviceToken) {
    deviceToken = token;
    prefs.putString("token", token);
  }
  Serial.println(resp.indexOf("\"claimed\":true") >= 0
                 ? "Registered. Added to an account."
                 : "Registered. Waiting for the owner to tap Add on the website.");
  return true;
}

// Keep trying until the website answers. TV audio stays on meanwhile.
void registerUntilDone() {
  while (!registerDevice()) {
    ledMode = LED_ERROR;
    Serial.println("Could not reach the website to register, retrying in 10 s...");
    delay(10000);
  }
}

// ===================== WI-FI + SETUP PORTAL ==========================
// Connection health reported to the website with every check.
unsigned int wifiDrops = 0;          // times Wi-Fi dropped since this boot
String resetReasonText = "unknown";  // why the board last restarted
wifi_power_t gTxPower = WIFI_POWER_19_5dBm;   // full power: a weak uplink was dropping checks
bool stableMarked = false;

String resetReasonName(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "poweron";
    case ESP_RST_EXT:       return "ext";
    case ESP_RST_SW:        return "sw";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "int_wdt";
    case ESP_RST_TASK_WDT:  return "task_wdt";
    case ESP_RST_WDT:       return "wdt";
    case ESP_RST_DEEPSLEEP: return "deepsleep";
    case ESP_RST_BROWNOUT:  return "brownout";
    default:                return "unknown";
  }
}

void lowerTxPower() {
#if defined(BOARD_AI_THINKER)
  // Normal power is 15 dBm (about 1.6x the range of the old 11 dBm setting).
  // The Wi-Fi start-up current spike can freeze or reset the board on weak
  // power, so if the last boot died before running 2 minutes, this boot uses 11 dBm.
  WiFi.setTxPower(gTxPower);
#endif
  WiFi.setSleep(false);
}

void configurePortal() {
  WiFi.mode(WIFI_STA);
  lowerTxPower();
  wm.setTitle("Game Watching DJ Setup");
  wm.setClass("invert");                       // dark theme
  std::vector<const char*> menu = {"wifi", "exit"};
  wm.setMenu(menu);                            // hide advanced pages
  wm.setConnectTimeout(20);
  wm.setWiFiAPChannel(11);                     // channel 1 is usually crowded
  wm.setWiFiAutoReconnect(true);
  wm.setAPCallback([](WiFiManager*) {
    lowerTxPower();
    ledMode = LED_SETUP;
    Serial.printf("Setup portal open: join \"%s\" from a phone\n", apName.c_str());
  });
}

// ---- Remembered networks: up to 4, most recently used first. -----------
// Every network the unit joins (including through the setup page) is saved here.
// At start-up and when the link drops, it joins the strongest one it can see.
const int MAX_NETS = 4;
String netSsid(int i) { return prefs.getString((String("ns") + i).c_str(), ""); }
String netPass(int i) { return prefs.getString((String("np") + i).c_str(), ""); }

void saveNetwork(const String& ssid, const String& pass) {
  if (ssid.length() == 0) return;
  if (netSsid(0) == ssid && netPass(0) == pass) return;   // already first, no flash write
  String s[MAX_NETS], p[MAX_NETS];
  int n = 0;
  s[n] = ssid; p[n] = pass; n++;
  for (int i = 0; i < MAX_NETS && n < MAX_NETS; i++) {
    String ss = netSsid(i);
    if (ss.length() == 0 || ss == ssid) continue;
    s[n] = ss; p[n] = netPass(i); n++;
  }
  for (int i = 0; i < MAX_NETS; i++) {
    prefs.putString((String("ns") + i).c_str(), i < n ? s[i] : String(""));
    prefs.putString((String("np") + i).c_str(), i < n ? p[i] : String(""));
  }
  Serial.printf("Saved Wi-Fi network \"%s\" (%d remembered)\n", ssid.c_str(), n);
}

// Join the strongest remembered network. Only useful with 2+ remembered; with
// one, the normal path below does the same job.
bool joinKnownNetworks(unsigned long timeoutMs) {
  WiFiMulti multi;
  int count = 0;
  for (int i = 0; i < MAX_NETS; i++) {
    String ss = netSsid(i);
    if (ss.length() == 0) continue;
    multi.addAP(ss.c_str(), netPass(i).c_str());
    count++;
  }
  if (count < 2) return false;
  WiFi.mode(WIFI_STA);
  lowerTxPower();
  return multi.run(timeoutMs) == WL_CONNECTED;
}

// Auto-roam: the Wi-Fi chip stays on its first network until it drops, even when a remembered
// network is much stronger. Every minute on weak signal (and only on game audio, the scan takes
// ~2 s), look for a remembered network at least 10 dB stronger and move to it.
void roamCheck() {
  static unsigned long lastCheck = millis();
  int cur = WiFi.RSSI();
  bool weak = cur <= -72;
  // Weak signal: look every minute for a network 10 dB better. Decent signal: every 5 minutes for one
  // 12 dB better (an extender can show a fair signal but a slow link back to the router).
  if (millis() - lastCheck < (weak ? 60000UL : 300000UL)) return;
  lastCheck = millis();
  if (audioSource != AUDIO_TV || WiFi.status() != WL_CONNECTED) return;
  int margin = weak ? 10 : 12;
  int saved = 0; for (int i = 0; i < MAX_NETS; i++) if (netSsid(i).length()) saved++;
  if (saved < 2) return;   // nothing else to move to
  int n = WiFi.scanNetworks(false, false, false, 300);
  int best = -127; String bestSsid;
  for (int i = 0; i < n; i++) {
    String name = WiFi.SSID(i);
    for (int j = 0; j < MAX_NETS; j++) if (name.length() && name == netSsid(j) && WiFi.RSSI(i) > best) { best = WiFi.RSSI(i); bestSsid = name; }
  }
  WiFi.scanDelete();
  if (bestSsid.length() && bestSsid != WiFi.SSID() && best >= cur + margin) {
    remoteLog("wifi roam: " + WiFi.SSID() + " " + String(cur) + " dBm -> " + bestSsid + " " + String(best) + " dBm");
    WiFi.disconnect();
    delay(200);
    if (!joinKnownNetworks(15000)) WiFi.begin();
  } else {
    static unsigned long lastNote = 0;
    if (weak && millis() - lastNote > 600000UL) { lastNote = millis(); remoteLog("weak wifi " + String(cur) + " dBm on " + WiFi.SSID() + ", no stronger remembered network (" + String(saved) + " saved)"); }
  }
}

bool trySavedWiFi(unsigned long timeoutMs) {
  WiFi.begin();
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < timeoutMs) delay(250);
  return WiFi.status() == WL_CONNECTED;
}

void connectWiFi(bool forceSetup) {
  // Open setup if asked to (double reset) or if this unit has never joined Wi-Fi.
  bool usePortal = forceSetup || !wm.getWiFiIsSaved();

  while (true) {
    bool connected;

    if (usePortal) {
      Serial.printf("Opening setup network %s\n", apName.c_str());
      // Start the radio in AP mode at low power first, so the setup network
      // doesn't come up at full power and brown out the board.
      WiFi.mode(WIFI_AP_STA);
      lowerTxPower();
      delay(200);
      // First-time setup / new network: wait on the portal until the user saves.
      wm.setConfigPortalTimeout(0);
      ledMode = LED_SETUP;
      connected = wm.startConfigPortal(apName.c_str());
      // User tapped "Exit" without saving -> fall back to the saved network.
      if (!connected) connected = trySavedWiFi(15000);
    } else {
      Serial.println("Joining saved Wi-Fi");
      // Already set up: join saved Wi-Fi. If the router is slow to come back
      // after a power cut, open the portal for 3 minutes, then retry — never
      // get stuck in setup mode forever.
      ledMode = LED_BOOT;
      wm.setConfigPortalTimeout(180);
      connected = joinKnownNetworks(20000);
      if (!connected) connected = wm.autoConnect(apName.c_str());
    }

    if (connected) {
      Serial.printf("Wi-Fi connected: %s  IP %s\n", WiFi.SSID().c_str(), WiFi.localIP().toString().c_str());
      saveNetwork(WiFi.SSID(), WiFi.psk());
      return;
    }

    ledMode = LED_ERROR;
    Serial.println("Wi-Fi not connected, retrying...");
    delay(5000);
    usePortal = !wm.getWiFiIsSaved();
  }
}

// ====================== OVER-THE-AIR UPDATES =========================
// true if version a is newer than b ("1.10.0" > "1.9.3")
bool isNewer(const String& a, const String& b) {
  int ai = 0, bi = 0;
  for (int part = 0; part < 3; part++) {
    long av = a.substring(ai).toInt(), bv = b.substring(bi).toInt();
    if (av != bv) return av > bv;
    ai = a.indexOf('.', ai); bi = b.indexOf('.', bi);
    if (ai < 0 || bi < 0) return ai >= 0 && bi < 0;
    ai++; bi++;
  }
  return false;
}

// Checks the manifest; if a newer version exists, installs it and reboots.
// Only call while on TV audio. Returns quietly on any problem.
bool updateRetrySoon = false;   // a failed check or download retries in 15 minutes, not 6 hours
void checkForUpdate() {
  updateRetrySoon = false;
  String manifestUrl = String(MANIFEST_BASE) + BOARD_FOLDER + "/manifest.json";
  Serial.printf("Checking for update: %s\n", manifestUrl.c_str());

  WiFiClientSecure client;
  client.setInsecure();  // TODO for wide release: pin root certificates
  HTTPClient http;
  http.setTimeout(10000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, manifestUrl)) return;
  int status = http.GET();
  String body = (status == 200) ? http.getString() : "";
  http.end();
  if (status != 200) {
    Serial.printf("Update check failed: HTTP %d\n", status);
    remoteLog("update check failed: HTTP " + String(status));
    updateRetrySoon = true;
    return;
  }

  String latest = jsonString(body, "version");
  String binUrl = jsonString(body, "url");
  if (latest.length() == 0 || binUrl.length() == 0) return;
  if (!isNewer(latest, FIRMWARE_VERSION)) {
    Serial.printf("Firmware up to date (%s)\n", FIRMWARE_VERSION);
    remoteLog(String("firmware up to date (") + FIRMWARE_VERSION + ")");
    return;
  }

  Serial.printf("Updating %s -> %s\n", FIRMWARE_VERSION, latest.c_str());
  remoteLog("updating to " + latest);
  setAudio(AUDIO_TV);            // game audio during the update
  ledMode = LED_SETUP;           // slow blink while downloading
  snapHttp.end();

  WiFiClientSecure binClient;
  binClient.setInsecure();
  httpUpdate.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  httpUpdate.rebootOnUpdate(true);
  t_httpUpdate_return ret = httpUpdate.update(binClient, binUrl);
  // Only reached if the update did not happen (success reboots).
  Serial.printf("Update failed (%d): %s\n", httpUpdate.getLastError(),
                httpUpdate.getLastErrorString().c_str());
  remoteLog("update failed: " + httpUpdate.getLastErrorString());
  updateRetrySoon = true;
  ledMode = LED_OK;
}

// =========================== CAMERA ==================================
// Upside-down mounting: the owner turns on "Camera is upside down" in the app and the unit
// rotates the picture 180 degrees at the sensor (vertical flip + mirror), so the AI and the
// preview both see it upright. Remembered across restarts.
bool camFlip = false;
void setCamFlip(bool on) {
  sensor_t* sensor = esp_camera_sensor_get();
  if (sensor) { sensor->set_vflip(sensor, on ? 1 : 0); sensor->set_hmirror(sensor, on ? 1 : 0); }
}
bool initCamera() {
  camera_config_t config = {};
  config.ledc_channel = LEDC_CHANNEL_0;
  config.ledc_timer   = LEDC_TIMER_0;
  config.pin_d0 = Y2_GPIO_NUM;  config.pin_d1 = Y3_GPIO_NUM;
  config.pin_d2 = Y4_GPIO_NUM;  config.pin_d3 = Y5_GPIO_NUM;
  config.pin_d4 = Y6_GPIO_NUM;  config.pin_d5 = Y7_GPIO_NUM;
  config.pin_d6 = Y8_GPIO_NUM;  config.pin_d7 = Y9_GPIO_NUM;
  config.pin_xclk  = XCLK_GPIO_NUM;
  config.pin_pclk  = PCLK_GPIO_NUM;
  config.pin_vsync = VSYNC_GPIO_NUM;
  config.pin_href  = HREF_GPIO_NUM;
  config.pin_sccb_sda = SIOD_GPIO_NUM;
  config.pin_sccb_scl = SIOC_GPIO_NUM;
  config.pin_pwdn  = PWDN_GPIO_NUM;
  config.pin_reset = RESET_GPIO_NUM;
  config.xclk_freq_hz = 10000000;   // 10 MHz camera clock: less radio noise next to the Wi-Fi antenna
  config.pixel_format = PIXFORMAT_JPEG;
  config.frame_size   = FRAMESIZE_VGA;   // 640x480 is plenty for game-vs-commercial
  config.jpeg_quality = 18;          // smaller uploads (about a third less data), same 640x480 picture
  config.fb_count     = 2;
  config.fb_location  = CAMERA_FB_IN_PSRAM;
  config.grab_mode    = CAMERA_GRAB_LATEST; // always send the newest frame

  esp_err_t err = esp_camera_init(&config);
  if (err != ESP_OK) {
    Serial.printf("Camera init failed: 0x%x\n", err);
    return false;
  }

  camFlip = prefs.getBool("flip", false);
  setCamFlip(camFlip);
  return true;
}

// ========================= LIVE VIEW (LAN) ===========================
// Local video stream so the website's Live check page can open a smooth view
// without uploading anything. Runs on core 0 (the main loop and the AI uploads
// run on core 1) and shares the same camera. Only reachable from the home
// network, and only with the per-boot key the unit reports to the website.
String liveKey = "";
WiFiServer liveServer(81);
const unsigned long LIVE_FRAME_GAP_MS = 150;        // ~6 fps cap leaves headroom for uploads
const unsigned long LIVE_MAX_SESSION_MS = 20UL * 60UL * 1000UL;

static bool liveKeyOk(const String& reqLine) {
  int k = reqLine.indexOf("k=");
  if (k < 0 || liveKey.length() == 0) return false;
  return reqLine.substring(k + 2, k + 2 + liveKey.length()).equalsIgnoreCase(liveKey);
}

static void liveHandle(WiFiClient& c) {
  c.setTimeout(2);
  unsigned long t0 = millis();
  String line = "";
  while (c.connected() && millis() - t0 < 2000) {          // first request line only
    if (c.available()) {
      char ch = c.read();
      if (ch == '\n') break;
      if (line.length() < 160) line += ch;
    } else delay(2);
  }
  while (c.available()) c.read();                           // drop the rest of the headers
  if (!liveKeyOk(line)) {
    c.print("HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\nForbidden");
    return;
  }
  if (line.indexOf("GET /stream") == 0) {
    c.print("HTTP/1.1 200 OK\r\nContent-Type: multipart/x-mixed-replace; boundary=gdjframe\r\n"
            "Cache-Control: no-store\r\nConnection: close\r\n\r\n");
    unsigned long start = millis();
    while (c.connected() && WiFi.status() == WL_CONNECTED && millis() - start < LIVE_MAX_SESSION_MS) {
      unsigned long f0 = millis();
      camera_fb_t* fb = esp_camera_fb_get();
      if (!fb) { delay(50); continue; }
      c.printf("--gdjframe\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\n\r\n", (unsigned)fb->len);
      size_t sent = 0; unsigned long w0 = millis(); bool ok = true;
      while (sent < fb->len) {                              // chunked so a stalled phone can't hold the camera buffer
        size_t n = c.write(fb->buf + sent, min((size_t)1436, fb->len - sent));
        if (n == 0) { if (millis() - w0 > 1500) { ok = false; break; } delay(2); }
        else { sent += n; w0 = millis(); }
      }
      esp_camera_fb_return(fb);
      if (!ok) break;
      c.print("\r\n");
      unsigned long used = millis() - f0;
      if (used < LIVE_FRAME_GAP_MS) delay(LIVE_FRAME_GAP_MS - used);
    }
    return;
  }
  if (line.indexOf("GET /jpg") == 0) {
    camera_fb_t* fb = esp_camera_fb_get();
    if (!fb) { c.print("HTTP/1.1 503 Busy\r\nConnection: close\r\n\r\n"); return; }
    c.printf("HTTP/1.1 200 OK\r\nContent-Type: image/jpeg\r\nContent-Length: %u\r\nConnection: close\r\n\r\n", (unsigned)fb->len);
    c.write(fb->buf, fb->len);
    esp_camera_fb_return(fb);
    return;
  }
  // Simple page that shows the stream (open http://<unit address>:81/?k=<key>).
  String page = "<!doctype html><meta name=viewport content='width=device-width,initial-scale=1'>"
                "<body style='margin:0;background:#000;color:#fff;font-family:sans-serif'>"
                "<div style='padding:8px;font-size:14px'>Game DJ live view</div>"
                "<img style='width:100%;display:block' src='/stream?k=" + liveKey + "'></body>";
  c.printf("HTTP/1.1 200 OK\r\nContent-Type: text/html\r\nContent-Length: %u\r\nConnection: close\r\n\r\n", (unsigned)page.length());
  c.print(page);
}

static void liveTask(void*) {
  liveServer.begin();
  for (;;) {
    if (WiFi.status() == WL_CONNECTED) {
      WiFiClient c = liveServer.available();
      if (c) { liveHandle(c); c.stop(); }
    }
    delay(20);
  }
}


// ========================= ROKU TV (wireless mode test) =================
// Finds a Roku TV on the home Wi-Fi (SSDP) and mutes/unmutes it when the app asks
// ("tv_mute": true/false in the check reply). Relay units never get tv_mute, so nothing changes for them.
String rokuIp = "";
unsigned long rokuKeyOk = 0, rokuKeyFail = 0; int rokuLastStatus = 0;   // Roku key results, reported to the app
bool rokuMuted = false;          // our belief; Roku's mute is a toggle with no read-back
String rokuList = "";            // "ip|name;ip|name" for the app's "Which TV is this?" picker

// ---- TV event log (1.11.0): every TV action for every brand, reported to the app ----------
// Each event: "seq|brand|action|ok|status|ms|detail". Sent in X-Tv-Events on the next check and
// cleared once the server answers 200. Actions: discover, pair, pair_pin, key_saved, keygen, mute, unmute.
// Status: HTTP code from the TV, or -1 could not connect, -2 no answer / not approved in time,
// -3 TV answered but the command was not accepted, -4 no TV address chosen.
String tvEvents = ""; int tvEventCount = 0; uint16_t tvEventSeq = 0;
String tvLastDetail = "";        // brand-specific reason set by the last TV call
String tvClean(const String& s) {
  String o; for (unsigned i = 0; i < s.length() && o.length() < 70; i++) { char ch = s[i]; if (ch >= 32 && ch < 127 && ch != ';' && ch != '|') o += ch; }
  return o;
}
void tvEvent(const String& brand, const char* action, bool ok, int status, unsigned long ms, const String& detail) {
  tvEventSeq++;
  String e = String(tvEventSeq) + "|" + brand + "|" + action + "|" + (ok ? "1" : "0") + "|" + String(status) + "|" + String(ms) + "|" + tvClean(detail);
  if (tvEventCount >= 8) { int c = tvEvents.indexOf(';'); tvEvents = c >= 0 ? tvEvents.substring(c + 1) : String(""); tvEventCount--; }
  if (tvEvents.length()) tvEvents += ";";
  tvEvents += e; tvEventCount++;
}
String tvStatusText(int st) {
  if (st == 200) return "ok";
  if (st == -1) return "could not connect: TV off, wrong address, or network control is off on the TV";
  if (st == -2) return "no answer, or not approved on the TV in time";
  if (st == -3) return "TV answered but did not accept the command";
  if (st == -4) return "no TV address chosen yet";
  if (st == 401 || st == 403) return "TV refused: not approved, or a TV setting blocks it";
  return "HTTP " + String(st);
}
String rokuTag(const String& x, const char* tag) {
  String o = String("<") + tag + ">", c = String("</") + tag + ">";
  int i = x.indexOf(o); if (i < 0) return ""; i += o.length();
  int j = x.indexOf(c, i); if (j < 0) return "";
  return x.substring(i, j);
}
String rokuName(const String& ip) {
  WiFiClient c; HTTPClient h; h.setTimeout(1500);
  if (!h.begin(c, "http://" + ip + ":8060/query/device-info")) return "";
  int st = h.GET(); String body = st == 200 ? h.getString() : ""; h.end();
  String n = rokuTag(body, "user-device-name");
  if (n.length() == 0) n = rokuTag(body, "friendly-device-name");
  if (n.length() == 0) n = rokuTag(body, "model-name");
  String loc = rokuTag(body, "user-device-location");
  if (loc.length() && n.indexOf(loc) < 0) n += " (" + loc + ")";
  String out; for (unsigned i = 0; i < n.length() && out.length() < 40; i++) { char ch = n[i]; if (ch >= 32 && ch < 127 && ch != ';' && ch != '|') out += ch; }
  return out;
}
void findRoku() {
  WiFiUDP udp;
  if (!udp.begin(1901)) return;
  const char* req = "M-SEARCH * HTTP/1.1\r\nHost: 239.255.255.250:1900\r\nMan: \"ssdp:discover\"\r\nST: roku:ecp\r\nMX: 2\r\n\r\n";
  String ips[10]; int count = 0;
  for (int t = 0; t < 2; t++) {
    udp.beginPacket(IPAddress(239,255,255,250), 1900);
    udp.write((const uint8_t*)req, strlen(req));
    udp.endPacket();
    unsigned long start = millis();
    while (millis() - start < 2500) {
      int n = udp.parsePacket();
      if (n > 0) {
        char buf[512]; int len = udp.read(buf, sizeof(buf) - 1); buf[len > 0 ? len : 0] = 0;
        String r(buf); r.toLowerCase();
        int k = r.indexOf("location: http://");
        if (k >= 0) { int a2 = k + 17; int b2 = r.indexOf(':', a2);
          if (b2 > a2) { String ip = r.substring(a2, b2); bool dup = false;
            for (int i = 0; i < count; i++) if (ips[i] == ip) dup = true;
            if (!dup && count < 10) ips[count++] = ip; } }
      }
      delay(20);
    }
  }
  udp.stop();
  rokuList = "";
  for (int i = 0; i < count; i++) {
    String nm = rokuName(ips[i]);
    if (rokuList.length()) rokuList += ";";
    rokuList += ips[i] + "|" + (nm.length() ? nm : String("Roku TV"));
  }
  if (rokuIp.length() == 0 && count > 0) rokuIp = ips[0];   // until the owner picks one in the app
  { static int lastCount = -1; if (count != lastCount) { lastCount = count; tvEvent("roku", "discover", count > 0, count, 0, count ? "found " + String(count) + " Roku" : String("no Roku TV answered on this Wi-Fi")); } }
  remoteLog(count ? "roku tvs found: " + rokuList : String("no roku tv found on this wi-fi"));
}
bool rokuKey(const char* key) {
  if (rokuIp.length() == 0) return false;
  int st = 0;
  for (int attempt = 0; attempt < 2; attempt++) {
    WiFiClient c; HTTPClient h; h.setTimeout(2000);
    if (!h.begin(c, "http://" + rokuIp + ":8060/keypress/" + key)) return false;
    st = h.POST((uint8_t*)nullptr, 0); h.end();
    rokuLastStatus = st;
    if (st == 200) { rokuKeyOk++; tvLastDetail = "ok"; return true; }
    if (st == 403) break;   // TV refuses commands: a retry will not help
    delay(300);
  }
  rokuKeyFail++;
  tvLastDetail = st == 403 ? "Roku blocks it: Control by mobile apps is Limited or Disabled" : (st <= 0 ? "Roku not reachable at " + rokuIp + " (off, asleep, or wrong address)" : "Roku answered HTTP " + String(st));
  static unsigned long lastErrLog = 0;
  if (millis() - lastErrLog > 30000) {
    lastErrLog = millis();
    remoteLog(String("roku ") + key + " failed at " + rokuIp + ": HTTP " + st +
              (st == 403 ? " (TV blocks it: set Control by mobile apps to Default or Permissive)" : " (TV off, wrong address, or not reachable)"));
  }
  return false;
}
String jsonString(const String& json, const char* key);

// ========================= OTHER TV BRANDS (1.9.0) =======================
// The app sends "tv_brand" (roku | samsung | lg) and the TV address ("roku_ip", any brand).
// Samsung (2016+) and LG webOS need a one-time approval on the TV; the app asks for it with
// "tv_pair": true and the unit keeps the key the TV hands back. Roku behaviour is unchanged.
String tvBrand = "roku";
String tvKey = "";               // Samsung token or LG client-key, saved per TV address
String tvPairState = "none";     // none | waiting | paired | failed  (reported to the app)
String tvList = "";              // "brand|ip|name;..." for non-Roku TVs found on the Wi-Fi

static const char* B64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
String b64(const uint8_t* d, size_t n) {
  String o; for (size_t i = 0; i < n; i += 3) {
    uint32_t v = d[i] << 16 | (i + 1 < n ? d[i + 1] << 8 : 0) | (i + 2 < n ? d[i + 2] : 0);
    o += B64[(v >> 18) & 63]; o += B64[(v >> 12) & 63];
    o += i + 1 < n ? B64[(v >> 6) & 63] : '='; o += i + 2 < n ? B64[v & 63] : '='; }
  return o;
}

// Tiny WebSocket client: one connection, text frames only. Good enough for Samsung and LG remotes.
struct MiniWs {
  WiFiClient plain; WiFiClientSecure tls; Client* c = nullptr;
  bool open(const String& host, uint16_t port, bool secure, const String& path) {
    if (secure) { tls.setInsecure(); tls.setTimeout(5); c = &tls; } else { plain.setTimeout(5); c = &plain; }
    if (secure ? !tls.connect(host.c_str(), port) : !plain.connect(host.c_str(), port)) return false;
    uint8_t k[16]; for (int i = 0; i < 16; i++) k[i] = esp_random() & 0xFF;
    c->print(String("GET ") + path + " HTTP/1.1\r\nHost: " + host + ":" + port +
             "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + b64(k, 16) +
             "\r\nSec-WebSocket-Version: 13\r\n\r\n");
    String line = readLine(4000);
    if (line.indexOf(" 101") < 0) { close(); return false; }
    while (true) { String h = readLine(2000); if (h.length() == 0) break; }
    return true;
  }
  String readLine(unsigned long ms) {
    String l; unsigned long t = millis();
    while (millis() - t < ms) { while (c->available()) { char ch = c->read(); if (ch == '\n') { l.trim(); return l; } l += ch; } delay(5); }
    l.trim(); return l;
  }
  bool send(const String& txt) {
    size_t n = txt.length(); uint8_t h[8]; int hl = 0;
    h[hl++] = 0x81;
    if (n < 126) h[hl++] = 0x80 | n; else { h[hl++] = 0x80 | 126; h[hl++] = n >> 8; h[hl++] = n & 0xFF; }
    uint8_t m[4]; for (int i = 0; i < 4; i++) m[i] = esp_random() & 0xFF;
    c->write(h, hl); c->write(m, 4);
    uint8_t buf[64]; size_t o = 0;
    while (o < n) { size_t k = min((size_t)64, n - o); for (size_t i = 0; i < k; i++) buf[i] = txt[o + i] ^ m[(o + i) & 3]; c->write(buf, k); o += k; }
    return true;
  }
  // Waits for one text frame (skips pings); "" on timeout.
  String recv(unsigned long ms) {
    unsigned long t = millis();
    auto rb = [&](uint8_t& b) { while (!c->available()) { if (millis() - t > ms || !c->connected()) return false; delay(5); } b = c->read(); return true; };
    while (millis() - t < ms) {
      uint8_t b0, b1; if (!rb(b0) || !rb(b1)) return "";
      size_t n = b1 & 0x7F;
      if (n == 126) { uint8_t a, b; if (!rb(a) || !rb(b)) return ""; n = a << 8 | b; }
      else if (n == 127) return "";
      String p; p.reserve(n < 2048 ? n : 2048);
      for (size_t i = 0; i < n; i++) { uint8_t x; if (!rb(x)) return ""; if (p.length() < 2048) p += (char)x; }
      if ((b0 & 0x0F) == 1) return p;
    }
    return "";
  }
  void close() { if (c) c->stop(); }
};

String tvPrefKey() { int d = rokuIp.lastIndexOf('.'); return "tk" + tvBrand.substring(0, 2) + (d >= 0 ? rokuIp.substring(d + 1) : String("")); }

// Samsung: wss://ip:8002 (2018+), falls back to ws://ip:8001 (2016-2017, no token).
bool samsungSend(const char* key, bool pairing) {
  if (rokuIp.length() == 0) return false;
  if (tvKey.length() == 0) { tvKey = prefs.getString(tvPrefKey().c_str(), ""); if (tvKey.length() && tvPairState == "none") tvPairState = "paired"; }
  String name = b64((const uint8_t*)"Game DJ", 7);
  MiniWs ws; bool secure = true;
  String path = "/api/v2/channels/samsung.remote.control?name=" + name + (tvKey.length() ? "&token=" + tvKey : String(""));
  if (!ws.open(rokuIp, 8002, true, path)) { secure = false; if (!ws.open(rokuIp, 8001, false, "/api/v2/channels/samsung.remote.control?name=" + name)) { rokuLastStatus = -1; tvLastDetail = "no Samsung remote service on 8002/8001 (TV off, or IP Remote / Power On with Mobile off)"; return false; } }
  String ev = ws.recv(pairing ? 30000 : 6000);   // first time: the TV shows Allow / Deny
  if (ev.indexOf("ms.channel.connect") < 0) { ws.close(); rokuLastStatus = ev.indexOf("unauthorized") >= 0 ? 403 : -2;
    tvLastDetail = ev.length() ? "Samsung: " + ev.substring(0, 60) : String("Samsung: no reply (Allow prompt not answered, or Game DJ is on the TV's Deny list)"); return false; }
  String tok = jsonString(ev, "token");
  if (tok.length() && tok != tvKey) { tvKey = tok; prefs.putString(tvPrefKey().c_str(), tvKey); }
  bool ok = true;
  if (key) ok = ws.send(String("{\"method\":\"ms.remote.control\",\"params\":{\"Cmd\":\"Click\",\"DataOfCmd\":\"") + key +
                        "\",\"Option\":\"false\",\"TypeOfRemote\":\"SendRemoteKey\"}}");
  delay(150); ws.close();
  rokuLastStatus = ok ? 200 : -3;
  return ok;
}

// LG webOS: ws://ip:3000, newer sets need wss://ip:3001. First connect shows an Accept prompt.
bool lgSend(int mute /* -1 = pair only, 0/1 = setMute */, bool pairing) {
  if (rokuIp.length() == 0) return false;
  if (tvKey.length() == 0) { tvKey = prefs.getString(tvPrefKey().c_str(), ""); if (tvKey.length() && tvPairState == "none") tvPairState = "paired"; }
  MiniWs ws;
  if (!ws.open(rokuIp, 3001, true, "/") && !ws.open(rokuIp, 3000, false, "/")) { rokuLastStatus = -1; tvLastDetail = "no LG webOS service on 3001/3000 (TV off, or LG Connect Apps off)"; return false; }
  String reg = String("{\"type\":\"register\",\"id\":\"reg0\",\"payload\":{\"forcePairing\":false,\"pairingType\":\"PROMPT\",") +
    (tvKey.length() ? "\"client-key\":\"" + tvKey + "\"," : String("")) +
    "\"manifest\":{\"manifestVersion\":1,\"appVersion\":\"1.0\",\"permissions\":[\"CONTROL_AUDIO\",\"READ_INSTALLED_APPS\"]}}}";
  ws.send(reg);
  unsigned long t = millis(); bool registered = false;
  while (millis() - t < (pairing ? 30000UL : 6000UL)) {
    String m = ws.recv(pairing ? 30000 : 6000);
    if (m.length() == 0) break;
    if (m.indexOf("\"registered\"") >= 0) { registered = true; String k = jsonString(m, "client-key");
      if (k.length() && k != tvKey) { tvKey = k; prefs.putString(tvPrefKey().c_str(), tvKey); } break; }
    if (m.indexOf("\"error\"") >= 0) { rokuLastStatus = 403; tvLastDetail = "LG: " + m.substring(0, 60); ws.close(); return false; }
  }
  if (!registered) { ws.close(); rokuLastStatus = -2; tvLastDetail = "LG: not registered (Accept prompt not answered)"; return false; }
  bool ok = true;
  if (mute >= 0) {
    ws.send(String("{\"type\":\"request\",\"id\":\"m1\",\"uri\":\"ssap://audio/setMute\",\"payload\":{\"mute\":") + (mute ? "true" : "false") + "}}");
    String r = ws.recv(3000);
    ok = r.indexOf("\"returnValue\":true") >= 0 || r.indexOf("\"response\"") >= 0;
    if (!ok) tvLastDetail = "LG: " + (r.length() ? r.substring(0, 60) : String("no reply to setMute"));
  }
  ws.close();
  rokuLastStatus = ok ? 200 : -3;
  return ok;
}


// Vizio SmartCast (2016+): HTTPS REST on 7345 (older sets 9000). One-time pairing: the TV shows a
// 4-digit PIN, the owner types it in the app ("tv_pin"), the unit keeps the AUTH token. Explicit mute on/off.
long vizioReqToken = -1; int vizioPort = 7345;
int vizioPut(const String& path, const String& body, String& out, bool auth) {
  int ports[2] = { vizioPort, vizioPort == 7345 ? 9000 : 7345 };
  int st = -1;
  for (int i = 0; i < 2; i++) {
    WiFiClientSecure c; c.setInsecure(); c.setTimeout(5);
    HTTPClient h; h.setTimeout(5000);
    if (!h.begin(c, "https://" + rokuIp + ":" + String(ports[i]) + path)) continue;
    h.addHeader("Content-Type", "application/json");
    if (auth && tvKey.length()) h.addHeader("AUTH", tvKey);
    st = h.PUT(body);
    out = st > 0 ? h.getString() : "";
    h.end();
    if (st > 0) { vizioPort = ports[i]; break; }
  }
  return st;
}
String vizioId() { return "gamedj-" + deviceId; }
bool vizioStartPair() {
  String out; int st = vizioPut("/pairing/start", "{\"DEVICE_ID\":\"" + vizioId() + "\",\"DEVICE_NAME\":\"Game DJ\"}", out, false);
  vizioReqToken = jsonNumber(out, "PAIRING_REQ_TOKEN");
  rokuLastStatus = st;
  tvLastDetail = st <= 0 ? String("no Vizio SmartCast service on 7345/9000") : "Vizio RESULT " + jsonString(out, "RESULT");
  return st == 200 && vizioReqToken >= 0;
}
bool vizioFinishPair(const String& pin) {
  if (vizioReqToken < 0) return false;
  String out; int st = vizioPut("/pairing/pair", "{\"DEVICE_ID\":\"" + vizioId() + "\",\"CHALLENGE_TYPE\":1,\"RESPONSE_VALUE\":\"" + pin + "\",\"PAIRING_REQ_TOKEN\":" + String(vizioReqToken) + "}", out, false);
  String tok = jsonString(out, "AUTH_TOKEN");
  rokuLastStatus = st;
  tvLastDetail = "Vizio RESULT " + jsonString(out, "RESULT") + (tok.length() ? "" : " (wrong or expired PIN?)");
  if (st == 200 && tok.length()) { tvKey = tok; prefs.putString(tvPrefKey().c_str(), tvKey); return true; }
  return false;
}
bool vizioMute(bool on) {
  if (tvKey.length() == 0) { tvKey = prefs.getString(tvPrefKey().c_str(), ""); if (tvKey.length() == 0) { rokuLastStatus = 403; tvLastDetail = "Vizio not paired yet"; return false; } }
  String out; int st = vizioPut("/key_command/", String("{\"KEYLIST\":[{\"CODESET\":5,\"CODE\":") + (on ? "3" : "2") + ",\"ACTION\":\"KEYPRESS\"}]}", out, true);
  bool ok = st == 200 && out.indexOf("SUCCESS") >= 0;
  rokuLastStatus = ok ? 200 : (out.indexOf("BLOCKED") >= 0 || out.indexOf("UNAUTHORIZED") >= 0 ? 403 : st);
  tvLastDetail = st <= 0 ? String("no Vizio SmartCast service on 7345/9000") : "Vizio RESULT " + jsonString(out, "RESULT");
  return ok;
}

// Sony Bravia: IP control over HTTP with a pre-shared key the owner sets on the TV and types in the app
// ("tv_psk"). Explicit mute on/off.
bool sonyMute(bool on) {
  if (tvKey.length() == 0) { tvKey = prefs.getString(tvPrefKey().c_str(), ""); if (tvKey.length() == 0) { rokuLastStatus = 403; tvLastDetail = "Sony pre-shared key not entered yet"; return false; } }
  WiFiClient c; HTTPClient h; h.setTimeout(3000);
  if (!h.begin(c, "http://" + rokuIp + "/sony/audio")) { rokuLastStatus = -1; tvLastDetail = "bad Sony address"; return false; }
  h.addHeader("Content-Type", "application/json");
  h.addHeader("X-Auth-PSK", tvKey);
  int st = h.POST(String("{\"method\":\"setAudioMute\",\"id\":601,\"params\":[{\"status\":") + (on ? "true" : "false") + "}],\"version\":\"1.0\"}");
  String out = st > 0 ? h.getString() : ""; h.end();
  bool ok = st == 200 && out.indexOf("\"result\"") >= 0;
  rokuLastStatus = ok ? 200 : (st == 403 || out.indexOf("403") >= 0 ? 403 : st);
  tvLastDetail = st <= 0 ? String("no Sony IP control on port 80 (Remote device settings > Control remotely off?)") : "Sony HTTP " + String(st) + " " + out.substring(0, 50);
  return ok;
}

// Fire TV (Fire TV Edition TVs and Fire TV sticks/cubes): network ADB on port 5555. The owner turns on
// ADB debugging on the Fire TV once; on "Pair with TV" the unit makes its own RSA key (kept in flash)
// and the Fire TV asks "Allow USB debugging?" (tick Always allow). Mute = KEYCODE_VOLUME_MUTE (164), a toggle.
// Whether a given Fire TV actually mutes its speakers on that key is what the event log will tell us.
const uint32_t A_CNXN = 0x4e584e43, A_AUTH = 0x48545541, A_OPEN = 0x4e45504f, A_OKAY = 0x59414b4f, A_CLSE = 0x45534c43, A_WRTE = 0x45545257;
mbedtls_pk_context adbPk; bool adbKeyReady = false;
static int espRng(void*, unsigned char* out, size_t n) { esp_fill_random(out, n); return 0; }

bool adbLoadKey(bool create) {
  if (adbKeyReady) return true;
  mbedtls_pk_init(&adbPk);
  size_t len = prefs.getBytesLength("adbk");
  if (len > 0 && len < 2000) {
    uint8_t* buf = (uint8_t*)malloc(len); prefs.getBytes("adbk", buf, len);
    int r = mbedtls_pk_parse_key(&adbPk, buf, len, nullptr, 0); free(buf);
    if (r == 0) { adbKeyReady = true; return true; }
    mbedtls_pk_free(&adbPk); mbedtls_pk_init(&adbPk);
  }
  if (!create) return false;
  unsigned long t0 = millis();
  if (mbedtls_pk_setup(&adbPk, mbedtls_pk_info_from_type(MBEDTLS_PK_RSA)) != 0 ||
      mbedtls_rsa_gen_key(mbedtls_pk_rsa(adbPk), espRng, nullptr, 2048, 65537) != 0) {
    tvEvent("firetv", "keygen", false, -3, millis() - t0, "could not make the unit's key"); return false; }
  const size_t CAP = 1800; uint8_t* der = (uint8_t*)malloc(CAP);
  int l = mbedtls_pk_write_key_der(&adbPk, der, CAP);
  if (l > 0) prefs.putBytes("adbk", der + CAP - l, l);
  free(der);
  tvEvent("firetv", "keygen", l > 0, l > 0 ? 200 : -3, millis() - t0, "unit key made");
  adbKeyReady = l > 0; return adbKeyReady;
}

// Android's RSAPublicKey format, base64, plus a name. This is what the Fire TV shows a fingerprint of.
String adbPubKey() {
  mbedtls_rsa_context* rsa = mbedtls_pk_rsa(adbPk);
  mbedtls_mpi N, E, R; mbedtls_mpi_init(&N); mbedtls_mpi_init(&E); mbedtls_mpi_init(&R);
  mbedtls_rsa_export(rsa, &N, nullptr, nullptr, nullptr, &E);
  uint8_t* k = (uint8_t*)calloc(524, 1);
  uint32_t words = 64; memcpy(k, &words, 4);
  mbedtls_mpi_write_binary_le(&N, k + 8, 256);
  uint32_t n0; memcpy(&n0, k + 8, 4);
  uint32_t inv = n0; for (int i = 0; i < 5; i++) inv *= 2 - n0 * inv;   // n0^-1 mod 2^32
  uint32_t n0inv = (uint32_t)(0 - inv); memcpy(k + 4, &n0inv, 4);
  mbedtls_mpi_lset(&R, 1); mbedtls_mpi_shift_l(&R, 4096); mbedtls_mpi_mod_mpi(&R, &R, &N);
  mbedtls_mpi_write_binary_le(&R, k + 264, 256);
  uint32_t e = 65537; memcpy(k + 520, &e, 4);
  String out = b64(k, 524) + " gamedj@" + deviceId.substring(8);
  free(k); mbedtls_mpi_free(&N); mbedtls_mpi_free(&E); mbedtls_mpi_free(&R);
  return out;
}

bool adbReadFull(WiFiClient& c, uint8_t* b, size_t n, unsigned long ms) {
  unsigned long t = millis(); size_t got = 0;
  while (got < n) { int a = c.available(); if (a > 0) { got += c.read(b + got, min((size_t)a, n - got)); continue; }
    if (!c.connected() || millis() - t > ms) return false; delay(5); }
  return true;
}
void adbSend(WiFiClient& c, uint32_t cmd, uint32_t a0, uint32_t a1, const uint8_t* d, uint32_t n) {
  uint32_t sum = 0; for (uint32_t i = 0; i < n; i++) sum += d[i];
  uint32_t h[6] = { cmd, a0, a1, n, sum, cmd ^ 0xFFFFFFFF };
  c.write((const uint8_t*)h, 24); if (n) c.write(d, n);
}
bool adbRead(WiFiClient& c, uint32_t& cmd, uint32_t& a0, uint32_t& a1, uint8_t* buf, uint32_t cap, uint32_t& n, unsigned long ms) {
  uint32_t h[6]; if (!adbReadFull(c, (uint8_t*)h, 24, ms)) return false;
  cmd = h[0]; a0 = h[1]; a1 = h[2]; uint32_t len = h[3]; n = 0;
  if (len > 65536) return false;
  while (len > 0) { uint8_t tmp[64]; uint32_t k = len > 64 ? 64 : len; if (!adbReadFull(c, tmp, k, ms)) return false;
    for (uint32_t i = 0; i < k; i++) if (n < cap) buf[n++] = tmp[i]; len -= k; }
  return true;
}
// 200 connected, 403 key not approved on the TV, -1 no connection, -2 no answer, -3 protocol error.
int adbConnect(WiFiClient& c, bool pairing) {
  if (!adbLoadKey(pairing)) { tvLastDetail = "Fire TV not paired yet (no unit key)"; return 403; }
  c.setTimeout(3);
  if (!c.connect(rokuIp.c_str(), 5555, 3000)) { tvLastDetail = "nothing on port 5555: ADB debugging is off, or Fire TV off/asleep"; return -1; }
  adbSend(c, A_CNXN, 0x01000000, 4096, (const uint8_t*)"host::\0", 7);
  uint8_t buf[256]; uint32_t cmd, a0, a1, n; bool sentSig = false, sentPub = false;
  while (true) {
    if (!adbRead(c, cmd, a0, a1, buf, sizeof(buf), n, sentPub ? 30000 : 5000)) {
      tvLastDetail = sentPub ? "Fire TV did not approve: Allow USB debugging prompt not answered" : "Fire TV did not answer the ADB handshake";
      return sentPub ? 403 : -2; }
    if (cmd == A_CNXN) { tvLastDetail = "ok"; return 200; }
    if (cmd != A_AUTH || a0 != 1) { tvLastDetail = "unexpected ADB reply"; return -3; }
    if (!sentSig) {
      uint8_t sig[256];
      if (n != 20 || mbedtls_rsa_pkcs1_sign(mbedtls_pk_rsa(adbPk), espRng, nullptr, MBEDTLS_RSA_PRIVATE, MBEDTLS_MD_SHA1, 20, buf, sig) != 0) { tvLastDetail = "could not sign ADB token"; return -3; }
      adbSend(c, A_AUTH, 2, 0, sig, 256); sentSig = true; continue;
    }
    if (!sentPub && pairing) {
      String pk = adbPubKey(); adbSend(c, A_AUTH, 3, 0, (const uint8_t*)pk.c_str(), pk.length() + 1); sentPub = true; continue;
    }
    tvLastDetail = pairing ? "Fire TV refused the unit's key" : "Fire TV no longer trusts the unit: tap Pair with TV again";
    return 403;
  }
}
int adbShell(const char* command) {
  WiFiClient c; int st = adbConnect(c, false);
  if (st != 200) { c.stop(); return st; }
  String svc = String("shell:") + command;
  adbSend(c, A_OPEN, 1, 0, (const uint8_t*)svc.c_str(), svc.length() + 1);
  uint8_t buf[128]; uint32_t cmd, a0, a1, n; bool opened = false; unsigned long t = millis();
  while (millis() - t < 4000) {
    if (!adbRead(c, cmd, a0, a1, buf, sizeof(buf), n, 3000)) break;
    if (cmd == A_OKAY) opened = true;
    else if (cmd == A_WRTE) adbSend(c, A_OKAY, 1, a0, nullptr, 0);
    else if (cmd == A_CLSE) { adbSend(c, A_CLSE, 1, a0, nullptr, 0); break; }
  }
  c.stop();
  tvLastDetail = opened ? "Fire TV accepted the mute key" : "Fire TV did not open a shell";
  return opened ? 200 : -3;
}
bool fireMute() {
  int st = adbShell("input keyevent 164");
  rokuLastStatus = st;
  if (st == 403) tvPairState = "failed";   // lets the owner tap Pair with TV again
  return st == 200;
}
bool firePair() {
  WiFiClient c; int st = adbConnect(c, true); c.stop();
  rokuLastStatus = st;
  if (st == 200) { tvKey = "1"; prefs.putString(tvPrefKey().c_str(), tvKey); }
  return st == 200;
}

// One place that mutes or unmutes whatever TV brand the owner picked. Returns true when the TV said OK.
bool tvSetMute(bool want) {
  bool ok; unsigned long t0 = millis(); tvLastDetail = "";
  if (rokuIp.length() == 0) { rokuLastStatus = -4; tvEvent(tvBrand, want ? "mute" : "unmute", false, -4, 0, tvStatusText(-4)); return false; }
  if (tvBrand == "samsung") ok = samsungSend("KEY_MUTE", false);          // toggle, like Roku
  else if (tvBrand == "lg") ok = lgSend(want ? 1 : 0, false);           // explicit on/off
  else if (tvBrand == "vizio") ok = vizioMute(want);                     // explicit on/off
  else if (tvBrand == "sony") ok = sonyMute(want);                       // explicit on/off
  else if (tvBrand == "firetv") ok = fireMute();                         // toggle
  else {                                                                 // Roku counts its own results
    ok = rokuKey("VolumeMute");
    tvEvent("roku", want ? "mute" : "unmute", ok, rokuLastStatus, millis() - t0, tvLastDetail.length() ? tvLastDetail : tvStatusText(rokuLastStatus));
    return ok;
  }
  tvEvent(tvBrand, want ? "mute" : "unmute", ok, rokuLastStatus, millis() - t0, tvLastDetail.length() ? tvLastDetail : tvStatusText(rokuLastStatus));
  if (ok) rokuKeyOk++; else {
    rokuKeyFail++;
    static unsigned long lastErr = 0;
    if (millis() - lastErr > 30000) { lastErr = millis();
      remoteLog(tvBrand + " mute failed at " + rokuIp + ": status " + String(rokuLastStatus) +
                (rokuLastStatus == 403 ? " (TV refused: approve Game DJ on the TV, or re-pair in the app)" : " (TV off, wrong address, or not paired)")); }
  }
  return ok;
}

void tvPair() {
  unsigned long t0 = millis(); tvLastDetail = "";
  if (tvBrand == "vizio") {   // step 1: TV shows a PIN; step 2 happens when the app sends tv_pin
    tvPairState = vizioStartPair() ? "pin_needed" : "failed";
    tvEvent("vizio", "pair", tvPairState == "pin_needed", rokuLastStatus, millis() - t0, tvPairState == "pin_needed" ? String("PIN shown on TV") : tvLastDetail);
    remoteLog("vizio pairing at " + rokuIp + ": " + (tvPairState == "pin_needed" ? String("enter the PIN shown on the TV in the app") : "could not start (status " + String(rokuLastStatus) + ")"));
    return;
  }
  if (tvBrand != "samsung" && tvBrand != "lg" && tvBrand != "firetv") return;
  tvPairState = "waiting";
  remoteLog("pairing with " + tvBrand + " tv at " + rokuIp + ": accept Game DJ on the TV screen");
  bool ok = tvBrand == "samsung" ? samsungSend(nullptr, true) : tvBrand == "lg" ? lgSend(-1, true) : firePair();
  tvPairState = ok && tvKey.length() ? "paired" : (ok && tvBrand == "samsung" ? "paired" : "failed");
  tvEvent(tvBrand, "pair", tvPairState == "paired", rokuLastStatus, millis() - t0, tvLastDetail.length() ? tvLastDetail : tvStatusText(rokuLastStatus));
  remoteLog("tv pairing " + tvPairState + (tvLastDetail.length() ? ": " + tvLastDetail : String("")));
}

// Finds Samsung and LG TVs (SSDP) so the app can pre-fill the brand for the owner to confirm.
void findOtherTvs() {
  WiFiUDP udp; if (!udp.begin(1902)) return;
  const char* sts[4] = { "urn:samsung.com:device:RemoteControlReceiver:1", "urn:lge-com:service:webos-second-screen:1",
                          "urn:schemas-kinoma-com:device:shell:1", "urn:schemas-sony-com:service:ScalarWebAPI:1" };
  const char* brands[4] = { "samsung", "lg", "vizio", "sony" };
  const char* labels[4] = { "Samsung TV", "LG TV", "Vizio TV", "Sony TV" };
  String found = ""; int count = 0;
  for (int b = 0; b < 4; b++) {
    String req = String("M-SEARCH * HTTP/1.1\r\nHost: 239.255.255.250:1900\r\nMan: \"ssdp:discover\"\r\nST: ") + sts[b] + "\r\nMX: 2\r\n\r\n";
    udp.beginPacket(IPAddress(239,255,255,250), 1900); udp.write((const uint8_t*)req.c_str(), req.length()); udp.endPacket();
    unsigned long start = millis();
    while (millis() - start < 1500) {
      int n = udp.parsePacket();
      if (n > 0) {
        char buf[512]; int len = udp.read(buf, sizeof(buf) - 1); buf[len > 0 ? len : 0] = 0;
        String ip = udp.remoteIP().toString();
        String tag = String(brands[b]) + "|" + ip;
        if (found.indexOf(tag) < 0 && count < 8) { if (found.length()) found += ";"; found += tag + "|" + labels[b]; count++; }
      }
      delay(20);
    }
  }
  udp.stop();
  // Fire TV: answers mDNS "_amzn-wplay._tcp" (sticks and Fire TV Edition TVs).
  { static bool mdnsUp = false;
    if (!mdnsUp) { mdnsUp = mdns_init() == ESP_OK; if (mdnsUp) mdns_hostname_set(("gamedj-" + deviceId.substring(8)).c_str()); }
    mdns_result_t* res = nullptr;
    if (mdnsUp && mdns_query_ptr("_amzn-wplay", "_tcp", 2500, 8, &res) == ESP_OK) {
      for (mdns_result_t* r = res; r && count < 8; r = r->next)
        for (mdns_ip_addr_t* a = r->addr; a; a = a->next) {
          if (a->addr.type != ESP_IPADDR_TYPE_V4) continue;
          String ip = IPAddress(a->addr.u_addr.ip4.addr).toString(); String tag = "firetv|" + ip;
          if (found.indexOf(tag) < 0) { if (found.length()) found += ";"; found += tag + "|Fire TV"; count++; }
          break; }
      mdns_query_results_free(res); } }
  tvList = found;
  { static String lastFound = "~"; if (found != lastFound) { lastFound = found;
      tvEvent("other", "discover", count > 0, count, 0, count ? "found: " + found.substring(0, 60) : String("no Samsung, LG, Vizio, Sony or Fire TV answered")); } }
  if (count) remoteLog("other tvs found: " + tvList);
}

void applyTvBrand(const String& resp) {
  String b = jsonString(resp, "tv_brand");
  if (b.length() && b != tvBrand && (b == "roku" || b == "samsung" || b == "lg" || b == "vizio" || b == "sony" || b == "firetv")) {
    tvBrand = b; prefs.putString("tvbrand", tvBrand);
    tvKey = prefs.getString(tvPrefKey().c_str(), "");
    tvPairState = tvKey.length() ? "paired" : "none";
    remoteLog("tv brand set from app: " + tvBrand);
  }
  int k = resp.indexOf("\"tv_pair\"");
  if (k >= 0) { int t = resp.indexOf("true", k); if (t >= 0 && t < k + 14 && tvPairState != "paired" && tvPairState != "pin_needed" && audioSource == AUDIO_TV) tvPair(); }
  String pin = jsonString(resp, "tv_pin");      // Vizio: PIN the owner read off the TV
  if (tvBrand == "vizio" && tvPairState == "pin_needed" && pin.length() >= 4 && pin.length() <= 6) {
    unsigned long t0 = millis();
    tvPairState = vizioFinishPair(pin) ? "paired" : "failed";
    tvEvent("vizio", "pair_pin", tvPairState == "paired", rokuLastStatus, millis() - t0, tvLastDetail);
    remoteLog("vizio pairing " + tvPairState);
  }
  String psk = jsonString(resp, "tv_psk");      // Sony: pre-shared key the owner set on the TV
  if (tvBrand == "sony" && psk.length() >= 1 && psk.length() <= 32 && psk != tvKey) {
    tvKey = psk; prefs.putString(tvPrefKey().c_str(), tvKey);
    tvPairState = "paired";
    tvEvent("sony", "key_saved", true, 200, 0, "pre-shared key saved; next mute tests it");
    remoteLog("sony key saved for " + rokuIp);
  }
}


// ---- Wi-Fi changes from the app (1.9.1) --------------------------------
// The check reply can carry "wifi_action" (scan | join | setup) with "wifi_action_id" and, for join,
// "wifi_ssid". The unit does each id once and reports it in X-Wifi-Action-Done so the app can clear it.
String wifiScanList = "";      // "ssid|rssi|saved;..." strongest first
String wifiActionDone = "";
String savedNetworkList() {
  String o; for (int i = 0; i < MAX_NETS; i++) { String ss = netSsid(i); if (ss.length()) { if (o.length()) o += ";"; o += ss; } }
  return o;
}
bool isSavedNetwork(const String& ssid) { for (int i = 0; i < MAX_NETS; i++) if (netSsid(i) == ssid) return true; return false; }
void wifiScanNow() {
  int n = WiFi.scanNetworks(false, false, false, 300);
  String out = ""; String seen = ";"; int count = 0;
  for (int pass = 0; pass < n && count < 10; pass++) {     // simple pick-the-strongest loop
    int bi = -1, br = -127;
    for (int i = 0; i < n; i++) { String nm = WiFi.SSID(i); if (nm.length() == 0 || seen.indexOf(";" + nm + ";") >= 0) continue; if (WiFi.RSSI(i) > br) { br = WiFi.RSSI(i); bi = i; } }
    if (bi < 0) break;
    String nm = WiFi.SSID(bi); nm.replace("|", " "); nm.replace(";", " ");
    seen += WiFi.SSID(bi) + ";";
    if (out.length()) out += ";";
    out += nm + "|" + String(br) + "|" + (isSavedNetwork(WiFi.SSID(bi)) ? "1" : "0");
    count++;
  }
  WiFi.scanDelete();
  wifiScanList = out;
  remoteLog("wifi scan for app: " + wifiScanList.substring(0, 200));
}
void wifiJoinSaved(const String& ssid) {
  String pass = ""; bool found = false;
  for (int i = 0; i < MAX_NETS; i++) if (netSsid(i) == ssid) { pass = netPass(i); found = true; }
  if (!found) { remoteLog("wifi join from app: " + ssid + " is not remembered, use Add a network"); return; }
  String before = WiFi.SSID();
  setAudio(AUDIO_TV);
  snapHttp.end(); tlsClient.stop();
  WiFi.disconnect(); delay(200);
  WiFi.begin(ssid.c_str(), pass.c_str());
  unsigned long t = millis(); while (WiFi.status() != WL_CONNECTED && millis() - t < 15000) delay(250);
  if (WiFi.status() == WL_CONNECTED) { saveNetwork(ssid, pass); remoteLog("wifi switched from app: " + before + " -> " + ssid + " " + String(WiFi.RSSI()) + " dBm"); }
  else { remoteLog("wifi join from app failed: " + ssid + ", going back"); if (!joinKnownNetworks(15000)) { WiFi.begin(); t = millis(); while (WiFi.status() != WL_CONNECTED && millis() - t < 15000) delay(250); } }
}
void wifiOpenSetup() {
  remoteLog("opening setup network " + apName + " for 3 minutes (asked from the app)");
  setAudio(AUDIO_TV);
  if (rokuMuted) { if (tvSetMute(false)) rokuMuted = false; }
  snapHttp.end(); tlsClient.stop();
  WiFi.mode(WIFI_AP_STA); lowerTxPower(); delay(200);
  wm.setConfigPortalTimeout(180);
  ledMode = LED_SETUP;
  bool ok = wm.startConfigPortal(apName.c_str());
  if (ok && WiFi.status() == WL_CONNECTED) { saveNetwork(WiFi.SSID(), WiFi.psk()); }
  else if (!joinKnownNetworks(20000)) { WiFi.begin(); unsigned long t = millis(); while (WiFi.status() != WL_CONNECTED && millis() - t < 20000) delay(250); }
  WiFi.mode(WIFI_STA);
  ledMode = LED_OK;
  remoteLog("setup network closed, on " + WiFi.SSID() + " " + String(WiFi.RSSI()) + " dBm");
}
void applyWifiAction(const String& resp) {
  String act = jsonString(resp, "wifi_action");
  String id = jsonString(resp, "wifi_action_id");
  if (act.length() == 0 || id.length() == 0 || id == wifiActionDone) return;
  wifiActionDone = id;
  if (act == "scan") wifiScanNow();
  else if (act == "join") wifiJoinSaved(jsonString(resp, "wifi_ssid"));
  else if (act == "setup") wifiOpenSetup();
}

void applyCameraFlip(const String& resp) {
  int k = resp.indexOf("\"camera_flip\"");
  if (k < 0) return;   // older app replies carry no setting: leave as is
  int t = resp.indexOf("true", k);
  bool want = t >= 0 && t < k + 18;
  if (want == camFlip) return;
  camFlip = want;
  prefs.putBool("flip", camFlip);
  setCamFlip(camFlip);
  remoteLog(String("camera picture rotated 180: ") + (camFlip ? "on" : "off"));
}
void applyTvMute(const String& resp) {
  String manual = jsonString(resp, "roku_ip");   // owner typed the TV's address in the app
  if (manual.length() >= 7 && manual.length() <= 15 && manual != rokuIp) { rokuIp = manual; tvKey = prefs.getString(tvPrefKey().c_str(), ""); remoteLog("tv address set from app: " + rokuIp); }
  int k = resp.indexOf("\"tv_mute\"");
  if (k < 0) return;
  bool want = resp.indexOf("true", k) >= 0 && resp.indexOf("true", k) < k + 16;
  if (want != rokuMuted) { if (tvSetMute(want)) rokuMuted = want; }   // belief only changes when the TV said OK; otherwise retry on the next check
}

// ========================= SNAPSHOTS =================================
unsigned long uploadsOk = 0, uploadsFailed = 0, uploadsRetried = 0;   // since boot, reported to the app
unsigned long lastGoodCheckMs = 0;
const unsigned long MAX_MS_WITHOUT_ANSWER = 12000;   // never sit on music more than ~12 s without a good answer
void handleFailure() {
  consecutiveFailures++;
  bool tooLong = audioSource == AUDIO_MUSIC && millis() - lastGoodCheckMs > MAX_MS_WITHOUT_ANSWER;
  if (consecutiveFailures >= MAX_FAILURES_BEFORE_TV || tooLong) {
    ledMode = LED_ERROR;
    setAudio(AUDIO_TV);  // safe default: never leave the game muted
    if (rokuMuted) { if (tvSetMute(false)) rokuMuted = false; }   // wireless mode: unmute the TV too
  }
}

// Scene-change burst: compare JPEG sizes of consecutive frames; a big jump
// means the picture changed a lot, so ask the server sooner than the 3 s cadence.
size_t lastFrameLen = 0;
const unsigned long BURST_MIN_GAP_MS = 1200, BURST_PEEK_MS = 400;
const int BURST_MAX_IN_ROW = 3; const int BURST_JUMP_PCT = 28;
int burstsInRow = 0; unsigned long lastPeek = 0;

bool sceneChanged() {
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) return false;
  size_t n = fb->len; esp_camera_fb_return(fb);
  if (lastFrameLen == 0) return false;
  size_t d = n > lastFrameLen ? n - lastFrameLen : lastFrameLen - n;
  return d * 100 >= lastFrameLen * (size_t)BURST_JUMP_PCT;
}

void sendSnapshot() {
  camera_fb_t* fb = esp_camera_fb_get();
  if (!fb) {
    Serial.println("Camera capture failed");
    handleFailure();
    return;
  }

  int status = -1;
  for (int attempt = 1; attempt <= 2; attempt++) {   // one quick retry on a dropped upload
  if (!snapHttp.begin(tlsClient, SNAPSHOT_URL)) { status = -1; tlsClient.stop(); delay(250); continue; }
  snapHttp.addHeader("Content-Type", "image/jpeg");
  snapHttp.addHeader("X-Device-Id", deviceId);
  snapHttp.addHeader("X-Device-Token", deviceToken);
  snapHttp.addHeader("X-Current-Audio", audioSource == AUDIO_MUSIC ? "music" : "tv");
  snapHttp.addHeader("X-Firmware", FIRMWARE_VERSION);
  snapHttp.addHeader("X-Board", BOARD_NAME);
  snapHttp.addHeader("X-Local-Ip", WiFi.localIP().toString());
  snapHttp.addHeader("X-Live-Key", liveKey);
  snapHttp.addHeader("X-Wifi-Rssi", String(WiFi.RSSI()));
  { String ss = WiFi.SSID(); ss.replace("\r",""); ss.replace("\n",""); snapHttp.addHeader("X-Wifi-Ssid", ss.substring(0, 32));
    String bs = WiFi.BSSIDstr(); snapHttp.addHeader("X-Wifi-Bssid", bs.substring(bs.length() - 8)); }
  snapHttp.addHeader("X-Reset-Reason", resetReasonText);
  snapHttp.addHeader("X-Wifi-Drops", String(wifiDrops));
  snapHttp.addHeader("X-Uptime-S", String((unsigned long)(millis() / 1000)));
  snapHttp.addHeader("X-Upload-Ok", String(uploadsOk));
  snapHttp.addHeader("X-Upload-Failed", String(uploadsFailed));
  snapHttp.addHeader("X-Upload-Retried", String(uploadsRetried));
  snapHttp.addHeader("X-Roku-Key-Ok", String(rokuKeyOk));
  snapHttp.addHeader("X-Roku-Key-Fail", String(rokuKeyFail));
  snapHttp.addHeader("X-Roku-Key-Status", String(rokuLastStatus));
  if (rokuIp.length()) snapHttp.addHeader("X-Roku-Ip", rokuIp);
  if (rokuList.length()) snapHttp.addHeader("X-Roku-List", rokuList.substring(0, 700));
  if (tvList.length()) snapHttp.addHeader("X-Tv-List", tvList.substring(0, 400));
  snapHttp.addHeader("X-Tv-Brand", tvBrand);
  snapHttp.addHeader("X-Tv-Pair", tvPairState);
  if (tvEvents.length()) snapHttp.addHeader("X-Tv-Events", tvEvents.substring(0, 900));
  snapHttp.addHeader("X-Wifi-Saved", savedNetworkList().substring(0, 200));
  if (wifiScanList.length()) snapHttp.addHeader("X-Wifi-Scan", wifiScanList.substring(0, 500));
  if (wifiActionDone.length()) snapHttp.addHeader("X-Wifi-Action-Done", wifiActionDone);

  lastFrameLen = fb->len;
  status = snapHttp.POST(fb->buf, fb->len);
  if (status > 0) break;
  snapHttp.end(); tlsClient.stop();
  if (attempt == 1) { uploadsRetried++; delay(250); }
  }
  esp_camera_fb_return(fb);

  if (status == 200) {
    tvEvents = ""; tvEventCount = 0;   // the server has them now; anything new goes out on the next check
    String resp = snapHttp.getString();
    snapHttp.end();
    { static unsigned long lastOk = 0;
      if (millis() - lastOk > 60000) { lastOk = millis(); remoteLog("check reply: " + resp.substring(0, 200)); } }
    String action = jsonString(resp, "action");   // expects {"action":"music"} or {"action":"tv"}
    action.toLowerCase();
    applyCameraFlip(resp);
    applyTvBrand(resp);
    applyTvMute(resp);
    applyWifiAction(resp);
    if (action == "music") setAudio(AUDIO_MUSIC);
    else if (action == "tv") setAudio(AUDIO_TV);
    else if (action != "hold") {
      static unsigned long lastOdd = 0;
      if (millis() - lastOdd > 60000) {
        lastOdd = millis();
        remoteLog("unexpected reply: " + resp.substring(0, 160));
      }
    }
    long nxtMs = jsonSecondsAsMs(resp, "next_in_seconds");
    if (nxtMs > 0) {
      unsigned long ms = (unsigned long)nxtMs;
      if (ms < MIN_INTERVAL_MS) ms = MIN_INTERVAL_MS;
      if (ms > MAX_INTERVAL_MS) ms = MAX_INTERVAL_MS;
      snapshotIntervalMs = ms;
    } else {
      snapshotIntervalMs = 3000;
    }
    consecutiveFailures = 0;
    failsSinceGood = 0;
    lastGoodCheckMs = millis();
    uploadsOk++;
    ledMode = LED_OK;
    return;
  }

  snapHttp.end();
  uploadsFailed++;
  if (status <= 0) tlsClient.stop();   // drop a dead kept-alive socket so the next try starts clean
  Serial.printf("Snapshot failed: HTTP %d\n", status);
  static unsigned long lastFailLog = 0;
  if (millis() - lastFailLog > 60000) {
    lastFailLog = millis();
    remoteLog("snapshot failed: HTTP " + String(status) + ", heap " + String(ESP.getFreeHeap()) + " max block " + String(ESP.getMaxAllocHeap()) + ", rssi " + String(WiFi.RSSI()) + ", fails " + String(consecutiveFailures + 1));
  }
  // Self-heal: a connection that keeps failing while Wi-Fi looks fine gets a clean restart.
  failsSinceGood++;
  bool stuck = millis() - lastGoodCheckMs > 180000UL && failsSinceGood >= 5;   // 3 minutes without a good answer
  if (status <= 0 && (consecutiveFailures + 1 >= 10 || stuck) && millis() > 90000UL) {
    remoteLog(stuck ? "no good check for 3 minutes (" + String(failsSinceGood) + " failed uploads), restarting" : String("10 failed checks in a row, restarting"));
    delay(300);
    ESP.restart();
  }

  if (status == 401 || status == 403) {
    // Website no longer recognizes this token -> register again as new.
    Serial.println("Token rejected. Registering again.");
    setAudio(AUDIO_TV);
    deviceToken = "";
    prefs.remove("token");
    registerUntilDone();
    return;
  }
  handleFailure();
}

// ============================ MAIN ===================================
void setup() {
  // Wi-Fi start-up current can trip the brown-out detector on both boards and
  // cause a reboot loop (two quick blinks repeating, no setup network).
  WRITE_PERI_REG(RTC_CNTL_BROWN_OUT_REG, 0);

  // Relay off (TV) at boot: pins released. Detect the board's trigger polarity first.
  detectRelayPolarity();
  relayPin(RELAY_PIN_L, false);
  relayPin(RELAY_PIN_R, false);

  if (FLASH_LED >= 0) {
    pinMode(FLASH_LED, OUTPUT);
    digitalWrite(FLASH_LED, LOW);
  }
  pinMode(STATUS_LED, OUTPUT);
  ledSet(false);

  Serial.begin(115200);
  Serial.setTimeout(50);
  delay(200);
  Serial.printf("\nGame Watching DJ firmware %s on %s\n", FIRMWARE_VERSION, BOARD_NAME);

  xTaskCreate(ledTask, "led", 2048, nullptr, 1, nullptr);

  // Unique ID from the chip MAC, e.g. "A4CF12B3C4D5"; setup network uses last 4.
  uint64_t mac = ESP.getEfuseMac();
  char idBuf[13];
  snprintf(idBuf, sizeof(idBuf), "%02X%02X%02X%02X%02X%02X",
           (uint8_t)(mac), (uint8_t)(mac >> 8), (uint8_t)(mac >> 16),
           (uint8_t)(mac >> 24), (uint8_t)(mac >> 32), (uint8_t)(mac >> 40));
  deviceId = idBuf;
  apName = "GameDJ-Setup-" + deviceId.substring(8);

  Serial.println("Step 1/4: reading saved settings");
  prefs.begin("gamedj", false);
  deviceToken = prefs.getString("token", "");
  resetReasonText = resetReasonName(esp_reset_reason());
  if (esp_reset_reason() == ESP_RST_BROWNOUT) gTxPower = WIFI_POWER_11dBm;   // only back off after a real power dip

  Serial.println("Step 2/4: checking for double reset (3 s)");
  bool forceSetup = checkDoubleReset();
  Serial.println("Step 3/4: starting Wi-Fi");
  configurePortal();
  connectWiFi(forceSetup);
  Serial.println("Step 4/4: registering with the website");
  registerUntilDone();

  if (!initCamera()) {
    ledMode = LED_ERROR;
    delay(5000);
    ESP.restart();
  }

  {
    char kb[17];
    snprintf(kb, sizeof(kb), "%08X%08X", (unsigned)esp_random(), (unsigned)esp_random());
    liveKey = kb;
    xTaskCreatePinnedToCore(liveTask, "live", 6144, nullptr, 1, nullptr, 0);
  }

  tlsClient.setInsecure();       // TODO for wide release: pin Base44's root certificate
  snapHttp.setReuse(true);       // keep the HTTPS connection open between snapshots
  tlsClient.setTimeout(6);        // seconds: give up on a stalled connect
  snapHttp.setTimeout(8000);      // answers take 3-6 s at times; 4 s caused false failures and restarts

  ledMode = LED_OK;
  printStatus();
  tvBrand = prefs.getString("tvbrand", "roku");
  findRoku();
  findOtherTvs();
  remoteLog(String("boot ok on ") + BOARD_NAME + ", Wi-Fi " + WiFi.SSID() + " " + String(WiFi.RSSI()) + " dBm, reset reason " + resetReasonText + ", tx power " + String((int)gTxPower / 4.0, 1) + " dBm");

  remoteLog(relayPolarityInfo);

  // Relay self-test: music for 1.5 s, then back to TV. Red light should flash.
  setAudio(AUDIO_MUSIC);
  delay(1500);
  setAudio(AUDIO_TV);

  checkForUpdate();   // once at start-up, while still on TV audio

#if PIN_TEST
  {
    const int testPins[4] = {13, 14, 15, 2};
    remoteLog("PIN TEST running: pins 13,14,15,2 cycle 2s on/2s off (on = driven LOW)");
    for (int n = 0; ; n++) {
      bool on = (n % 2 == 0);
      for (int i = 0; i < 4; i++) {
        if (on) { pinMode(testPins[i], OUTPUT); digitalWrite(testPins[i], LOW); }
        else    { pinMode(testPins[i], INPUT); }
      }
      delay(30);
      remoteLog(String("pintest ") + (on ? "ON " : "OFF ") + "readback 13=" + digitalRead(13) + " 14=" + digitalRead(14) +
                " 15=" + digitalRead(15) + " 2=" + digitalRead(2));
      delay(1900);
    }
  }
#endif
}

void loop() {
  static unsigned long lastShot = 0;
  static unsigned long lastUpdateCheck = millis();
  handleSerial();

  static unsigned long offlineSince = 0, lastRejoin = 0;
  if (WiFi.status() != WL_CONNECTED) {
    ledMode = LED_ERROR;
    if (audioSource != AUDIO_TV) setAudio(AUDIO_TV);
    if (offlineSince == 0) { offlineSince = millis(); lastRejoin = millis(); wifiDrops++; }
    // Self-heal: the Wi-Fi chip's own auto-reconnect sometimes gives up on a weak
    // signal. Re-join by hand every 25 s, and restart if still offline after 2 min.
    if (millis() - offlineSince > 120000) {
      Serial.println("Offline for 2 minutes, restarting");
      ESP.restart();
    }
    if (millis() - lastRejoin > 25000) {
      lastRejoin = millis();
      Serial.println("Wi-Fi down, re-joining");
      WiFi.disconnect();
      delay(200);
      if (!joinKnownNetworks(15000)) WiFi.begin();
    }
    delay(1000);
    return;
  }
  offlineSince = 0;
  { static unsigned long lastPs = 0;   // radio must never nap: modem sleep drops uploads on some routers
    if (millis() - lastPs > 10000) { lastPs = millis(); WiFi.setSleep(false); } }

  // Every 6 hours, but only during game audio (never mid-commercial).
  if (millis() - lastUpdateCheck >= (updateRetrySoon ? 900000UL : UPDATE_CHECK_MS) && audioSource == AUDIO_TV) {
    lastUpdateCheck = millis();
    checkForUpdate();
  }

  // Every 10 minutes, only during game audio with the TV unmuted (the scan takes about 6 s):
  // picks up TVs that were off or added after boot, and keeps the app's TV list fresh.
  { static unsigned long lastScan = millis();
    if (millis() - lastScan >= 600000UL && audioSource == AUDIO_TV && !rokuMuted) { lastScan = millis(); findRoku(); if (tvBrand != "roku") findOtherTvs(); } }

  roamCheck();

  unsigned long since = millis() - lastShot;
  bool due = since >= snapshotIntervalMs;
  if (!due && since >= BURST_MIN_GAP_MS && burstsInRow < BURST_MAX_IN_ROW &&
      millis() - lastPeek >= BURST_PEEK_MS && WiFi.status() == WL_CONNECTED) {
    lastPeek = millis();
    if (sceneChanged()) { due = true; burstsInRow++; }
  }
  if (due) {
    if (since >= snapshotIntervalMs) burstsInRow = 0;
    lastShot = millis();
    sendSnapshot();
  }
  delay(20);
}
