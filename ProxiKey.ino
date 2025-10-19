/*
  ProxiKey (ESP32-WROOM-32)
  - Captive-portal Wi-Fi setup (AP fallback: "ProxiKey-Setup" / "proxikey123")
  - Web GUI (SPIFFS) to configure: SSID/PW, distance threshold, debounce, retrigger, BLE device name, and key action
  - BLE Keyboard emulation via ESP32-BLE-Keyboard (Bluetooth Classic BLE HID)
  - HC-SR04 presence detection
  - Persistent config via Preferences (NVS)

  Pins (change as needed):
    TRIG_PIN = 5
    ECHO_PIN = 18  (5V -> 3.3V with resistor divider!)

  Key Action formats supported (examples):
    - HOTKEY: "CTRL+ALT+L"  (use keys: CTRL, SHIFT, ALT, GUI/CMD, plus letters/numbers/F1..F12)
    - TEXT:   "TEXT:Hello World!"
    - MEDIA:  "MEDIA_PLAY_PAUSE", "MEDIA_VOLUME_UP", "MEDIA_MUTE", "MEDIA_NEXT", "MEDIA_PREVIOUS"
*/

#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <DNSServer.h>
#include <SPIFFS.h>
#include <Preferences.h>
#include <BleKeyboard.h>
#include <ArduinoJson.h>

#define TRIG_PIN 5
#define ECHO_PIN 18

// --- Access Point (captive portal) ---
const char *AP_SSID = "ProxiKey-Setup";
const char *AP_PASSWORD = "proxikey123";
const byte DNS_PORT = 53;

DNSServer dnsServer;
AsyncWebServer server(80);
Preferences prefs;

// BLE keyboard (name is configurable, default given here)
String bleName = "ProxiKey";
BleKeyboard bleKeyboard(bleName.c_str(), "ESP32", 100);

// Config structure (persisted)
struct Config
{
    String ssid = "";
    String pass = "";
    float threshold_cm = 30.0;
    uint32_t debounce_ms = 2000;  // minimum time between triggers
    uint32_t retrigger_s = 5;     // lockout after trigger
    String action = "CTRL+ALT+L"; // default: hotkey
    String devname = "ProxiKey";  // BLE advertised name
} cfg;

// State
unsigned long lastTriggerMs = 0;
unsigned long lastActionMs = 0;
float lastDistance = -1.0;
bool wifiConnected = false;
bool inAPMode = false;

// Simple smoothing
float emaDistance = -1.0;
const float EMA_ALPHA = 0.3;

// --- Helpers: timing and distance ---
float readDistanceCm()
{
    digitalWrite(TRIG_PIN, LOW);
    delayMicroseconds(3);
    digitalWrite(TRIG_PIN, HIGH);
    delayMicroseconds(10);
    digitalWrite(TRIG_PIN, LOW);
    long us = pulseIn(ECHO_PIN, HIGH, 30000UL); // 30ms timeout (~5m)
    if (us == 0)
        return -1;                // timeout
    float cm = (us / 2.0) / 29.1; // speed of sound conversion
    return cm;
}

bool presenceDetected(float cm)
{
    return (cm > 0 && cm <= cfg.threshold_cm);
}

// --- BLE Action Parser/Executor ---

// Map string like "CTRL", "SHIFT", "ALT", "GUI"/"CMD" to modifiers
uint8_t modFromToken(const String &t)
{
    String u = t;
    u.toUpperCase();
    if (u == "CTRL" || u == "CONTROL")
        return KEY_LEFT_CTRL;
    if (u == "SHIFT")
        return KEY_LEFT_SHIFT;
    if (u == "ALT")
        return KEY_LEFT_ALT;
    if (u == "GUI" || u == "CMD" || u == "WIN" || u == "META")
        return KEY_LEFT_GUI;
    return 0;
}

// Map tokens to keys (letters, digits, F-keys, common symbols)
uint8_t keyFromToken(const String &t)
{
    String u = t;
    u.toUpperCase();
    if (u.length() == 1)
    {
        char c = u.charAt(0);
        if (c >= 'A' && c <= 'Z')
            return (uint8_t)c; // bleKeyboard handles ASCII letters
        if (c >= '0' && c <= '9')
            return (uint8_t)c;
    }
    if (u == "ENTER" || u == "RETURN")
        return KEY_RETURN;
    if (u == "ESC" || u == "ESCAPE")
        return KEY_ESC;
    if (u == "TAB")
        return KEY_TAB;
    if (u == "SPACE")
        return ' '; // space
    if (u == "BACKSPACE")
        return KEY_BACKSPACE;
    if (u.startsWith("F"))
    {
        int n = u.substring(1).toInt();
        if (n >= 1 && n <= 12)
            return KEY_F1 + (n - 1);
    }
    // Add more as needed (arrows, etc.)
    if (u == "UP")
        return KEY_UP_ARROW;
    if (u == "DOWN")
        return KEY_DOWN_ARROW;
    if (u == "LEFT")
        return KEY_LEFT_ARROW;
    if (u == "RIGHT")
        return KEY_RIGHT_ARROW;
    if (u == "HOME")
        return KEY_HOME;
    if (u == "END")
        return KEY_END;
    if (u == "DELETE")
        return KEY_DELETE;
    if (u == "INSERT")
        return KEY_INSERT;
    if (u == "PAGEUP")
        return KEY_PAGE_UP;
    if (u == "PAGEDOWN")
        return KEY_PAGE_DOWN;
    return 0;
}

// Media keys
bool sendMediaKey(const String &u)
{
    if (u == "MEDIA_PLAY_PAUSE")
    {
        bleKeyboard.write(KEY_MEDIA_PLAY_PAUSE);
        return true;
    }
    if (u == "MEDIA_NEXT")
    {
        bleKeyboard.write(KEY_MEDIA_NEXT_TRACK);
        return true;
    }
    if (u == "MEDIA_PREVIOUS")
    {
        bleKeyboard.write(KEY_MEDIA_PREVIOUS_TRACK);
        return true;
    }
    if (u == "MEDIA_STOP")
    {
        bleKeyboard.write(KEY_MEDIA_STOP);
        return true;
    }
    if (u == "MEDIA_VOLUME_UP")
    {
        bleKeyboard.write(KEY_MEDIA_VOLUME_UP);
        return true;
    }
    if (u == "MEDIA_VOLUME_DOWN")
    {
        bleKeyboard.write(KEY_MEDIA_VOLUME_DOWN);
        return true;
    }
    if (u == "MEDIA_MUTE")
    {
        bleKeyboard.write(KEY_MEDIA_MUTE);
        return true;
    }
    return false;
}

void sendAction(const String &action)
{
    if (!bleKeyboard.isConnected())
        return;

    // TEXT:Hello world
    if (action.startsWith("TEXT:"))
    {
        String text = action.substring(5);
        bleKeyboard.print(text);
        return;
    }

    // MEDIA_...
    {
        String u = action;
        u.toUpperCase();
        if (sendMediaKey(u))
            return;
    }

    // HOTKEY e.g., "CTRL+ALT+L", "CMD+SHIFT+P"
    // Split on '+'
    uint8_t mods[4] = {0, 0, 0, 0};
    int modCount = 0;
    uint8_t mainKey = 0;

    int start = 0, idx;
    Vector<String> parts; // simple vector replacement
    // Minimal split (no std::vector in Arduino by default)
    String tmp = action;
    tmp.trim();
    // manual split
    String token;
    for (size_t i = 0; i < tmp.length(); i++)
    {
        if (tmp.charAt(i) == '+')
        {
            token = tmp.substring(start, i);
            token.trim();
            if (token.length())
                parts.push_back(token);
            start = i + 1;
        }
    }
    token = tmp.substring(start);
    token.trim();
    if (token.length())
        parts.push_back(token);

    // parse all but last as modifiers if they map to mods
    for (size_t i = 0; i < parts.size(); i++)
    {
        uint8_t m = modFromToken(parts[i]);
        if (m)
        {
            if (modCount < 4)
                mods[modCount++] = m;
        }
        else
        {
            // treat as main key if not recognized as modifier; if multiple, last wins
            mainKey = keyFromToken(parts[i]);
        }
    }

    // If we still have no mainKey and there was exactly one token (like "F5")
    if (mainKey == 0 && parts.size() == 1)
    {
        mainKey = keyFromToken(parts[0]);
    }

    // Press modifiers
    for (int i = 0; i < modCount; i++)
    {
        bleKeyboard.press(mods[i]);
    }
    // Press/release main key (if any)
    if (mainKey)
    {
        bleKeyboard.press(mainKey);
        delay(8);
        bleKeyboard.release(mainKey);
    }
    // Release all
    bleKeyboard.releaseAll();
}

// --- Persistence ---
void loadConfig()
{
    prefs.begin("proxikey", true);
    cfg.ssid = prefs.getString("ssid", "");
    cfg.pass = prefs.getString("pass", "");
    cfg.threshold_cm = prefs.getFloat("thresh", 30.0);
    cfg.debounce_ms = prefs.getULong("debounce", 2000);
    cfg.retrigger_s = prefs.getULong("relock", 5);
    cfg.action = prefs.getString("action", "CTRL+ALT+L");
    cfg.devname = prefs.getString("devname", "ProxiKey");
    prefs.end();

    bleName = cfg.devname;
}

void saveConfig()
{
    prefs.begin("proxikey", false);
    prefs.putString("ssid", cfg.ssid);
    prefs.putString("pass", cfg.pass);
    prefs.putFloat("thresh", cfg.threshold_cm);
    prefs.putULong("debounce", cfg.debounce_ms);
    prefs.putULong("relock", cfg.retrigger_s);
    prefs.putString("action", cfg.action);
    prefs.putString("devname", cfg.devname);
    prefs.end();
}

// --- Wi-Fi ---
void startAP()
{
    inAPMode = true;
    WiFi.mode(WIFI_AP_STA);
    WiFi.softAP(AP_SSID, AP_PASSWORD);
    delay(200);

    // DNS: resolve all hosts to our AP IP for captive portal
    IPAddress apIP = WiFi.softAPIP();
    dnsServer.start(DNS_PORT, "*", apIP);
}

void tryConnectSTA()
{
    if (cfg.ssid.length() == 0)
    {
        wifiConnected = false;
        return;
    }
    WiFi.mode(WIFI_STA);
    WiFi.begin(cfg.ssid.c_str(), cfg.pass.c_str());
    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && millis() - start < 12000)
    {
        delay(200);
    }
    wifiConnected = (WiFi.status() == WL_CONNECTED);
}

bool shouldRedirectToPortal(AsyncWebServerRequest *request)
{
    if (!inAPMode)
        return false;
    // Basic captive portal check: if host header is not our AP IP, redirect to /
    if (!request->host().equals(WiFi.softAPIP().toString()))
    {
        return true;
    }
    return false;
}

void handleCaptiveRedirect(AsyncWebServerRequest *request)
{
    AsyncWebServerResponse *res = request->beginResponse(302);
    res->addHeader("Location", String("http://") + WiFi.softAPIP().toString() + "/");
    request->send(res);
}

// --- Web API ---
void sendJSON(AsyncWebServerRequest *request, const String &body)
{
    AsyncWebServerResponse *resp = request->beginResponse(200, "application/json", body);
    resp->addHeader("Cache-Control", "no-store");
    request->send(resp);
}

String statusJSON()
{
    StaticJsonDocument<512> doc;
    doc["wifi"]["mode"] = inAPMode ? "AP" : "STA";
    doc["wifi"]["connected"] = wifiConnected;
    doc["wifi"]["ip"] = inAPMode ? WiFi.softAPIP().toString() : WiFi.localIP().toString();
    doc["ble"]["connected"] = bleKeyboard.isConnected();
    doc["distance_cm"] = lastDistance;
    doc["threshold_cm"] = cfg.threshold_cm;
    doc["now_ms"] = millis();
    doc["last_trigger_ms"] = lastTriggerMs;
    String out;
    serializeJson(doc, out);
    return out;
}

String configJSON()
{
    StaticJsonDocument<768> doc;
    doc["ssid"] = cfg.ssid;
    doc["threshold_cm"] = cfg.threshold_cm;
    doc["debounce_ms"] = cfg.debounce_ms;
    doc["retrigger_s"] = cfg.retrigger_s;
    doc["action"] = cfg.action;
    doc["devname"] = cfg.devname;
    String out;
    serializeJson(doc, out);
    return out;
}

void setupRoutes()
{
    // Captive portal helpers
    server.on("/generate_204", HTTP_GET, [](AsyncWebServerRequest *req) { // Android
        if (shouldRedirectToPortal(req))
            return handleCaptiveRedirect(req);
        req->send(204);
    });
    server.on("/hotspot-detect.html", HTTP_GET, [](AsyncWebServerRequest *req) { // Apple
        if (shouldRedirectToPortal(req))
            return handleCaptiveRedirect(req);
        req->send(200, "text/html", "<html><meta http-equiv='refresh' content='0;url=/'></html>");
    });
    server.on("/ncsi.txt", HTTP_GET, [](AsyncWebServerRequest *req) { // Windows
        if (shouldRedirectToPortal(req))
            return handleCaptiveRedirect(req);
        req->send(200, "text/plain", "OK");
    });

    // Static files
    server.on("/", HTTP_GET, [](AsyncWebServerRequest *req)
              {
    if (shouldRedirectToPortal(req)) return handleCaptiveRedirect(req);
    req->send(SPIFFS, "/index.html", "text/html"); });
    server.serveStatic("/app.js", SPIFFS, "/app.js").setCacheControl("no-cache");
    server.serveStatic("/styles.css", SPIFFS, "/styles.css").setCacheControl("no-cache");

    // API: get status
    server.on("/api/status", HTTP_GET, [](AsyncWebServerRequest *req)
              { sendJSON(req, statusJSON()); });

    // API: get config
    server.on("/api/config", HTTP_GET, [](AsyncWebServerRequest *req)
              { sendJSON(req, configJSON()); });

    // API: save config (JSON body)
    server.on("/api/config", HTTP_POST, [](AsyncWebServerRequest *req) {}, NULL, [](AsyncWebServerRequest *request, uint8_t *data, size_t len, size_t, size_t)
              {
                  StaticJsonDocument<1024> doc;
                  DeserializationError err = deserializeJson(doc, data, len);
                  if (err)
                  {
                      request->send(400, "application/json", "{\"error\":\"bad_json\"}");
                      return;
                  }

                  if (doc.containsKey("ssid"))
                      cfg.ssid = String((const char *)doc["ssid"]);
                  if (doc.containsKey("pass"))
                      cfg.pass = String((const char *)doc["pass"]);
                  if (doc.containsKey("threshold_cm"))
                      cfg.threshold_cm = doc["threshold_cm"].as<float>();
                  if (doc.containsKey("debounce_ms"))
                      cfg.debounce_ms = doc["debounce_ms"].as<uint32_t>();
                  if (doc.containsKey("retrigger_s"))
                      cfg.retrigger_s = doc["retrigger_s"].as<uint32_t>();
                  if (doc.containsKey("action"))
                      cfg.action = String((const char *)doc["action"]);
                  if (doc.containsKey("devname"))
                      cfg.devname = String((const char *)doc["devname"]);

                  saveConfig();
                  request->send(200, "application/json", "{\"ok\":true}");

                  // If SSID/PW changed, try reconnecting in loop()
              });

    // API: test action now
    server.on("/api/test-action", HTTP_POST, [](AsyncWebServerRequest *req)
              {
    sendAction(cfg.action);
    req->send(200, "application/json", "{\"sent\":true}"); });

    // API: reboot (optional)
    server.on("/api/reboot", HTTP_POST, [](AsyncWebServerRequest *req)
              {
    req->send(200, "application/json", "{\"rebooting\":true}");
    delay(150);
    ESP.restart(); });
}

// --- Setup / Loop ---
void setup()
{
    Serial.begin(115200);
    pinMode(TRIG_PIN, OUTPUT);
    pinMode(ECHO_PIN, INPUT);

    // FS
    SPIFFS.begin(true);

    // Load config
    loadConfig();

    // Wi-Fi: try STA; if fail → AP + captive portal
    tryConnectSTA();
    if (!wifiConnected)
    {
        startAP();
    }
    else
    {
        inAPMode = false;
    }

    // Start DNS if in AP mode
    if (inAPMode)
    {
        dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());
    }

    // BLE (use configured device name)
    bleKeyboard.setName(cfg.devname.c_str());
    bleKeyboard.begin();

    // Web server
    setupRoutes();
    server.begin();

    Serial.println("ProxiKey ready.");
}

unsigned long lastWiFiCheck = 0;
unsigned long lastStatusTick = 0;

void loop()
{
    if (inAPMode)
    {
        dnsServer.processNextRequest();
    }

    // Optionally re-try Wi-Fi if STA credentials exist and we're in AP mode
    if (inAPMode && cfg.ssid.length() > 0 && (millis() - lastWiFiCheck) > 10000)
    {
        lastWiFiCheck = millis();
        tryConnectSTA();
        if (wifiConnected)
        {
            // Keep AP+STA or switch to STA only; we’ll keep AP for local portal convenience
            // To switch to STA-only, call WiFi.softAPdisconnect(true);
            inAPMode = false;
            Serial.println("Switched to STA (connected).");
        }
    }

    // Read distance
    float d = readDistanceCm();
    if (d > 0)
    {
        if (emaDistance < 0)
            emaDistance = d;
        emaDistance = EMA_ALPHA * d + (1 - EMA_ALPHA) * emaDistance;
        lastDistance = emaDistance;
    }
    else
    {
        lastDistance = d; // -1 if timeout
    }

    // Check trigger logic
    unsigned long now = millis();
    static bool lockout = false;
    static unsigned long lockoutEndMs = 0;

    if (lockout && now >= lockoutEndMs)
    {
        lockout = false;
    }

    if (!lockout && bleKeyboard.isConnected() && presenceDetected(lastDistance))
    {
        // Debounce
        if (now - lastActionMs >= cfg.debounce_ms)
        {
            sendAction(cfg.action);
            lastActionMs = now;
            lastTriggerMs = now;
            // Retrigger lockout (seconds)
            lockout = true;
            lockoutEndMs = now + (cfg.retrigger_s * 1000UL);
            Serial.println("Action sent, entering lockout.");
        }
    }

    // Optional: status tick
    if (now - lastStatusTick > 2000)
    {
        lastStatusTick = now;
        Serial.printf("Dist=%.1f cm, thresh=%.1f, BLE=%s, WiFi=%s\n",
                      lastDistance, cfg.threshold_cm,
                      bleKeyboard.isConnected() ? "YES" : "NO",
                      wifiConnected ? "STA" : (inAPMode ? "AP" : "OFF"));
    }

    delay(35);
}

// --- Minimal Vector helper (since STL vector isn't default) ---
template <typename T>
class Vector
{
public:
    Vector() : _size(0), _cap(0), _data(nullptr) {}
    ~Vector()
    {
        if (_data)
            free(_data);
    }
    void push_back(const T &v)
    {
        if (_size + 1 > _cap)
        {
            _cap = _cap ? _cap * 2 : 4;
            _data = (T *)realloc(_data, _cap * sizeof(T));
        }
        _data[_size++] = v;
    }
    T &operator[](size_t i) { return _data[i]; }
    size_t size() const { return _size; }

private:
    size_t _size, _cap;
    T *_data;
};