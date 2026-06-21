/*
 * ESP32-C3 + MAX7219 Dot Matrix — WiFi Scrolling Text (smart setup edition)
 * ---------------------------------------------------------------------
 * FLOW:
 *  1) On first boot (no saved network) the device opens its own WiFi
 *     network (AP mode). The display continuously scrolls how to connect
 *     and "192.168.4.1".
 *  2) Connect your phone to the "KAYAN-YAZI" network and open 192.168.4.1.
 *     (On most phones a setup page opens automatically — captive portal.)
 *  3) Pick your home network from the list, enter the password, press "Save".
 *  4) The device connects, stores the setting in memory and scrolls
 *     "Hello! IP: XX.XX.XX.XX". From then on it connects to the home
 *     network automatically on every boot.
 *  5) Open the web interface at the same IP to set the scrolling text/speed.
 *
 * To reset WiFi (return to setup mode):
 *   - Hold the BOOT button on the ESP32 while powering on, OR
 *   - Press the "Forget WiFi" button in the web interface.
 *
 * Required libraries (Arduino IDE > Library Manager):
 *   - MD_Parola    (majicDesigns)
 *   - MD_MAX72XX   (majicDesigns)
 *   - PubSubClient (Nick O'Leary) — for MQTT
 *   - ESP32 board package (Boards Manager) — Preferences/WebServer/DNSServer/time/WiFiClientSecure come with it.
 *
 * Wiring (ESP32-C3 -> MAX7219 module):
 *   VCC -> 5V (VIN/5V)   GND -> GND
 *   DIN -> GPIO6     CS -> GPIO5     CLK -> GPIO4   (software SPI)
 *
 * NOTE (ESP32-C3): This board only has pins GPIO0..21.
 *   - GPIO11..17 are reserved for internal flash, DO NOT USE.
 *   - GPIO18/19 are native USB (USB-JTAG), GPIO20/21 are the serial port
 *     (UART0), so those were avoided too.
 *   - GPIO2, GPIO8, GPIO9 are strapping pins; GPIO9 is the BOOT button.
 *   Safe free pins were chosen: 6 (DIN), 5 (CS), 4 (CLK).
 */

#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <MD_Parola.h>
#include <MD_MAX72xx.h>
#include <SPI.h>
#include <time.h>
#include <PubSubClient.h>
#include <WiFiClientSecure.h>
#include <ESPmDNS.h>
#include <HTTPClient.h>

// ===================== SETTINGS =====================
// Module type: if text appears mirrored/scrambled, change this.
//   FC16_HW, GENERIC_HW, PAROLA_HW, ICSTATION_HW
#define HARDWARE_TYPE MD_MAX72XX::FC16_HW
// --- NUMBER OF PANELS ---
// NOTE: Must exactly match the physical number of 8x8 blocks.
// #define MAX_DEVICES 8        // BACKUP: two screens side by side (8 panels = 64 columns).
                                //         If you go back to dual screen, enable the line above and disable the one below.
#define MAX_DEVICES   8          // single screen (4 panels = 32 columns)

#define DATA_PIN   6             // DIN
#define CS_PIN      5             // CS / LOAD
#define CLK_PIN     4             // CLK

#define BOOT_BTN    9             // BOOT button on the ESP32-C3 (WiFi reset)

// Access point info used in setup mode. AP_SSID is made unique per device
// at boot (e.g. "KAYAN-YAZI-AB12") so several devices don't clash during setup.
char        AP_SSID[24] = "KAYAN-YAZI";
const char* AP_PASS = "12345678";   // must be at least 8 characters

// mDNS name: after connecting, open http://<name>.local (no IP needed).
// Configurable from the control panel so multiple devices get unique names.
char mdnsName[32] = "kayan-yazi";

// Web interface password (HTTP Basic Auth, username "admin"). Default below.
// Changeable from the panel; a factory reset restores this default.
const char* WEB_USER = "admin";
char webPass[32] = "12345678";

#define WIFI_TIMEOUT_MS  25000  // how long to try connecting to the home network
// ==================================================

MD_Parola P = MD_Parola(HARDWARE_TYPE, DATA_PIN, CLK_PIN, CS_PIN, MAX_DEVICES);
WebServer  server(80);
DNSServer  dnsServer;
Preferences prefs;

const byte DNS_PORT = 53;

bool apMode = false;              // true = setup mode, false = connected to home network
// Big enough for several long RSS headlines joined together (MD_Parola keeps a
// pointer to this buffer, so it must stay valid for the whole scroll).
char displayText[1024] = "HELLO";
uint8_t scrollSpeed   = 50;       // small = fast, large = slow (ms)
uint8_t intensity     = 0;        // brightness 0-15

// ---- Playlist ----
// The display scrolls the enabled rows in order "turns" times each, then loops.
#define MAX_SLIDES 12
// Row types
#define TIP_METIN  0
#define TIP_SAAT   1      // 14.30
#define TIP_TARIH  2      // 01.12.2026
#define TIP_MQTT   3      // latest message from an MQTT topic
#define TIP_PACMAN 4      // PacMan animation (not text)
#define TIP_RSS    5      // RSS feed headlines
struct Slide {
  uint8_t  type;    // 0 text, 1 clock, 2 date, 3 mqtt, 4 pacman, 5 rss
  String   text;    // text: the string (may contain {topic}) | mqtt: topic | rss: feed URL
  uint8_t  turns;   // text: full scrolls (1-9) | rss: number of headlines (1-9)
  bool     on;      // is the row enabled
  uint16_t fromMin; // active window start, minutes from midnight (0..1439)
  uint16_t toMin;   // active window end. If fromMin==toMin -> always on (all day)
  String   rssCache;       // (runtime) latest headlines, not stored in flash
  unsigned long rssLast;   // (runtime) last fetch time (millis)
};
#define RSS_REFRESH_MS (10UL * 60UL * 1000UL)   // refresh RSS every 10 minutes
Slide slides[MAX_SLIDES];
int  slideCount   = 0;
int  curSlide     = 0;            // currently shown row
int  curTurns     = 0;            // completed turns on this row
bool playlistMode = false;        // true = playlist running in loop
bool noActive     = false;        // true = no row is active for the current time
unsigned long lastRecheck = 0;    // timer to re-check the schedule while idle

// ---- PacMan animation ----
// Comes from the right, eats the dots on the left. If it comes from the wrong side, set PAC_FROM_RIGHT to 0.
#define PAC_FROM_RIGHT 1
#define PAC_ROW        3          // dot row (vertically centered)
#define PAC_DOT_START  2          // first dot column
#define PAC_DOT_GAP    6          // spacing between dots
const uint8_t PAC_OPEN[8] = {     // mouth open (wedge facing left)
  0b00111100, 0b01111110, 0b00111111, 0b00001111,
  0b00001111, 0b00111111, 0b01111110, 0b00111100 };
const uint8_t PAC_CLOSED[8] = {   // mouth closed (full circle)
  0b00111100, 0b01111110, 0b11111111, 0b11111111,
  0b11111111, 0b11111111, 0b01111110, 0b00111100 };
int  pacX = 0;                    // pacman left edge (logical column)
bool pacMouth = true;
int  pacStep = 0;
unsigned long pacLast = 0;
void startPacman();               // forward declaration
void runPacman();                 // forward declaration

int32_t tzOffsetSec = 3 * 3600;   // UTC offset (seconds). Default Turkey = +3

// ---- MQTT settings ----
bool     mqttEnabled = false;
char     mqttHost[64] = "";
uint16_t mqttPort     = 1883;
char     mqttUser[48] = "";
char     mqttPass[48] = "";
bool     mqttTls      = false;
WiFiClient        netPlain;
WiFiClientSecure  netTls;
PubSubClient      mqtt;
unsigned long     lastMqttTry = 0;

// ---- Subscribed topics and their latest values ----
#define MAX_TOPICS 16
String topicName[MAX_TOPICS];     // topic name
String topicVal [MAX_TOPICS];     // latest message for that topic
int    topicCount = 0;

// ---- Convert Turkish characters to their ASCII equivalents ----
String turkishToAscii(String s) {
  struct { const char* from; char to; } map[] = {
    {"Ç",'C'}, {"ç",'c'}, {"Ğ",'G'}, {"ğ",'g'},
    {"İ",'I'}, {"ı",'i'}, {"Ö",'O'}, {"ö",'o'},
    {"Ş",'S'}, {"ş",'s'}, {"Ü",'U'}, {"ü",'u'}
  };
  for (auto &m : map) s.replace(m.from, String(m.to));
  return s;
}

// ---- Set the text that will scroll on the display ----
void setScroll(const String &msg) {
  turkishToAscii(msg).toCharArray(displayText, sizeof(displayText));
  P.displayClear();
  P.displayText(displayText, PA_LEFT, scrollSpeed, 0, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
}

// Keep feeding the animation (also called during blocking operations)
void pumpDisplay() {
  if (P.displayAnimate()) P.displayReset();
}

#define HOLD_MS 1500   // how long the clock/date stays still on screen (ms)

// Roughly estimate how many columns the text needs (to decide if it fits)
int estTextWidth(const char *s) {
  int w = 0;
  for (const char *p = s; *p; p++) {
    char c = *p;
    if (c == '.' || c == ':' || c == '\'' || c == '!' || c == '|' || c == 'i' || c == 'l') w += 3;
    else if (c == ' ') w += 4;
    else w += 6;                 // most characters ~5px + 1 space
  }
  return w > 0 ? w - 1 : 0;       // drop the trailing space
}

// Show the current displayText with the effect that fits the row type
void startScrollCurrent() {
  P.displayClear();
  uint8_t ty = playlistMode ? slides[curSlide].type : TIP_METIN;
  bool centered = (ty == TIP_SAAT || ty == TIP_TARIH);
  // If it does not fit, scroll left instead of centering (like the date on a single screen)
  if (centered && estTextWidth(displayText) > (int)P.getGraphicObject()->getColumnCount())
    centered = false;
  if (centered) {
    // Clock/date if it fits: CENTERED; drops in from the top, waits HOLD_MS, rises out.
    P.displayText(displayText, PA_CENTER, scrollSpeed, HOLD_MS, PA_SCROLL_DOWN, PA_SCROLL_UP);
  } else {
    // Text, MQTT and clock/date that does not fit: classic left-scrolling text.
    P.displayText(displayText, PA_LEFT, scrollSpeed, 0, PA_SCROLL_LEFT, PA_SCROLL_LEFT);
  }
}

// ---- Parse the playlist from its text form ----
// Format: each line "on|type|turns|from|to|text", lines separated by '\n'.
// (from/to = minutes from midnight; from==to means all day.)
// (text may contain '|'; only the first five '|' count as separators.)
void parsePlaylist(const String &data) {
  slideCount = 0;
  int start = 0;
  while (start < (int)data.length() && slideCount < MAX_SLIDES) {
    int nl = data.indexOf('\n', start);
    String line = (nl < 0) ? data.substring(start) : data.substring(start, nl);
    start = (nl < 0) ? data.length() : nl + 1;
    line.replace("\r", "");
    if (line.length() == 0) continue;
    int p1 = line.indexOf('|');
    int p2 = line.indexOf('|', p1 + 1);
    int p3 = line.indexOf('|', p2 + 1);
    int p4 = line.indexOf('|', p3 + 1);
    int p5 = line.indexOf('|', p4 + 1);
    if (p1 < 0 || p2 < 0 || p3 < 0 || p4 < 0 || p5 < 0) continue;
    Slide &s = slides[slideCount];
    s.on      = (line.substring(0, p1).toInt() != 0);
    s.type    = (uint8_t)constrain(line.substring(p1 + 1, p2).toInt(), 0, 5);
    s.turns   = (uint8_t)constrain(line.substring(p2 + 1, p3).toInt(), 1, 9);
    s.fromMin = (uint16_t)constrain(line.substring(p3 + 1, p4).toInt(), 0, 1439);
    s.toMin   = (uint16_t)constrain(line.substring(p4 + 1, p5).toInt(), 0, 1439);
    s.text    = line.substring(p5 + 1);
    slideCount++;
  }
  if (slideCount == 0) {
    slides[0].on = true; slides[0].type = TIP_METIN; slides[0].turns = 1;
    slides[0].fromMin = 0; slides[0].toMin = 0; slides[0].text = "HELLO";
    slideCount = 1;
  }
}

// ---- Migrate the previous format ("on|type|turns|text", no time window) ----
void parsePl4(const String &data) {
  slideCount = 0;
  int start = 0;
  while (start < (int)data.length() && slideCount < MAX_SLIDES) {
    int nl = data.indexOf('\n', start);
    String line = (nl < 0) ? data.substring(start) : data.substring(start, nl);
    start = (nl < 0) ? data.length() : nl + 1;
    line.replace("\r", "");
    if (line.length() == 0) continue;
    int p1 = line.indexOf('|');
    int p2 = line.indexOf('|', p1 + 1);
    int p3 = line.indexOf('|', p2 + 1);
    if (p1 < 0 || p2 < 0 || p3 < 0) continue;
    Slide &s = slides[slideCount];
    s.on      = (line.substring(0, p1).toInt() != 0);
    s.type    = (uint8_t)constrain(line.substring(p1 + 1, p2).toInt(), 0, 5);
    s.turns   = (uint8_t)constrain(line.substring(p2 + 1, p3).toInt(), 1, 9);
    s.fromMin = 0; s.toMin = 0;   // all day
    s.text    = line.substring(p3 + 1);
    slideCount++;
  }
}

// ---- Migrate the oldest format ("on|turns|text", no type/time) ----
void parseLegacy(const String &data) {
  slideCount = 0;
  int start = 0;
  while (start < (int)data.length() && slideCount < MAX_SLIDES) {
    int nl = data.indexOf('\n', start);
    String line = (nl < 0) ? data.substring(start) : data.substring(start, nl);
    start = (nl < 0) ? data.length() : nl + 1;
    line.replace("\r", "");
    if (line.length() == 0) continue;
    int p1 = line.indexOf('|');
    int p2 = line.indexOf('|', p1 + 1);
    if (p1 < 0 || p2 < 0) continue;
    Slide &s = slides[slideCount];
    s.on      = (line.substring(0, p1).toInt() != 0);
    s.type    = TIP_METIN;
    s.turns   = (uint8_t)constrain(line.substring(p1 + 1, p2).toInt(), 1, 9);
    s.fromMin = 0; s.toMin = 0;
    s.text    = line.substring(p2 + 1);
    slideCount++;
  }
}

// ---- Convert the playlist to its text form ----
String serializePlaylist() {
  String out;
  for (int i = 0; i < slideCount; i++) {
    String t = slides[i].text;
    t.replace("\r", ""); t.replace("\n", " ");
    out += String(slides[i].on ? 1 : 0) + "|" + String(slides[i].type) + "|" +
           String(slides[i].turns) + "|" + String(slides[i].fromMin) + "|" +
           String(slides[i].toMin) + "|" + t;
    if (i < slideCount - 1) out += "\n";
  }
  return out;
}

// ---- Reset per-row runtime state (RSS cache) after (re)parsing ----
void resetSlideRuntime() {
  for (int i = 0; i < slideCount; i++) { slides[i].rssCache = ""; slides[i].rssLast = 0; }
}

// ---- Topic table: read a value ----
String topicValOf(const String &name) {
  for (int i = 0; i < topicCount; i++) if (topicName[i] == name) return topicVal[i];
  return "";
}

// ---- Topic table: write a value (incoming MQTT message) ----
void setTopicVal(const String &name, const String &val) {
  for (int i = 0; i < topicCount; i++)
    if (topicName[i] == name) { topicVal[i] = val; return; }
}

// ---- Normalize an MQTT topic name: strip surrounding { } and spaces ----
String mqttTopicOf(const String &s) {
  String t = s; t.trim();
  if (t.startsWith("{") && t.endsWith("}") && t.length() >= 2) t = t.substring(1, t.length() - 1);
  t.trim();
  return t;
}

// ---- Add to the topic table (skip if present) ----
void addTopic(const String &name) {
  if (name.length() == 0) return;
  for (int i = 0; i < topicCount; i++) if (topicName[i] == name) return;
  if (topicCount < MAX_TOPICS) { topicName[topicCount] = name; topicVal[topicCount] = ""; topicCount++; }
}

// ---- Replace {topic} placeholders in the text with the latest value ----
String applyTemplate(const String &s) {
  String out; int i = 0;
  while (i < (int)s.length()) {
    int p = s.indexOf('{', i);
    if (p < 0) { out += s.substring(i); break; }
    int q = s.indexOf('}', p + 1);
    if (q < 0) { out += s.substring(i); break; }
    out += s.substring(i, p);
    String name = s.substring(p + 1, q); name.trim();
    String v = topicValOf(name);
    out += (v.length() ? v : "...");      // "..." if there is no value yet
    i = q + 1;
  }
  return out;
}

// ---- Collect all topics in the playlist (mqtt rows + {topic}) into the table ----
void rebuildTopics() {
  // keep existing values
  String oN[MAX_TOPICS], oV[MAX_TOPICS]; int oC = topicCount;
  for (int i = 0; i < oC; i++) { oN[i] = topicName[i]; oV[i] = topicVal[i]; }
  topicCount = 0;
  for (int i = 0; i < slideCount; i++) {
    // MQTT row without braces: the box is the topic directly. If it has braces the scanner below handles it.
    if (slides[i].type == TIP_MQTT && slides[i].text.indexOf('{') < 0)
      addTopic(mqttTopicOf(slides[i].text));
    // {topic} expressions inside the text
    const String &s = slides[i].text; int j = 0;
    while (true) {
      int p = s.indexOf('{', j); if (p < 0) break;
      int q = s.indexOf('}', p + 1); if (q < 0) break;
      String t = s.substring(p + 1, q); t.trim();
      addTopic(t); j = q + 1;
    }
  }
  // restore old values
  for (int i = 0; i < topicCount; i++)
    for (int k = 0; k < oC; k++) if (oN[k] == topicName[i]) { topicVal[i] = oV[k]; break; }
}

// ---- Read settings + playlist from memory ----
void loadSettings() {
  prefs.begin("disp", true);
  scrollSpeed = prefs.getUChar("speed", 50);
  intensity   = prefs.getUChar("bright", 5);
  tzOffsetSec = prefs.getInt("tz", 3 * 3600);
  mqttEnabled = prefs.getBool("mq_en", false);
  mqttPort    = prefs.getUShort("mq_port", 1883);
  mqttTls     = prefs.getBool("mq_tls", false);
  prefs.getString("mq_host", "").toCharArray(mqttHost, sizeof(mqttHost));
  prefs.getString("mq_user", "").toCharArray(mqttUser, sizeof(mqttUser));
  prefs.getString("mq_pass", "").toCharArray(mqttPass, sizeof(mqttPass));
  prefs.getString("mdns", "kayan-yazi").toCharArray(mdnsName, sizeof(mdnsName));
  prefs.getString("wpass", "12345678").toCharArray(webPass, sizeof(webPass));
  String pl2  = prefs.getString("pl2", "");     // newest format (with time window)
  String pl   = prefs.getString("pl", "");      // previous format (with type)
  String old  = prefs.getString("list", "");    // oldest format (no type)
  prefs.end();
  if (pl2.length() > 0)       parsePlaylist(pl2);
  else if (pl.length() > 0)   parsePl4(pl);      // keep records, add all-day window
  else if (old.length() > 0)  parseLegacy(old);
  else                        parsePlaylist("");
  resetSlideRuntime();
  rebuildTopics();
}

// ---- Write settings + playlist to memory ----
void saveSettings() {
  prefs.begin("disp", false);
  prefs.putUChar("speed", scrollSpeed);
  prefs.putUChar("bright", intensity);
  prefs.putInt("tz", tzOffsetSec);
  prefs.putBool("mq_en", mqttEnabled);
  prefs.putUShort("mq_port", mqttPort);
  prefs.putBool("mq_tls", mqttTls);
  prefs.putString("mq_host", mqttHost);
  prefs.putString("mq_user", mqttUser);
  prefs.putString("mq_pass", mqttPass);
  prefs.putString("mdns", mdnsName);
  prefs.putString("wpass", webPass);
  prefs.putString("pl2", serializePlaylist());
  prefs.end();
}

// ---- (Re)apply the NTP time sync with the saved UTC offset ----
void applyTimezone() {
  configTime(tzOffsetSec, 0, "pool.ntp.org", "time.google.com", "time.cloudflare.com");
}

// ---- Map a Unicode codepoint to an ASCII equivalent (or drop it) ----
String cpToAscii(long cp) {
  switch (cp) {
    case 39: case 8216: case 8217: return "'";
    case 34: case 8220: case 8221: return "\"";
    case 8211: case 8212: return "-";
    case 8230: return "...";
    case 160:  return " ";
    case 38: return "&"; case 60: return "<"; case 62: return ">";
  }
  if (cp >= 32 && cp < 127) return String((char)cp);
  return "";   // non-ASCII -> drop
}

// ---- Decode all numeric HTML entities: &#NN; and &#xHH; ----
String decodeNumericEntities(const String &s) {
  String out; int i = 0;
  while (i < (int)s.length()) {
    int amp = s.indexOf("&#", i);
    if (amp < 0) { out += s.substring(i); break; }
    out += s.substring(i, amp);
    int j = amp + 2;
    bool hex = (j < (int)s.length() && (s[j] == 'x' || s[j] == 'X'));
    if (hex) j++;
    int start = j;
    while (j < (int)s.length() && s[j] != ';' && (j - start) < 8) j++;
    if (j < (int)s.length() && s[j] == ';' && j > start) {
      String num = s.substring(start, j);
      long cp = hex ? strtol(num.c_str(), nullptr, 16) : num.toInt();
      out += cpToAscii(cp);
      i = j + 1;
    } else {
      out += "&#"; i = amp + 2;   // not a valid entity, keep literally
    }
  }
  return out;
}

// ---- Clean a raw title: strip CDATA, decode entities, ASCII-ify typography ----
String cleanTitle(String t) {
  t.replace("<![CDATA[", ""); t.replace("]]>", "");

  // Smart punctuation -> ASCII (raw UTF-8 bytes)
  t.replace("\xE2\x80\x99", "'");  t.replace("\xE2\x80\x98", "'");   // ' '
  t.replace("\xE2\x80\x9C", "\""); t.replace("\xE2\x80\x9D", "\"");  // " "
  t.replace("\xE2\x80\x93", "-");  t.replace("\xE2\x80\x94", "-");   // - -
  t.replace("\xE2\x80\xA6", "..."); t.replace("\xC2\xA0", " ");      // ...  nbsp

  // Smart punctuation -> ASCII (named entities)
  t.replace("&rsquo;", "'"); t.replace("&lsquo;", "'");
  t.replace("&rdquo;", "\""); t.replace("&ldquo;", "\"");
  t.replace("&ndash;", "-"); t.replace("&mdash;", "-");
  t.replace("&hellip;", "..."); t.replace("&nbsp;", " ");

  // All numeric entities: &#39; &#039; &#8217; &#x2019; ... (handles every variant)
  t = decodeNumericEntities(t);

  // Basic named entities (decode &amp; last so it doesn't create new entities)
  t.replace("&quot;", "\""); t.replace("&apos;", "'");
  t.replace("&lt;", "<"); t.replace("&gt;", ">"); t.replace("&amp;", "&");

  // Windows-1252 single-byte smart punctuation (some feeds mislabel encoding)
  t.replace("\x92", "'");  t.replace("\x91", "'");
  t.replace("\x93", "\""); t.replace("\x94", "\"");
  t.replace("\x96", "-");  t.replace("\x97", "-");
  t.replace("\x85", "..."); t.replace("\xA0", " ");

  // Convert Turkish letters to ASCII while we still have the multi-byte chars
  t = turkishToAscii(t);

  // Final safety net: drop any remaining non-ASCII / control byte so the
  // display (ASCII-only font) never shows garbage.
  String out; out.reserve(t.length());
  for (unsigned int k = 0; k < t.length(); k++) {
    unsigned char c = (unsigned char)t[k];
    if (c >= 32 && c < 127) out += (char)c;
  }
  out.trim();
  return out;
}

// ---- Stream the response and collect up to 'limit' item/entry titles ----
// Reads char by char and stops as soon as it has enough titles, so it never
// buffers the (possibly huge) full feed. Skips the channel/feed title by only
// collecting after the first <item>/<entry>.
String streamTitles(WiFiClient *st, HTTPClient &http, int limit) {
  String result; int count = 0;
  String tail;            // rolling lowercased tail to detect tags
  bool started = false;   // have we passed the first <item>/<entry>?
  int  mode = 0;          // 0=scanning, 1=inside <title ...> (skip to '>'), 2=capturing
  String cur;
  unsigned long t0 = millis(), last = millis();
  while (count < limit && millis() - t0 < 9000) {
    int n = st->available();
    if (n <= 0) {
      if (!http.connected() && millis() - last > 250) break;
      delay(5);
      continue;
    }
    last = millis();
    while (n-- > 0 && count < limit) {
      char c = (char)st->read();
      char lc = (c >= 'A' && c <= 'Z') ? c + 32 : c;
      tail += lc; if (tail.length() > 10) tail.remove(0, tail.length() - 10);

      if (mode == 2) {                          // capturing title text
        cur += c;
        if (cur.endsWith("</title>")) {
          String t = cleanTitle(cur.substring(0, cur.length() - 8));
          if (t.length()) { if (result.length()) result += "   *   "; result += t; count++; }
          mode = 0; cur = "";
        } else if (cur.length() > 500) { mode = 0; cur = ""; }   // safety
      } else if (mode == 1) {                   // inside <title ...>, skip to '>'
        if (c == '>') { mode = 2; cur = ""; }
      } else {                                  // scanning
        if (!started) {
          if (tail.endsWith("<item") || tail.endsWith("<entry")) started = true;
        } else if (tail.endsWith("<title")) {
          mode = 1;
        }
      }
    }
  }
  return result;
}

// ---- Fetch an RSS feed and cache the headlines into the slide ----
// Follows redirects manually so http<->https hops pick the right client each hop.
void fetchRSS(int i) {
  String url = slides[i].text; url.trim();
  slides[i].rssLast = millis();
  if (url.length() == 0) { slides[i].rssCache = "(no RSS URL)"; return; }

  for (int hop = 0; hop < 5; hop++) {
    HTTPClient http;
    WiFiClientSecure cs; cs.setInsecure();   // skip certificate validation
    WiFiClient cp;
    bool https = url.startsWith("https");
    bool ok = https ? http.begin(cs, url) : http.begin(cp, url);
    if (!ok) { if (!slides[i].rssCache.length()) slides[i].rssCache = "(RSS connect error)"; return; }
    http.setUserAgent("kayan-yazi/1.0");
    http.setTimeout(12000);
    http.setConnectTimeout(10000);
    const char *hk[] = { "Location" };
    http.collectHeaders(hk, 1);

    Serial.print("RSS GET (heap "); Serial.print(ESP.getFreeHeap());
    Serial.print("): "); Serial.println(url);
    int code = http.GET();
    if (code <= 0) {                    // transient error (e.g. -11 read timeout): retry once
      Serial.print("RSS GET error "); Serial.print(code); Serial.println(", retrying...");
      http.end();
      delay(600);
      bool ok2 = https ? http.begin(cs, url) : http.begin(cp, url);
      if (ok2) {
        http.setUserAgent("kayan-yazi/1.0");
        http.setTimeout(12000);
        http.setConnectTimeout(10000);
        http.collectHeaders(hk, 1);
        code = http.GET();
      }
    }
    Serial.print("RSS code: "); Serial.println(code);

    if (code == 301 || code == 302 || code == 303 || code == 307 || code == 308) {
      String loc = http.header("Location"); loc.trim();
      http.end();
      if (loc.startsWith("/")) {            // relative redirect -> keep scheme+host
        int s = url.indexOf("://"); int h = (s > 0) ? url.indexOf('/', s + 3) : -1;
        url = (h > 0) ? url.substring(0, h) + loc : loc;
      } else if (loc.length()) {
        url = loc;                           // absolute redirect
      } else {
        if (!slides[i].rssCache.length()) slides[i].rssCache = "(RSS redirect, no location)";
        return;
      }
      continue;                              // try again with the new URL
    }

    if (code != 200) {
      http.end();
      if (!slides[i].rssCache.length()) slides[i].rssCache = "(RSS http " + String(code) + ")";
      return;
    }

    // 200 OK: stream out just the headlines (the full feed can be huge because
    // each item may carry the whole article body — we never buffer all of it).
    int limit = constrain(slides[i].turns, 1, 9);
    String titles = streamTitles(http.getStreamPtr(), http, limit);
    http.end();
    slides[i].rssCache = titles.length() ? turkishToAscii(titles) : "(RSS: no headlines)";
    return;
  }

  if (!slides[i].rssCache.length()) slides[i].rssCache = "(RSS too many redirects)";
}

// ---- Refresh the RSS cache if empty or stale (called at slide transitions) ----
void rssEnsure(int i) {
  if (slides[i].rssCache.length() == 0 ||
      millis() - slides[i].rssLast > RSS_REFRESH_MS) {
    fetchRSS(i);
  }
}

// ---- Build the text to show for a row (weather/mqtt added here later) ----
String buildSlideText(int i) {
  uint8_t ty = slides[i].type;
  if (ty == TIP_SAAT || ty == TIP_TARIH) {
    struct tm t;
    if (!getLocalTime(&t, 50)) {              // if the time hasn't come from NTP yet
      return (ty == TIP_SAAT) ? "--.--" : "--.--.----";
    }
    char buf[24];
    strftime(buf, sizeof(buf), (ty == TIP_SAAT) ? "%H.%M" : "%d.%m.%y", &t);  // date: DD.MM.YY
    return String(buf);
  }
  if (ty == TIP_RSS) {
    return slides[i].rssCache.length() ? slides[i].rssCache : "(RSS loading...)";
  }
  const String &txt = slides[i].text;
  bool hasTpl = (txt.indexOf('{') >= 0 && txt.indexOf('}') > txt.indexOf('{'));
  // If it contains {topic}, apply the template REGARDLESS OF TYPE
  if (hasTpl) return applyTemplate(txt);
  // MQTT row without braces: the box is the topic name directly, show the raw value
  if (ty == TIP_MQTT) {
    String v = topicValOf(mqttTopicOf(txt));
    return v.length() ? v : "(waiting)";
  }
  return txt;                                  // plain text
}

// ---- Current local time in minutes from midnight, or -1 if not synced ----
int timeNowMin() {
  struct tm t;
  if (!getLocalTime(&t, 10)) return -1;
  return t.tm_hour * 60 + t.tm_min;
}

// ---- Is this row active right now (within its time window)? ----
bool slideActiveNow(int i) {
  uint16_t f = slides[i].fromMin, to = slides[i].toMin;
  if (f == to) return true;          // all day (no window)
  int now = timeNowMin();
  if (now < 0) return true;          // no clock yet -> ignore windows (don't go blank)
  if (f < to) return (now >= f && now < to);
  return (now >= f || now < to);     // window that wraps past midnight (e.g. 22:00-06:00)
}

// ---- Is this row eligible to be shown now (enabled + within window)? ----
bool slideEligible(int i) {
  return slides[i].on && slideActiveNow(i);
}

// ---- Move to the next ELIGIBLE row and start scrolling ----
void advanceSlide() {
  if (slideCount == 0) return;
  int next = -1;
  for (int k = 1; k <= slideCount; k++) {
    int idx = (curSlide + k) % slideCount;
    if (slideEligible(idx)) { next = idx; break; }
  }
  if (next < 0) {                    // nothing is active for the current time
    noActive = true;
    lastRecheck = millis();
    P.displayClear();
    return;
  }
  noActive = false;
  curSlide = next;
  curTurns = 0;
  if (slides[curSlide].type == TIP_PACMAN) { startPacman(); return; }
  if (slides[curSlide].type == TIP_RSS) rssEnsure(curSlide);   // refresh feed if stale
  turkishToAscii(buildSlideText(curSlide)).toCharArray(displayText, sizeof(displayText));
  startScrollCurrent();
}

// ---- Start the playlist from the beginning ----
void startPlaylist() {
  playlistMode = true;
  noActive = false;
  curSlide = slideCount - 1;         // so advanceSlide picks the first eligible row
  advanceSlide();
}

// ---- Called from loop: advances to the next row after counting turns ----
void runPlaylist() {
  if (noActive) {                    // nothing scheduled now: re-check every few seconds
    if (millis() - lastRecheck > 4000) { lastRecheck = millis(); advanceSlide(); }
    return;
  }
  if (slides[curSlide].type == TIP_PACMAN) { runPacman(); return; }
  if (P.displayAnimate()) {          // one full turn finished
    curTurns++;
    // RSS: 'turns' is the headline count, so scroll the combined text once
    uint8_t target = (slides[curSlide].type == TIP_RSS) ? 1 : slides[curSlide].turns;
    if (curTurns >= target) advanceSlide();
    else P.displayReset();           // scroll the same row again
  }
}

// ====================== PACMAN ANIMATION ======================

// Physical column mapping (to flip the direction if needed)
static inline int pacMap(int logical, int W) {
  return PAC_FROM_RIGHT ? logical : (W - 1 - logical);
}

// Start PacMan from the beginning (enters from off the right edge)
void startPacman() {
  MD_MAX72XX *mx = P.getGraphicObject();
  pacX = mx->getColumnCount();   // off the right edge of the screen
  pacMouth = true;
  pacStep = 0;
  pacLast = millis();
  mx->clear();
}

// Each frame: draw the dots, draw pacman, advance left
void runPacman() {
  if (millis() - pacLast < scrollSpeed) return;   // speed = global speed slider
  pacLast = millis();

  MD_MAX72XX *mx = P.getGraphicObject();
  int W = mx->getColumnCount();
  mx->control(MD_MAX72XX::UPDATE, MD_MAX72XX::OFF);
  mx->clear();

  // Dots not yet eaten (those still to the left of pacman)
  for (int dx = PAC_DOT_START; dx < W; dx += PAC_DOT_GAP)
    if (dx < pacX) mx->setPoint(PAC_ROW, pacMap(dx, W), true);

  // PacMan
  const uint8_t *fr = pacMouth ? PAC_OPEN : PAC_CLOSED;
  for (int r = 0; r < 8; r++)
    for (int c = 0; c < 8; c++)
      if (fr[r] & (0x80 >> c)) {
        int col = pacX + c;
        if (col >= 0 && col < W) mx->setPoint(r, pacMap(col, W), true);
      }

  mx->control(MD_MAX72XX::UPDATE, MD_MAX72XX::ON);   // push to display

  // Advance: one column left, toggle the mouth every 3 columns
  pacX--;
  if (++pacStep % 3 == 0) pacMouth = !pacMouth;

  if (pacX <= -8) {                  // fully off the screen = 1 turn
    curTurns++;
    if (curTurns >= slides[curSlide].turns) advanceSlide();
    else startPacman();              // again
  }
}

// ====================== MQTT ======================

// Convert a PubSubClient state code to readable text
String mqttStateStr(int s) {
  switch (s) {
    case -4: return "timeout";
    case -3: return "connection lost";
    case -2: return "connection failed (address/port?)";
    case -1: return "disconnected";
    case  0: return "connected";
    case  1: return "protocol error";
    case  2: return "client id rejected";
    case  3: return "broker not ready";
    case  4: return "wrong username/password";
    case  5: return "unauthorized";
    default: return "unknown (" + String(s) + ")";
  }
}

// Write the incoming message into the matching topic table entry
void mqttCallback(char* topic, byte* payload, unsigned int len) {
  String msg; msg.reserve(len);
  for (unsigned int k = 0; k < len; k++) msg += (char)payload[k];
  Serial.print("MQTT msg ["); Serial.print(topic); Serial.print("] = "); Serial.println(msg);
  setTopicVal(String(topic), msg);
}

// Subscribe to all topics in the table
void mqttSubscribeAll() {
  for (int i = 0; i < topicCount; i++)
    if (topicName[i].length()) {
      bool ok = mqtt.subscribe(topicName[i].c_str());
      Serial.print("MQTT subscribe: "); Serial.print(topicName[i]);
      Serial.println(ok ? " (OK)" : " (ERROR)");
    }
}

// If not connected, periodically try to (re)connect — without blocking
void mqttEnsure() {
  if (!mqttEnabled || mqttHost[0] == 0) return;
  if (mqtt.connected()) { mqtt.loop(); return; }
  if (millis() - lastMqttTry < 3000) return;   // try once every 3 s
  lastMqttTry = millis();

  mqtt.setClient(mqttTls ? (Client&)netTls : (Client&)netPlain);
  if (mqttTls) netTls.setInsecure();           // skip certificate validation
  mqtt.setServer(mqttHost, mqttPort);
  mqtt.setCallback(mqttCallback);

  String cid = "kayanyazi-" + String((uint32_t)ESP.getEfuseMac(), HEX);
  Serial.print("MQTT connecting: "); Serial.print(mqttHost);
  Serial.print(":"); Serial.print(mqttPort);
  Serial.print(mqttTls ? " (TLS)" : " (plain)");
  Serial.print(mqttUser[0] ? " user=" : " anonymous"); Serial.println(mqttUser[0] ? mqttUser : "");
  bool ok = (mqttUser[0] != 0)
            ? mqtt.connect(cid.c_str(), mqttUser, mqttPass)
            : mqtt.connect(cid.c_str());
  if (ok) {
    Serial.println("MQTT connected.");
    mqttSubscribeAll();
  } else {
    Serial.print("MQTT failed: "); Serial.println(mqttStateStr(mqtt.state()));
  }
}

// ====================== WEB PAGES ======================

// Setup (AP) mode page — pick network, enter password, save
const char SETUP_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html><html lang="en"><head>
<meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Scrolling Text Setup</title>
<style>
 *{box-sizing:border-box}
 body{font-family:system-ui,Arial,sans-serif;background:#0b0f1a;color:#e8eaf0;margin:0;padding:24px;display:flex;justify-content:center}
 .card{width:100%;max-width:440px;background:#151c2e;border-radius:16px;padding:24px;box-shadow:0 10px 30px rgba(0,0,0,.4)}
 h1{font-size:20px;margin:0 0 4px} p.sub{margin:0 0 18px;color:#8a93a8;font-size:13px}
 label{display:block;font-size:13px;margin:14px 0 6px;color:#aeb6c9}
 input{width:100%;padding:12px 14px;border-radius:10px;border:1px solid #2a344d;background:#0e1424;color:#fff;font-size:16px}
 .nets{margin:6px 0 0;border:1px solid #2a344d;border-radius:10px;overflow:hidden}
 .net{padding:11px 14px;cursor:pointer;border-bottom:1px solid #1d2740;display:flex;justify-content:space-between;align-items:center;font-size:15px}
 .net:last-child{border-bottom:0} .net:active{background:#1d2740} .net .sig{color:#6ee7b7;font-size:12px}
 button{width:100%;margin-top:20px;padding:14px;border:0;border-radius:10px;background:#4f7cff;color:#fff;font-size:16px;font-weight:600;cursor:pointer}
 .ghost{background:#22304e;margin-top:10px}
 .status{margin-top:14px;text-align:center;font-size:13px;min-height:18px;color:#6ee7b7}
</style></head><body>
<div class="card">
 <h1>Scrolling Text Setup</h1>
 <p class="sub">Select your home WiFi, enter the password and save.</p>
 <label>Found networks <span id="scanst" style="color:#8a93a8"></span></label>
 <div class="nets" id="nets"></div>
 <button class="ghost" onclick="scan()">Scan again</button>
 <label for="ssid">Network name (SSID)</label>
 <input type="text" id="ssid" placeholder="Your network name">
 <label for="pass">Password</label>
 <input type="password" id="pass" placeholder="WiFi password">
 <button onclick="save()">Save & connect</button>
 <div class="status" id="st"></div>
</div>
<script>
 async function scan(){
   const st=document.getElementById('scanst'); st.textContent='(scanning...)';
   try{
     const r=await fetch('/scan'); const list=await r.json();
     const box=document.getElementById('nets'); box.innerHTML='';
     if(!list.length){box.innerHTML='<div class="net">No network found</div>';}
     list.forEach(n=>{
       const d=document.createElement('div'); d.className='net';
       d.innerHTML='<span>'+n.ssid+'</span><span class="sig">'+(n.lock?'🔒 ':'')+n.rssi+' dBm</span>';
       d.onclick=()=>{document.getElementById('ssid').value=n.ssid;document.getElementById('pass').focus();};
       box.appendChild(d);
     });
     st.textContent='';
   }catch(e){st.textContent='(scan error)';}
 }
 async function save(){
   const ssid=document.getElementById('ssid').value.trim();
   const pass=document.getElementById('pass').value;
   const st=document.getElementById('st');
   if(!ssid){st.textContent='Select or type a network first';return;}
   st.textContent='Saving, device is connecting...';
   try{
     await fetch('/save?ssid='+encodeURIComponent(ssid)+'&pass='+encodeURIComponent(pass));
     st.textContent='Saved! Device is restarting. Check the display; the IP address will appear there.';
   }catch(e){st.textContent='The device may be restarting. Check the IP address on the display.';}
 }
 scan();
</script></body></html>
)HTML";

// Running (STA) mode page — playlist + speed/brightness + Forget WiFi
const char CONTROL_HTML[] PROGMEM = R"HTML(
<!DOCTYPE html><html lang="en"><head>
<meta charset="UTF-8"><meta name="viewport" content="width=device-width, initial-scale=1">
<title>Scrolling Text</title>
<style>
 *{box-sizing:border-box}
 body{font-family:system-ui,Arial,sans-serif;background:#0b0f1a;color:#e8eaf0;margin:0;padding:24px;display:flex;justify-content:center}
 .card{width:100%;max-width:480px;background:#151c2e;border-radius:16px;padding:24px;box-shadow:0 10px 30px rgba(0,0,0,.4)}
 h1{font-size:20px;margin:0 0 4px} p.sub{margin:0 0 16px;color:#8a93a8;font-size:13px}
 .ipbox{background:#0e1424;border:1px solid #2a344d;border-radius:10px;padding:10px 14px;font-size:13px;color:#6ee7b7;margin-bottom:6px}
 label{display:block;font-size:13px;margin:16px 0 6px;color:#aeb6c9}
 input[type=text],input[type=password]{width:100%;padding:11px 12px;border-radius:9px;border:1px solid #2a344d;background:#0e1424;color:#fff;font-size:16px}
 input[type=number]{width:54px;padding:11px 6px;border-radius:9px;border:1px solid #2a344d;background:#0e1424;color:#fff;font-size:15px;text-align:center}
 input[type=range]{width:100%}
 .row{display:flex;justify-content:space-between;align-items:center}
 .val{font-variant-numeric:tabular-nums;color:#6ee7b7;font-size:13px}
 button{width:100%;margin-top:22px;padding:14px;border:0;border-radius:10px;background:#4f7cff;color:#fff;font-size:16px;font-weight:600;cursor:pointer}
 .ghost{background:#22304e;margin-top:10px;font-weight:500}
 .status{margin-top:14px;text-align:center;font-size:13px;min-height:18px;color:#6ee7b7}
 .slide{display:flex;gap:8px;align-items:center;background:#0e1424;border:1px solid #2a344d;border-radius:10px;padding:8px;margin-bottom:8px}
 .slide .grip{display:flex;flex-direction:column;gap:2px}
 .slide .grip button{margin:0;width:26px;height:20px;padding:0;font-size:12px;line-height:1;background:#22304e;border-radius:6px}
 .slide .mid{flex:1;min-width:0}
 .slide .meta{display:flex;align-items:center;gap:6px;margin-top:6px;font-size:12px;color:#8a93a8}
 .slide input[type=time]{width:auto;padding:6px 6px;border-radius:7px;border:1px solid #2a344d;background:#0e1424;color:#fff;font-size:13px}
 .slide select.ty{width:100%;padding:9px 8px;border-radius:9px;border:1px solid #2a344d;background:#0e1424;color:#fff;font-size:14px;margin-bottom:6px}
 select#tz{width:100%;padding:12px 12px;border-radius:10px;border:1px solid #2a344d;background:#0e1424;color:#fff;font-size:16px}
 .slide .del{width:32px;height:32px;padding:0;background:#3a2030;color:#ff9aa6;border-radius:8px;margin:0;font-size:16px}
 .addbtn{background:#22304e;margin-top:4px}
 .sec{font-size:13px;color:#aeb6c9;margin:18px 0 8px;font-weight:600}
 .chk{width:18px;height:18px}
</style></head><body>
<div class="card">
 <h1>Scrolling Text Control</h1>
 <p class="sub">Shows rows in order. Add, reorder, save.</p>
 <div class="ipbox">Device IP address: <b>__IP__</b></div>

 <div class="sec">Playlist</div>
 <div id="slides"></div>
 <button class="addbtn" onclick="addRow('',1,true,0,0,0)">+ Add row</button>

 <label for="spd">Speed <span class="val" id="spdv"></span></label>
 <div class="row" style="font-size:12px;color:#8a93a8;"><span>Fast</span><span>Slow</span></div>
 <input type="range" id="spd" min="10" max="150" value="50">
 <label for="brt">Brightness <span class="val" id="brtv"></span></label>
 <div class="row" style="font-size:12px;color:#8a93a8;"><span>Dim</span><span>Bright</span></div>
 <input type="range" id="brt" min="0" max="15" value="5">

 <label for="tz">Time zone (for clock/date rows)</label>
 <select id="tz"></select>

 <label for="dname">Device name (opens as name.local)</label>
 <input type="text" id="dname" maxlength="31" placeholder="kayan-yazi">
 <p class="sub" style="margin-top:6px">Give each device a unique name if you have more than one (e.g. living-room &rarr; living-room.local). Only letters, numbers and '-'.</p>

 <div class="sec">MQTT (Home Assistant)</div>
 <label style="display:flex;align-items:center;gap:8px;margin-top:4px"><input type="checkbox" id="mq_en" class="chk"> Use MQTT</label>
 <label for="mq_host">Broker address (Home Assistant IP)</label>
 <input type="text" id="mq_host" placeholder="192.168.1.10">
 <div class="row" style="gap:10px">
   <div style="flex:1"><label for="mq_user">Username</label><input type="text" id="mq_user" placeholder="mqtt_user"></div>
   <div style="width:96px"><label for="mq_port">Port</label><input type="text" id="mq_port" value="1883"></div>
 </div>
 <label for="mq_pass">Password</label>
 <input type="text" id="mq_pass" placeholder="mqtt password">
 <label style="display:flex;align-items:center;gap:8px;margin-top:10px"><input type="checkbox" id="mq_tls" class="chk"> Use TLS (port is usually 8883)</label>
 <div id="mqst" class="ipbox" style="margin-top:10px">MQTT status: unknown</div>
 <div id="mqtopics" class="ipbox" style="margin-top:6px;color:#aeb6c9">Topics: -</div>
 <p class="sub" style="margin-top:8px">Two ways: (1) Set the row type to <b>MQTT</b> and type the topic in the box (e.g. <b>home/livingroom/temp</b>) &rarr; the latest message scrolls. (2) In a <b>Text</b> row, embed a topic in curly braces: <b>USD: {homeassistant/kapalicarsi/usd-satis} TL</b> &rarr; {...} is replaced with the latest value. You can use multiple {topic}s.</p>

 <div class="sec">Security</div>
 <label for="wpass">New web password (leave blank to keep)</label>
 <input type="password" id="wpass" maxlength="31" placeholder="username is 'admin'">

 <button onclick="save()">Save & apply</button>
 <button class="ghost" onclick="forget()">Forget WiFi (re-setup)</button>
 <button class="ghost" onclick="factory()">Factory reset (erase everything)</button>
 <div class="status" id="st"></div>
</div>
<script>
 const spd=document.getElementById('spd'),spdv=document.getElementById('spdv');
 const brt=document.getElementById('brt'),brtv=document.getElementById('brtv');
 const tz=document.getElementById('tz');
 const $=id=>document.getElementById(id);
 const mq_en=$('mq_en'),mq_host=$('mq_host'),mq_port=$('mq_port'),mq_user=$('mq_user'),mq_pass=$('mq_pass'),mq_tls=$('mq_tls');
 const dname=$('dname'); const wpass=$('wpass');
 const updS=()=>spdv.textContent=spd.value+' ms'; spd.addEventListener('input',updS);
 const updB=()=>brtv.textContent=brt.value+' / 15'; brt.addEventListener('input',updB);
 const box=document.getElementById('slides');

 // UTC offset options [seconds, label]
 const TZL=[[-43200,'UTC-12:00'],[-39600,'UTC-11:00'],[-36000,'UTC-10:00'],[-34200,'UTC-09:30'],
  [-32400,'UTC-09:00'],[-28800,'UTC-08:00'],[-25200,'UTC-07:00'],[-21600,'UTC-06:00'],
  [-18000,'UTC-05:00'],[-14400,'UTC-04:00'],[-12600,'UTC-03:30'],[-10800,'UTC-03:00'],
  [-7200,'UTC-02:00'],[-3600,'UTC-01:00'],[0,'UTC+00:00'],[3600,'UTC+01:00'],[7200,'UTC+02:00'],
  [10800,'UTC+03:00 (Turkey)'],[12600,'UTC+03:30'],[14400,'UTC+04:00'],[16200,'UTC+04:30'],
  [18000,'UTC+05:00'],[19800,'UTC+05:30'],[20700,'UTC+05:45'],[21600,'UTC+06:00'],[23400,'UTC+06:30'],
  [25200,'UTC+07:00'],[28800,'UTC+08:00'],[31500,'UTC+08:45'],[32400,'UTC+09:00'],[34200,'UTC+09:30'],
  [36000,'UTC+10:00'],[37800,'UTC+10:30'],[39600,'UTC+11:00'],[43200,'UTC+12:00'],[45900,'UTC+12:45'],
  [46800,'UTC+13:00'],[50400,'UTC+14:00']];
 TZL.forEach(([s,l])=>{const o=document.createElement('option');o.value=s;o.textContent=l;tz.appendChild(o);});

 const m2t=m=>{m=m||0;return ('0'+(m/60|0)).slice(-2)+':'+('0'+(m%60)).slice(-2);};
 const t2m=s=>{const a=(s||'').split(':');return a.length===2?(parseInt(a[0])*60+parseInt(a[1])):0;};
 function addRow(text,turns,on,type,from,to){
   from=from||0; to=to||0;
   const allday=(from===to);
   const d=document.createElement('div'); d.className='slide';
   d.innerHTML=
     '<div class="grip"><button onclick="mv(this,-1)">▲</button><button onclick="mv(this,1)">▼</button></div>'+
     '<div class="mid">'+
       '<select class="ty" onchange="tyc(this)"><option value="0">Text</option><option value="1">Clock (14.30)</option><option value="2">Date (01.12.26)</option><option value="3">MQTT (topic)</option><option value="4">PacMan 🟡</option><option value="5">RSS feed</option></select>'+
       '<input type="text" class="t" maxlength="200" placeholder="Text...">'+
       '<div class="meta"><input type="checkbox" class="on chk"> On'+
       '<span class="lbl" style="margin-left:auto">Loops</span><input type="number" class="tr" min="1" max="9"></div>'+
       '<div class="meta"><input type="checkbox" class="ad chk" onchange="adc(this)"> All day'+
       '<span class="tw" style="margin-left:auto;align-items:center;gap:4px">'+
         '<input type="time" class="tf"> – <input type="time" class="tt"></span></div></div>'+
     '<button class="del" onclick="this.closest(\'.slide\').remove()">✕</button>';
   d.querySelector('.t').value=text||'';
   d.querySelector('.tr').value=turns||1;
   d.querySelector('.on').checked=on!==false;
   d.querySelector('.ty').value=String(type||0);
   d.querySelector('.ad').checked=allday;
   d.querySelector('.tf').value=m2t(from);
   d.querySelector('.tt').value=m2t(to||from);
   box.appendChild(d);
   tyc(d.querySelector('.ty'));
   adc(d.querySelector('.ad'));
 }
 function tyc(sel){
   const sl=sel.closest('.slide');
   const t=sl.querySelector('.t'); const lbl=sl.querySelector('.lbl');
   lbl.textContent=(sel.value==='5')?'Headlines':'Loops';
   if(sel.value==='0'){ t.disabled=false; t.placeholder='Text...'; }
   else if(sel.value==='3'){ t.disabled=false; t.placeholder='Topic: home/livingroom/temp'; }
   else if(sel.value==='5'){ t.disabled=false; t.placeholder='RSS URL: https://...'; }
   else if(sel.value==='4'){ t.disabled=true; t.value=''; t.placeholder='(PacMan animation)'; }
   else { t.disabled=true; t.value=''; t.placeholder=(sel.value==='1'?'(clock auto)':'(date auto)'); }
 }
 function adc(chk){
   const tw=chk.closest('.slide').querySelector('.tw');
   tw.style.display=chk.checked?'none':'flex';
 }
 function mv(btn,dir){
   const row=btn.closest('.slide');
   if(dir<0&&row.previousElementSibling) box.insertBefore(row,row.previousElementSibling);
   if(dir>0&&row.nextElementSibling) box.insertBefore(row.nextElementSibling,row);
 }
 async function load(){
   try{
     const r=await fetch('/list'); const j=await r.json();
     spd.value=j.speed; brt.value=j.bright; tz.value=j.tz; dname.value=j.name||''; updS(); updB();
     if(j.mq){
       mq_en.checked=j.mq.en; mq_host.value=j.mq.host||''; mq_port.value=j.mq.port||1883;
       mq_user.value=j.mq.user||''; mq_pass.value=j.mq.pass||''; mq_tls.checked=j.mq.tls;
       const SM={'-4':'timeout','-3':'connection lost','-2':'cannot connect (address/port?)','-1':'off','0':'CONNECTED','1':'protocol error','2':'client id rejected','3':'broker not ready','4':'wrong user/password','5':'unauthorized'};
       const mqst=$('mqst');
       if(!j.mq.en) mqst.textContent='MQTT status: off (check the box and save)';
       else if(j.mq.con) mqst.textContent='MQTT status: CONNECTED ✓';
       else mqst.textContent='MQTT status: '+(SM[String(j.mq.state)]||('code '+j.mq.state));
     }
     const esc=x=>String(x).replace(/[&<>]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;'}[c]));
     const td=$('mqtopics');
     if(j.topics&&j.topics.length)
       td.innerHTML='Topics:'+j.topics.map(t=>'<div>• '+esc(t.n)+' = <b>'+(t.v?esc(t.v):'(no message yet)')+'</b></div>').join('');
     else td.textContent='No subscribed topics (add {topic} to a row)';
     box.innerHTML='';
     (j.slides||[]).forEach(s=>addRow(s.t,s.d,s.on,s.ty,s.f,s.to));
     if(!box.children.length) addRow('HELLO',1,true,0,0,0);
   }catch(e){ addRow('HELLO',1,true,0,0,0); updS(); updB(); }
 }
 async function save(){
   const st=document.getElementById('st');
   const rows=[...box.querySelectorAll('.slide')];
   if(!rows.length){st.textContent='Add at least one row';return;}
   const lines=rows.map(r=>{
     const on=r.querySelector('.on').checked?1:0;
     const ty=r.querySelector('.ty').value;
     const tr=Math.min(9,Math.max(1,parseInt(r.querySelector('.tr').value||'1')));
     const ad=r.querySelector('.ad').checked;
     let f=0,to=0;
     if(!ad){ f=t2m(r.querySelector('.tf').value); to=t2m(r.querySelector('.tt').value); if(f===to)to=(to+1)%1440; }
     const t=r.querySelector('.t').value.replace(/[\r\n]/g,' ');
     return on+'|'+ty+'|'+tr+'|'+f+'|'+to+'|'+t;
   });
   st.textContent='Saving...';
   const mq='&mq_en='+(mq_en.checked?1:0)+'&mq_tls='+(mq_tls.checked?1:0)+
     '&mq_port='+encodeURIComponent(mq_port.value||'1883')+
     '&mq_host='+encodeURIComponent(mq_host.value.trim())+
     '&mq_user='+encodeURIComponent(mq_user.value)+
     '&mq_pass='+encodeURIComponent(mq_pass.value)+
     '&name='+encodeURIComponent(dname.value.trim())+
     (wpass.value?'&wpass='+encodeURIComponent(wpass.value):'');
   try{
     const r=await fetch('/playlist?speed='+spd.value+'&bright='+brt.value+'&tz='+tz.value+mq,
       {method:'POST',headers:{'Content-Type':'text/plain'},body:lines.join('\n')});
     st.textContent=r.ok?(wpass.value?'Saved! Password changed - re-login if asked.':'Saved! Check the display.'):'An error occurred';
     wpass.value='';
   }catch(e){st.textContent='Connection error';}
 }
 async function forget(){
   if(!confirm('Saved WiFi will be erased and the device will return to setup mode. Are you sure?'))return;
   const st=document.getElementById('st'); st.textContent='Erasing, device is restarting...';
   try{await fetch('/forget');}catch(e){}
 }
 async function factory(){
   if(!confirm('FACTORY RESET: erase everything (WiFi, playlist, settings, password)? Password returns to default 12345678.'))return;
   const st=document.getElementById('st'); st.textContent='Factory resetting, device is restarting...';
   try{await fetch('/factory');}catch(e){}
 }
 load();
</script></body></html>
)HTML";

// ====================== HANDLERS ======================

// Require HTTP Basic Auth in normal (STA) mode. In setup (AP) mode the Wi-Fi
// itself is already password protected, so we don't prompt there.
bool requireAuth() {
  if (apMode) return true;
  if (!server.authenticate(WEB_USER, webPass)) { server.requestAuthentication(); return false; }
  return true;
}

void handleRoot() {
  if (!requireAuth()) return;
  if (apMode) {
    server.send_P(200, "text/html", SETUP_HTML);
  } else {
    String page = FPSTR(CONTROL_HTML);
    page.replace("__IP__", WiFi.localIP().toString());
    server.send(200, "text/html", page);
  }
}

void handleScan() {
  if (!requireAuth()) return;
  // While the AP is up, the first scan sometimes comes back empty/failed; try a few times.
  int n = WiFi.scanNetworks(false, true);   // async=false, also show hidden networks
  for (int tries = 0; n <= 0 && tries < 3; tries++) {
    WiFi.scanDelete();
    delay(400);
    n = WiFi.scanNetworks(false, true);
  }
  if (n < 0) n = 0;   // treat error codes as an empty list
  String json = "[";
  for (int i = 0; i < n; i++) {
    if (i) json += ",";
    String ssid = WiFi.SSID(i);
    ssid.replace("\\", "\\\\");
    ssid.replace("\"", "\\\"");
    json += "{\"ssid\":\"" + ssid + "\",\"rssi\":" + WiFi.RSSI(i) +
            ",\"lock\":" + (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "false" : "true") + "}";
  }
  json += "]";
  WiFi.scanDelete();
  server.send(200, "application/json", json);
}

void handleSave() {
  if (!requireAuth()) return;
  String ssid = server.arg("ssid");
  String pass = server.arg("pass");
  if (ssid.length() == 0) { server.send(400, "text/plain", "SSID empty"); return; }
  prefs.begin("wifi", false);
  prefs.putString("ssid", ssid);
  prefs.putString("pass", pass);
  prefs.end();
  server.send(200, "text/plain", "OK");
  delay(400);
  ESP.restart();           // restart → connect to the saved network
}

// Provide the current playlist + settings as JSON (the control page loads this)
void handleList() {
  if (!requireAuth()) return;
  String json = "{\"speed\":" + String(scrollSpeed) +
                ",\"bright\":" + String(intensity) +
                ",\"tz\":" + String(tzOffsetSec) +
                ",\"name\":\"" + String(mdnsName) + "\"" + ",\"slides\":[";
  for (int i = 0; i < slideCount; i++) {
    if (i) json += ",";
    String t = slides[i].text;
    t.replace("\\", "\\\\"); t.replace("\"", "\\\"");
    t.replace("\r", ""); t.replace("\n", " ");
    json += "{\"t\":\"" + t + "\",\"ty\":" + String(slides[i].type) +
            ",\"d\":" + String(slides[i].turns) +
            ",\"f\":" + String(slides[i].fromMin) +
            ",\"to\":" + String(slides[i].toMin) +
            ",\"on\":" + (slides[i].on ? "true" : "false") + "}";
  }
  json += "]";
  // Subscribed topics + their latest values (for diagnostics)
  json += ",\"topics\":[";
  for (int i = 0; i < topicCount; i++) {
    if (i) json += ",";
    String n = topicName[i], v = topicVal[i];
    n.replace("\\", "\\\\"); n.replace("\"", "\\\"");
    v.replace("\\", "\\\\"); v.replace("\"", "\\\""); v.replace("\r", ""); v.replace("\n", " ");
    json += "{\"n\":\"" + n + "\",\"v\":\"" + v + "\"}";
  }
  json += "]";
  // MQTT settings
  String h = String(mqttHost), u = String(mqttUser), pw = String(mqttPass);
  h.replace("\\", "\\\\"); h.replace("\"", "\\\"");
  u.replace("\\", "\\\\"); u.replace("\"", "\\\"");
  pw.replace("\\", "\\\\"); pw.replace("\"", "\\\"");
  json += ",\"mq\":{\"en\":" + String(mqttEnabled ? "true" : "false") +
          ",\"host\":\"" + h + "\",\"port\":" + String(mqttPort) +
          ",\"user\":\"" + u + "\",\"pass\":\"" + pw + "\"" +
          ",\"tls\":" + String(mqttTls ? "true" : "false") +
          ",\"con\":" + String(mqtt.connected() ? "true" : "false") +
          ",\"state\":" + String(mqtt.state()) + "}}";
  server.send(200, "application/json", json);
}

// Sanitize an mDNS host name: lowercase, only a-z 0-9 and '-'
String sanitizeHost(String s) {
  s.toLowerCase();
  String o;
  for (unsigned int k = 0; k < s.length(); k++) {
    char c = s[k];
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-') o += c;
  }
  while (o.startsWith("-")) o = o.substring(1);
  while (o.endsWith("-")) o = o.substring(0, o.length() - 1);
  if (o.length() == 0) o = "kayan-yazi";
  if (o.length() > 31) o = o.substring(0, 31);
  return o;
}

// Save and apply the playlist (POST body = rows, query = speed/bright)
void handlePlaylist() {
  if (!requireAuth()) return;
  if (server.hasArg("wpass")) {            // change web password (blank = keep)
    String p = server.arg("wpass"); p.trim();
    if (p.length() > 0) p.toCharArray(webPass, sizeof(webPass));
  }
  if (server.hasArg("name")) {
    String nm = sanitizeHost(server.arg("name"));
    if (nm != mdnsName) {
      nm.toCharArray(mdnsName, sizeof(mdnsName));
      MDNS.end();                         // re-announce under the new name
      if (MDNS.begin(mdnsName)) MDNS.addService("http", "tcp", 80);
    }
  }
  if (server.hasArg("speed")) {
    scrollSpeed = (uint8_t)constrain(server.arg("speed").toInt(), 5, 250);
    P.setSpeed(scrollSpeed);
  }
  if (server.hasArg("bright")) {
    intensity = (uint8_t)constrain(server.arg("bright").toInt(), 0, 15);
    P.setIntensity(intensity);
  }
  if (server.hasArg("tz")) {
    tzOffsetSec = (int32_t)constrain(server.arg("tz").toInt(), -43200, 50400);
    applyTimezone();                    // apply the time zone immediately
  }
  // MQTT settings
  if (server.hasArg("mq_en"))   mqttEnabled = (server.arg("mq_en").toInt() != 0);
  if (server.hasArg("mq_port")) mqttPort    = (uint16_t)constrain(server.arg("mq_port").toInt(), 1, 65535);
  if (server.hasArg("mq_tls"))  mqttTls     = (server.arg("mq_tls").toInt() != 0);
  if (server.hasArg("mq_host")) server.arg("mq_host").toCharArray(mqttHost, sizeof(mqttHost));
  if (server.hasArg("mq_user")) server.arg("mq_user").toCharArray(mqttUser, sizeof(mqttUser));
  if (server.hasArg("mq_pass")) server.arg("mq_pass").toCharArray(mqttPass, sizeof(mqttPass));

  parsePlaylist(server.arg("plain"));   // rows in the POST body
  resetSlideRuntime();                  // clear RSS caches for the new rows
  rebuildTopics();                      // collect {topic} + mqtt rows into the table
  saveSettings();                       // write playlist + settings to memory
  mqtt.disconnect();                    // reconnect with the new settings/topics
  lastMqttTry = 0;
  startPlaylist();                      // play from the start
  server.send(200, "text/plain", "OK");
}

void handleForget() {
  if (!requireAuth()) return;
  prefs.begin("wifi", false);
  prefs.clear();
  prefs.end();
  server.send(200, "text/plain", "OK");
  delay(400);
  ESP.restart();
}

// Factory reset: erase EVERYTHING (Wi-Fi + all settings incl. password) and reboot
void handleFactory() {
  if (!requireAuth()) return;
  prefs.begin("disp", false); prefs.clear(); prefs.end();   // playlist, settings, password...
  prefs.begin("wifi", false); prefs.clear(); prefs.end();   // saved network
  server.send(200, "text/plain", "OK");
  delay(400);
  ESP.restart();
}

// Captive portal: in AP mode redirect every request to the setup page
void handleNotFound() {
  if (apMode) {
    server.sendHeader("Location", "http://192.168.4.1/", true);
    server.send(302, "text/plain", "");
  } else {
    server.send(404, "text/plain", "Not found");
  }
}

// ====================== MODE STARTERS ======================

void startServer() {
  server.on("/", handleRoot);
  server.on("/scan", handleScan);
  server.on("/save", handleSave);
  server.on("/list", handleList);
  server.on("/playlist", HTTP_POST, handlePlaylist);
  server.on("/forget", handleForget);
  server.on("/factory", handleFactory);
  server.onNotFound(handleNotFound);
  server.begin();
}

// Convert a WiFi status code to a readable message
String wifiReason(wl_status_t s) {
  switch (s) {
    case WL_NO_SSID_AVAIL: return "Network not found (out of range or 5GHz?)";
    case WL_CONNECT_FAILED: return "Connection refused (wrong password?)";
    case WL_CONNECTION_LOST: return "Connection lost";
    case WL_DISCONNECTED:   return "Could not connect (wrong password or no response)";
    case WL_IDLE_STATUS:    return "Waiting (timeout)";
    default:                return "Unknown error (code " + String((int)s) + ")";
  }
}

// Try to connect to the saved network; returns true on success
bool connectSTA(const String &ssid, const String &pass) {
  setScroll("Connecting: " + ssid + " ...");
  WiFi.persistent(false);
  WiFi.mode(WIFI_STA);
  WiFi.disconnect(true, true);   // clear any old/half connection state
  delay(100);
  WiFi.begin(ssid.c_str(), pass.c_str());
  unsigned long start = millis();
  while (WiFi.status() != WL_CONNECTED && millis() - start < WIFI_TIMEOUT_MS) {
    pumpDisplay();
    delay(5);
  }
  if (WiFi.status() != WL_CONNECTED) {
    // Print the reason to both serial and the display, then show it for a few seconds
    wl_status_t s = (wl_status_t)WiFi.status();
    String msg = wifiReason(s);
    Serial.print("Connection failed: "); Serial.println(msg);
    setScroll("ERROR: " + msg);
    unsigned long t = millis();
    while (millis() - t < 6000) pumpDisplay();   // wait so the message can be read
    return false;
  }
  return true;
}

// Start setup mode (AP + captive portal)
void startAP() {
  apMode = true;
  WiFi.mode(WIFI_AP_STA);                 // AP_STA = so we can scan networks while the AP is up
  WiFi.softAP(AP_SSID, AP_PASS);
  IPAddress ip = WiFi.softAPIP();         // usually 192.168.4.1
  dnsServer.start(DNS_PORT, "*", ip);     // route all DNS to us for the captive portal
  Serial.print("Setup mode. AP IP: "); Serial.println(ip);
  setScroll("SETUP >> On your phone connect to the '" + String(AP_SSID) + "' network, password: " +
            String(AP_PASS) + " >> open " + ip.toString() + " in a browser");
}

void setup() {
  Serial.begin(115200);
  pinMode(BOOT_BTN, INPUT_PULLUP);

  // Make the setup AP name unique per device (so several don't clash)
  snprintf(AP_SSID, sizeof(AP_SSID), "KAYAN-YAZI-%04X", (uint16_t)(ESP.getEfuseMac() >> 24));

  // Start the dot matrix
  P.begin();
  loadSettings();               // read the saved playlist/speed/brightness
  P.setIntensity(intensity);
  P.displayClear();
  setScroll("STARTING...");

  // If the BOOT button is held at startup → force setup mode
  bool forceSetup = (digitalRead(BOOT_BTN) == LOW);

  // Read the saved WiFi credentials
  prefs.begin("wifi", true);
  String ssid = prefs.getString("ssid", "");
  String pass = prefs.getString("pass", "");
  prefs.end();

  bool connected = false;
  if (!forceSetup && ssid.length() > 0) {
    connected = connectSTA(ssid, pass);
  }

  if (connected) {
    apMode = false;
    String ip = WiFi.localIP().toString();
    Serial.print("Connected. IP: "); Serial.println(ip);
    // Start mDNS: access via http://kayan-yazi.local
    if (MDNS.begin(mdnsName)) {
      MDNS.addService("http", "tcp", 80);
      Serial.print("mDNS ready: http://"); Serial.print(mdnsName); Serial.println(".local");
    }
    // NTP time sync (with the saved UTC offset)
    applyTimezone();
    // Show the address for a few seconds first, then start playing the playlist
    setScroll("Hello!  " + String(mdnsName) + ".local  or  IP: " + ip);
    unsigned long t = millis();
    while (millis() - t < 7000) pumpDisplay();
    P.setIntensity(intensity);
    P.setSpeed(scrollSpeed);
    startPlaylist();            // start the saved playlist
  } else {
    startAP();                  // no record / could not connect / BOOT held → setup
  }

  startServer();
}

void loop() {
  if (apMode) dnsServer.processNextRequest();
  server.handleClient();
  if (playlistMode) {
    mqttEnsure();                    // keep MQTT connected + process incoming messages
    runPlaylist();                   // STA mode: cycle the playlist
  } else {
    pumpDisplay();                   // AP/startup messages
  }
}
