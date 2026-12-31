// HomeStack Device Manager - M5Stack Core2 touch panel for Zigbee2MQTT devices
// exposed through Home Assistant.
//
// The device list is discovered at runtime: every cover / switch / light that
// Home Assistant got from the MQTT integration (Zigbee2MQTT) gets a row with a
// toggle. Covers: ON = open, OFF = closed, plus a stop button.

#include <M5Unified.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <U8g2lib.h>  // only for its Greek-capable bitmap font
#include <vector>
#include "secrets.h"

// ---------------------------------------------------------------- model ----

struct Device {
  String id;     // entity_id, e.g. cover.rolo_master
  String name;   // friendly name (UTF-8)
  String state;  // HA state string
  bool group = false;
  uint32_t holdUntil = 0;  // keep optimistic state until this millis()
  bool isCover() const { return id.startsWith("cover."); }
  bool available() const { return state != "unavailable" && state.length() > 0; }
  bool known() const { return available() && state != "unknown"; }
  bool on() const { return state == "open" || state == "opening" || state == "on"; }
};

enum Action : uint8_t { ACT_OFF = 0, ACT_ON = 1, ACT_STOP = 2 };
struct Command {
  char id[72];
  Action action;
};

enum NetState { NET_NOCONFIG, NET_WIFI, NET_HA_ERROR, NET_OK };

static std::vector<Device> devices;
static SemaphoreHandle_t lock;
static QueueHandle_t cmdQueue;
static volatile NetState netState = NET_WIFI;
static volatile int lastHttpCode = 0;
static volatile bool dirty = true;

// Power management, shared between the UI loop and the network task.
static volatile bool screenOn = true;       // false: nobody is looking, poll rarely
static volatile bool pollNow = false;       // UI asks for an immediate refresh
static volatile bool sleepRequest = false;  // UI asks the network task to shut the radio down
static volatile bool radioOff = false;      // network task confirms the radio is down

static bool configured() {
  return strcmp(WIFI_PASS, "CHANGE_ME") != 0 && strcmp(HA_TOKEN, "CHANGE_ME") != 0;
}

// -------------------------------------------------------------- network ----

static WiFiClientSecure tls;
static WiFiClient plain;

// One HTTPClient for the whole run: destroying it would close the connection and
// force a new TLS handshake (1-2 s on the ESP32) for every request.
static HTTPClient http;

static bool haPost(const String &path, const String &body, String *response) {
  static uint8_t logged = 0;
  uint32_t t0 = millis();
  String url = String(HA_URL) + path;
  bool ok = url.startsWith("https") ? http.begin(tls, url) : http.begin(plain, url);
  if (!ok) return false;
  http.setReuse(true);
  http.setTimeout(8000);
  http.addHeader("Authorization", String("Bearer ") + HA_TOKEN);
  http.addHeader("Content-Type", "application/json");
  int code = http.POST(body);
  lastHttpCode = code;
  if (code > 0) {  // always drain the body so the connection can be reused
    String text = http.getString();
    if (code == 200 && response) *response = text;
  }
  http.end();  // keeps the socket open when the server allows keep-alive
  if (logged < 12) {
    logged++;
    Serial.printf("[http] %s -> %d in %u ms\n", path.c_str(), code, (unsigned)(millis() - t0));
  }
  return code == 200;
}

// One request returns "entity_id|G or D|state|friendly name" per line.
static const char POLL_BODY[] = R"json({"template":"{% for e in integration_entities('mqtt') if e.split('.')[0] in ['cover','switch','light'] and device_attr(e,'model') != 'Bridge' %}{{ e }}|{{ 'G' if device_attr(e,'model') == 'Group' else 'D' }}|{{ states(e) }}|{{ state_attr(e,'friendly_name') }}\n{% endfor %}"})json";

static void poll() {
  String text;
  if (!haPost("/api/template", POLL_BODY, &text)) {
    if (netState != NET_HA_ERROR) dirty = true;
    netState = NET_HA_ERROR;
    return;
  }
  std::vector<Device> groups, singles;
  int pos = 0;
  while (pos < (int)text.length()) {
    int eol = text.indexOf('\n', pos);
    if (eol < 0) eol = text.length();
    String line = text.substring(pos, eol);
    pos = eol + 1;
    int a = line.indexOf('|');
    int b = line.indexOf('|', a + 1);
    int c = line.indexOf('|', b + 1);
    if (a < 0 || b < 0 || c < 0) continue;
    Device d;
    d.id = line.substring(0, a);
    d.id.trim();
    d.group = line.substring(a + 1, b) == "G";
    d.state = line.substring(b + 1, c);
    d.name = line.substring(c + 1);
    d.name.trim();
    (d.group ? groups : singles).push_back(d);
  }
  groups.insert(groups.end(), singles.begin(), singles.end());

  xSemaphoreTake(lock, portMAX_DELAY);
  uint32_t now = millis();
  bool changed = groups.size() != devices.size() || netState != NET_OK;
  for (auto &n : groups) {
    for (auto &o : devices) {
      if (o.id != n.id) continue;
      if ((int32_t)(o.holdUntil - now) > 0) {  // optimistic state still held
        n.state = o.state;
        n.holdUntil = o.holdUntil;
      }
      if (o.state != n.state || o.name != n.name) changed = true;
      break;
    }
  }
  if (!changed) {
    for (size_t i = 0; i < groups.size(); i++)
      if (groups[i].id != devices[i].id) changed = true;
  }
  devices.swap(groups);
  xSemaphoreGive(lock);
  netState = NET_OK;
  if (changed) dirty = true;
}

static void sendCommand(const Command &c) {
  String id(c.id);
  String path;
  if (id.startsWith("cover.")) {
    path = c.action == ACT_ON ? "/api/services/cover/open_cover"
         : c.action == ACT_OFF ? "/api/services/cover/close_cover"
                               : "/api/services/cover/stop_cover";
  } else {
    path = c.action == ACT_ON ? "/api/services/homeassistant/turn_on"
                              : "/api/services/homeassistant/turn_off";
  }
  bool ok = haPost(path, "{\"entity_id\":\"" + id + "\"}", nullptr);
  Serial.printf("[cmd] %s action=%d -> %s (http %d)\n", c.id, c.action, ok ? "ok" : "FAILED", (int)lastHttpCode);
}

// Remembering the access point lets a wake-up reconnect without a channel scan.
static uint8_t apBssid[6];
static int32_t apChannel = 0;

static void wifiStart() {
  WiFi.mode(WIFI_STA);
  WiFi.setSleep(WIFI_PS_MIN_MODEM);  // radio naps between access point beacons
  if (apChannel) WiFi.begin(WIFI_SSID, WIFI_PASS, apChannel, apBssid);
  else WiFi.begin(WIFI_SSID, WIFI_PASS);
}

static void netTask(void *) {
  if (!configured()) {
    netState = NET_NOCONFIG;
    radioOff = true;
    vTaskDelete(nullptr);
  }
  tls.setInsecure();  // LAN reverse proxy with a private certificate
  WiFi.setAutoReconnect(true);
  wifiStart();
  uint32_t lastPoll = 0, lastBegin = millis();
  bool wasConnected = false;
  for (;;) {
    if (sleepRequest) {  // going to light sleep: close everything, radio off
      http.end();
      tls.stop();
      plain.stop();
      WiFi.disconnect(true);
      WiFi.mode(WIFI_OFF);
      radioOff = true;
      while (sleepRequest) vTaskDelay(pdMS_TO_TICKS(20));
      radioOff = false;
      wifiStart();
      lastBegin = millis();
      lastPoll = 0;
      wasConnected = false;
      netState = NET_WIFI;
      dirty = true;
      continue;
    }
    if (WiFi.status() != WL_CONNECTED) {
      if (netState != NET_WIFI) dirty = true;
      netState = NET_WIFI;
      if (wasConnected) {
        wasConnected = false;
        lastBegin = millis();
      }
      if (millis() - lastBegin > 15000) {
        lastBegin = millis();
        apChannel = 0;  // the access point may have moved: scan again
        WiFi.disconnect();
        wifiStart();
      }
      vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    if (!wasConnected) {
      wasConnected = true;
      apChannel = WiFi.channel();
      if (WiFi.BSSID()) memcpy(apBssid, WiFi.BSSID(), 6);
      else apChannel = 0;
    }
    Command c;
    bool sent = false;
    while (xQueueReceive(cmdQueue, &c, sent ? 0 : pdMS_TO_TICKS(200)) == pdTRUE) {
      sendCommand(c);
      sent = true;
    }
    // With the screen off (on USB power) a slow poll just keeps the connection warm.
    uint32_t interval = screenOn ? 3000 : 20000;
    if (sent || pollNow || lastPoll == 0 || millis() - lastPoll > interval) {
      pollNow = false;
      if (sent) vTaskDelay(pdMS_TO_TICKS(400));
      poll();
      lastPoll = millis();
      if (lastPoll == 0) lastPoll = 1;
    }
  }
}

// ------------------------------------------------------------------- UI ----

static const lgfx::U8g2font fontGreek(u8g2_font_unifont_t_greek);
static M5Canvas canvas(&M5.Display);

static const int SCR_W = 320, SCR_H = 240;
static const int HEADER_H = 30;
static const int ROW_H = 58;
static const int VIEW_H = SCR_H - HEADER_H;
static const int SW_W = 62, SW_H = 32, SW_X = SCR_W - SW_W - 12;
static const int STOP_W = 40, STOP_X = SW_X - STOP_W - 10;
static const int NAME_CHARS = 22;  // characters per line next to the controls

static const uint16_t C_BG = 0x0841, C_ROW = 0x10A2, C_ROW_ALT = 0x18E3, C_HEADER = 0x1A6B;
static const uint16_t C_TEXT = 0xFFFF, C_DIM = 0x7BEF, C_GROUP = 0xFE60;
static const uint16_t C_ON = 0x2E8B, C_OFF = 0x4A69, C_UNKNOWN = 0x6B4D, C_KNOB = 0xFFFF;
static const uint16_t C_STOP = 0xC986, C_OK = 0x2E8B, C_ERR = 0xE8A4, C_WARN = 0xFE60;

static float scrollY = 0;
static float scrollStart = 0;
static uint32_t lastTouch = 0;

// Screen timeline: full brightness -> dimmed -> off. Once off, the Core2 goes into
// light sleep (Wi-Fi off, CPU halted) until the screen is touched. On USB power it
// stays awake with the screen off instead, so it responds instantly.
enum ScreenState { SCREEN_ON, SCREEN_DIM, SCREEN_OFF };
static ScreenState screen = SCREEN_ON;
static const uint8_t BRIGHT_ON = 128, BRIGHT_DIM = 30;
#ifndef CPU_MHZ
#define CPU_MHZ 160  // 80 saves a little more, but doubles the reconnect time after a wake-up
#endif
#ifdef SLEEP_TEST  // bench test: short timeouts, sleep even on USB, wake by timer
static const uint32_t DIM_AFTER_MS = 8000, OFF_AFTER_MS = 20000;
static const uint64_t SLEEP_WAKE_US = 15000000ULL;
#else
static const uint32_t DIM_AFTER_MS = 20000, OFF_AFTER_MS = 40000;
static const uint64_t SLEEP_WAKE_US = m5::Power_Class::sleep_no_timer;
#endif

static int maxScroll(size_t n) {
  int m = (int)n * ROW_H - VIEW_H;
  return m > 0 ? m : 0;
}

// Byte offset after `count` UTF-8 code points.
static int utf8Advance(const String &s, int from, int count) {
  int i = from;
  while (i < (int)s.length() && count > 0) {
    i++;
    while (i < (int)s.length() && ((uint8_t)s[i] & 0xC0) == 0x80) i++;
    count--;
  }
  return i;
}
static int utf8Len(const String &s) {
  int n = 0;
  for (size_t i = 0; i < s.length(); i++)
    if (((uint8_t)s[i] & 0xC0) != 0x80) n++;
  return n;
}

// Split a name into at most two lines, breaking at a space when possible.
static void wrapName(const String &name, String &l1, String &l2) {
  if (utf8Len(name) <= NAME_CHARS) {
    l1 = name;
    l2 = "";
    return;
  }
  int limit = utf8Advance(name, 0, NAME_CHARS);
  int cut = name.lastIndexOf(' ', limit);
  if (cut <= 0) cut = limit;
  l1 = name.substring(0, cut);
  l2 = name.substring(cut);
  l2.trim();
  if (utf8Len(l2) > NAME_CHARS) l2 = l2.substring(0, utf8Advance(l2, 0, NAME_CHARS - 1)) + "~";
}

static void drawSwitch(int x, int y, const Device &d) {
  uint16_t track = !d.known() ? C_UNKNOWN : d.on() ? C_ON : C_OFF;
  int r = SW_H / 2;
  canvas.fillRoundRect(x, y, SW_W, SW_H, r, track);
  int kx = !d.known() ? x + SW_W / 2 : d.on() ? x + SW_W - r : x + r;
  if (d.available()) {
    canvas.fillCircle(kx, y + r, r - 4, C_KNOB);
  } else {
    canvas.drawCircle(kx, y + r, r - 4, C_DIM);
  }
}

// Battery level is read over I2C from the PMIC, so only refresh it every few seconds.
static int batteryLevel = -1;
static bool batteryCharging = false;

static void updateBattery() {
  static uint32_t last = 0;
  if (last != 0 && millis() - last < 5000) return;
  last = millis() | 1;
  batteryLevel = M5.Power.getBatteryLevel();  // 0-100, or <0 if unknown
  batteryCharging = M5.Power.isCharging() == m5::Power_Class::is_charging;
}

// Draws a battery icon with the percentage to its left; right edge at `right`.
// Returns the x where the drawing starts.
static int drawBattery(int right, int cy) {
  if (batteryLevel < 0) return right;
  const int w = 22, h = 11;
  int x = right - w - 2, y = cy - h / 2;
  uint16_t col = batteryCharging ? C_OK : batteryLevel > 50 ? C_OK : batteryLevel > 20 ? C_WARN : C_ERR;
  canvas.drawRect(x, y, w, h, C_TEXT);
  canvas.fillRect(x + w, cy - 2, 2, 5, C_TEXT);  // terminal nub
  int fill = (w - 4) * batteryLevel / 100;
  if (fill > 0) canvas.fillRect(x + 2, y + 2, fill, h - 4, col);
  if (batteryCharging) {  // small lightning bolt
    int bx = x + w / 2;
    canvas.fillTriangle(bx + 2, y - 1, bx - 3, cy + 1, bx, cy + 1, C_TEXT);
    canvas.fillTriangle(bx - 2, y + h, bx + 3, cy - 1, bx, cy - 1, C_TEXT);
  }
  char pct[8];
  snprintf(pct, sizeof(pct), "%d%%", batteryLevel);
  canvas.setTextDatum(middle_right);
  canvas.setTextColor(C_TEXT);
  canvas.drawString(pct, x - 4, cy);
  return x - 4 - canvas.textWidth(pct);
}

static void drawHeader(NetState ns) {
  updateBattery();
  canvas.fillRect(0, 0, SCR_W, HEADER_H, C_HEADER);
  canvas.setFont(&fontGreek);
  canvas.setTextDatum(middle_left);
  canvas.setTextColor(C_TEXT);
  canvas.drawString("Συσκευές Zigbee", 10, HEADER_H / 2);
  const char *label = "OK";
  uint16_t col = C_OK;
  char buf[24];
  if (ns == NET_WIFI) {
    label = "WiFi...";
    col = C_WARN;
  } else if (ns == NET_HA_ERROR) {
    snprintf(buf, sizeof(buf), "HA err %d", (int)lastHttpCode);
    label = buf;
    col = C_ERR;
  } else if (ns == NET_NOCONFIG) {
    label = "setup";
    col = C_ERR;
  }
  canvas.setTextDatum(middle_right);
  canvas.setTextColor(C_TEXT);
  canvas.drawString(label, SCR_W - 26, HEADER_H / 2);
  canvas.fillCircle(SCR_W - 14, HEADER_H / 2, 5, col);
  drawBattery(SCR_W - 26 - canvas.textWidth(label) - 10, HEADER_H / 2);
}

static void drawMessage(const char *l1, const char *l2, const char *l3) {
  canvas.setFont(&fontGreek);
  canvas.setTextDatum(middle_center);
  canvas.setTextColor(C_TEXT);
  canvas.drawString(l1, SCR_W / 2, 100);
  canvas.setTextColor(C_DIM);
  canvas.drawString(l2, SCR_W / 2, 130);
  canvas.drawString(l3, SCR_W / 2, 152);
}

static void draw() {
  NetState ns = netState;
  canvas.fillScreen(C_BG);

  xSemaphoreTake(lock, portMAX_DELAY);
  size_t n = devices.size();
  int ms = maxScroll(n);
  if (scrollY > ms) scrollY = ms;
  if (scrollY < 0) scrollY = 0;
  int sy = (int)scrollY;

  canvas.setClipRect(0, HEADER_H, SCR_W, VIEW_H);
  for (size_t i = 0; i < n; i++) {
    int y = HEADER_H + (int)i * ROW_H - sy;
    if (y + ROW_H <= HEADER_H || y >= SCR_H) continue;
    const Device &d = devices[i];
    canvas.fillRect(0, y, SCR_W, ROW_H - 2, (i & 1) ? C_ROW_ALT : C_ROW);
    if (d.group) canvas.fillRect(0, y, 4, ROW_H - 2, C_GROUP);

    String l1, l2;
    wrapName(d.name, l1, l2);
    canvas.setFont(&fontGreek);
    canvas.setTextDatum(middle_left);
    canvas.setTextColor(!d.available() ? C_DIM : d.group ? C_GROUP : C_TEXT);
    int cy = y + (ROW_H - 2) / 2;
    if (l2.length()) {
      canvas.drawString(l1, 12, cy - 9);
      canvas.drawString(l2, 12, cy + 9);
    } else {
      canvas.drawString(l1, 12, cy);
    }

    int by = cy - SW_H / 2;
    if (d.isCover()) {
      canvas.fillRoundRect(STOP_X, by, STOP_W, SW_H, 8, d.available() ? C_STOP : C_UNKNOWN);
      canvas.fillRect(STOP_X + STOP_W / 2 - 6, by + SW_H / 2 - 6, 12, 12, C_KNOB);
    }
    drawSwitch(SW_X, by, d);
  }
  if (ms > 0) {  // scroll indicator
    int barH = VIEW_H * VIEW_H / ((int)n * ROW_H);
    int barY = HEADER_H + (VIEW_H - barH) * sy / ms;
    canvas.fillRect(SCR_W - 3, barY, 3, barH, C_DIM);
  }
  xSemaphoreGive(lock);
  canvas.clearClipRect();

  if (ns == NET_NOCONFIG) {
    drawMessage("Setup needed", "Fill in include/secrets.h", "then build and upload again");
  } else if (n == 0 && ns == NET_WIFI) {
    drawMessage("Connecting to WiFi...", WIFI_SSID, "");
  } else if (n == 0 && ns == NET_HA_ERROR) {
    char b[40];
    snprintf(b, sizeof(b), "HTTP status %d", (int)lastHttpCode);
    drawMessage("Home Assistant not reachable", HA_URL, b);
  } else if (n == 0) {
    drawMessage("No Zigbee devices found", "", "");
  }

  drawHeader(ns);
  canvas.pushSprite(0, 0);
}

static void queueCommand(Device &d, Action a) {
  Command c;
  strlcpy(c.id, d.id.c_str(), sizeof(c.id));
  c.action = a;
  if (xQueueSend(cmdQueue, &c, 0) != pdTRUE) return;
  if (a != ACT_STOP) {  // optimistic feedback until HA reports back
    if (d.isCover()) d.state = a == ACT_ON ? "open" : "closed";
    else d.state = a == ACT_ON ? "on" : "off";
    d.holdUntil = millis() + 2500;
  }
  M5.Power.setVibration(120);
  delay(25);
  M5.Power.setVibration(0);
}

static void handleClick(int x, int y) {
  if (y < HEADER_H) return;
  xSemaphoreTake(lock, portMAX_DELAY);
  int idx = (y - HEADER_H + (int)scrollY) / ROW_H;
  if (idx >= 0 && idx < (int)devices.size()) {
    Device &d = devices[idx];
    if (d.available()) {
      if (x >= SW_X - 5) {
        queueCommand(d, d.on() ? ACT_OFF : ACT_ON);
      } else if (d.isCover() && x >= STOP_X - 5) {
        queueCommand(d, ACT_STOP);
      }
    }
  }
  xSemaphoreGive(lock);
  dirty = true;
}

static void scrollBy(int dy) {
  scrollY += dy;
  dirty = true;
}

// True while USB power is connected (refreshed every 2 s; it is an I2C read).
static bool externalPower() {
#ifdef SLEEP_TEST
  return false;
#else
  static uint32_t last = 0;
  static bool ext = false;
  if (last == 0 || millis() - last > 2000) {
    last = millis() | 1;
    ext = M5.Power.getVBUSVoltage() > 4000;  // mV; -1 when the PMIC cannot tell
  }
  return ext;
#endif
}

static void screenWake() {
  if (screen == SCREEN_OFF) {
    M5.Display.wakeup();
    screenOn = true;
    pollNow = true;
    draw();  // show the last known states before the backlight comes on
  }
  M5.Display.setBrightness(BRIGHT_ON);
  screen = SCREEN_ON;
}

static void screenOff() {
  M5.Display.setBrightness(0);
  M5.Display.sleep();
  screen = SCREEN_OFF;
  screenOn = false;
}

// Shuts the radio down, halts the CPU until the screen is touched, then brings
// everything back. Returns after wake-up.
static void lightSleep() {
  Serial.println("[power] light sleep");
  sleepRequest = true;
  uint32_t t0 = millis();
  while (!radioOff && millis() - t0 < 12000) delay(10);  // a request may be in flight
  M5.Power.setLed(0);
  Serial.flush();
  M5.Power.lightSleep(SLEEP_WAKE_US, true);
  M5.Power.setLed(255);
  sleepRequest = false;
  Serial.printf("[power] woke up, cause=%d\n", (int)esp_sleep_get_wakeup_cause());
}

void setup() {
  auto cfg = M5.config();
  cfg.internal_imu = false;  // unused hardware stays powered down
  cfg.internal_mic = false;
  cfg.internal_spk = false;
  cfg.output_power = false;  // no 5 V boost for the expansion port
  M5.begin(cfg);
  // A slower clock uses less power. It is set once, before Wi-Fi starts: changing it
  // while a connection is open makes the connection stall.
  setCpuFrequencyMhz(CPU_MHZ);
  Serial.begin(115200);
  M5.Display.setBrightness(BRIGHT_ON);
  Serial.printf("\n[boot] HomeStack Device Manager, board=%d, display=%dx%d, configured=%d, vbus=%d mV\n",
                (int)M5.getBoard(), (int)M5.Display.width(), (int)M5.Display.height(), (int)configured(),
                (int)M5.Power.getVBUSVoltage());

  canvas.setPsram(true);
  canvas.setColorDepth(16);
  if (!canvas.createSprite(SCR_W, SCR_H)) Serial.println("[boot] sprite allocation FAILED");

  lock = xSemaphoreCreateMutex();
  cmdQueue = xQueueCreate(8, sizeof(Command));
  lastTouch = millis();
  xTaskCreatePinnedToCore(netTask, "net", 12288, nullptr, 1, nullptr, 0);
}

void loop() {
  M5.update();
  uint32_t now = millis();
  static bool swallow = false;  // the touch that wakes a dark screen does nothing else

  bool touched = M5.Touch.getCount() > 0 || M5.BtnA.isPressed() || M5.BtnB.isPressed() || M5.BtnC.isPressed();
  if (touched) {
    lastTouch = now;
    if (screen == SCREEN_OFF) swallow = true;
    if (screen != SCREEN_ON) screenWake();
  } else if (screen == SCREEN_ON && now - lastTouch > DIM_AFTER_MS) {
    screen = SCREEN_DIM;
    M5.Display.setBrightness(BRIGHT_DIM);
  } else if (screen == SCREEN_DIM && now - lastTouch > OFF_AFTER_MS) {
    screenOff();
  }

  if (screen == SCREEN_OFF) {
    if (externalPower()) {  // plugged in: stay connected, just idle slowly
      delay(50);
      return;
    }
    lightSleep();
    lastTouch = millis();
    swallow = true;
    screenWake();
    return;
  }

  auto t = M5.Touch.getDetail();
  if (swallow) {
    if (M5.Touch.getCount() == 0 && !t.isPressed()) swallow = false;
  } else {
    if (t.wasPressed()) scrollStart = scrollY;
    if (t.isDragging() || t.isFlicking()) {
      scrollY = scrollStart - t.distanceY();
      dirty = true;
    }
    if (t.wasClicked() && t.y < SCR_H) handleClick(t.x, t.y);
    if (M5.BtnA.wasClicked()) scrollBy(-3 * ROW_H);
    if (M5.BtnC.wasClicked()) scrollBy(3 * ROW_H);
    if (M5.BtnB.wasClicked()) scrollBy(-100000);
  }

  static uint32_t lastDraw = 0;
  if (dirty || now - lastDraw > 5000) {  // the periodic redraw only refreshes the battery
    dirty = false;
    lastDraw = now;
    draw();
  }

  static NetState lastLogged = (NetState)-1;
  if (netState != lastLogged) {
    lastLogged = netState;
    xSemaphoreTake(lock, portMAX_DELAY);
    size_t n = devices.size();
    xSemaphoreGive(lock);
    Serial.printf("[net] state=%d http=%d devices=%u ip=%s cpu=%u MHz\n", (int)lastLogged, (int)lastHttpCode,
                  (unsigned)n, WiFi.localIP().toString().c_str(), (unsigned)getCpuFrequencyMhz());
  }
  delay(10);
}
