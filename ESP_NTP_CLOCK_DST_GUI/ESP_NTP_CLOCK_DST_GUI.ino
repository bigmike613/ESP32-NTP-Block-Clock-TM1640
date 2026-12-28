#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <ESPmDNS.h>
#include <NetworkUdp.h>
#include <ArduinoOTA.h>
#include <TM1640.h>
#include <time.h>
#include "esp_sntp.h"
#include "esp_timer.h"

// Shown at the bottom of every web page. Change it with each release.
#define FIRMWARE_VERSION "1.2.1"

// -----------------------------------------------
// Hardware Configuration
// -----------------------------------------------
const int PIN_DIO = 12;
const int PIN_CLOCK = 13;
const int PIN_power = 14;
const int PIN_STB = 7;
const uint32_t updateinterval_Msec = 600000;       // NTP sync every 10 minutes
const uint32_t SYNC_STALE_SEC = 35 * 60;           // Alarm LED lights after ~3 missed syncs
const uint32_t IDENTIFY_MSEC = 10000;              // How long Identify shows the device ID
const uint32_t SETUP_RETRY_MSEC = 5 * 60 * 1000;   // Idle time in setup mode before retrying saved WiFi
int display_brightness = 7;  // 0-7, configurable via web GUI

// -----------------------------------------------
// AP Mode Configuration
// -----------------------------------------------
const char* AP_PASS = "clocksetup";
const byte DNS_PORT = 53;
String macSuffix = "";  // Last 4 chars of MAC address
String apSSID = "";     // Dynamic AP SSID with MAC suffix
String mdnsName = "";   // Dynamic mDNS name with MAC suffix

// -----------------------------------------------
// Timezone definitions
// -----------------------------------------------
struct TimezoneInfo {
  const char* name;
  const char* posix;  // POSIX TZ rule, including DST changes
};

// The index is saved in preferences, so keep the order and add new zones at the end
TimezoneInfo timezones[] = {
  {"Eastern",  "EST5EDT,M3.2.0,M11.1.0"},
  {"Central",  "CST6CDT,M3.2.0,M11.1.0"},
  {"Mountain", "MST7MDT,M3.2.0,M11.1.0"},
  {"Pacific",  "PST8PDT,M3.2.0,M11.1.0"},
  {"Alaska",   "AKST9AKDT,M3.2.0,M11.1.0"},
  {"Hawaii",   "HST10"},  // No DST
  {"Arizona",  "MST7"},   // No DST
  {"UTC",      "UTC0"}
};
const int NUM_TIMEZONES = sizeof(timezones) / sizeof(timezones[0]);

// -----------------------------------------------
// Global Objects
// -----------------------------------------------
TM1640 module(PIN_DIO, PIN_CLOCK, PIN_STB);

// Browsers often open a spare connection and send nothing on it. The stock server
// waits up to 5 seconds for it while real requests queue up, so drop it sooner.
class ClockWebServer : public WebServer {
public:
  using WebServer::WebServer;

  void beginFast() {
    begin();
    _server.setNoDelay(true);  // Send small packets right away
  }

  void handleClient() override {
    if (_currentClient.connected() && !_currentClient.available()) {
      if (!idle) {
        idle = true;
        idleSince = millis();
      } else if (millis() - idleSince >= IDLE_CLIENT_MSEC && _server.hasClient()) {
        _currentClient.stop();  // Someone else is waiting
      }
    } else {
      idle = false;
    }
    WebServer::handleClient();
  }

private:
  static const uint32_t IDLE_CLIENT_MSEC = 200;
  bool idle = false;
  unsigned long idleSince = 0;
};

ClockWebServer server(80);
DNSServer dnsServer;
Preferences preferences;

// -----------------------------------------------
// State Variables
// -----------------------------------------------
String wifi_ssid = "";
String wifi_pass = "";
const char* DEFAULT_NTP_SERVER = "pool.ntp.org";
String ntp_server = DEFAULT_NTP_SERVER;
char sntp_server_buf[64];             // SNTP keeps a pointer to the name, so it needs a fixed buffer
volatile uint32_t last_sync_sec = 0;  // Uptime in seconds at the last good sync, 0 = none yet
int timezone_index = 0;  // Default to Eastern
bool wifi_connected = false;
bool ap_mode = true;
bool config_saved = false;
bool has_saved_wifi = false;  // WiFi details were loaded from preferences at boot

unsigned long lastExecutedMillis_1 = 0;
unsigned long lastSetupActivity = 0;
bool identifying = false;  // Showing the device ID instead of the time
unsigned long identifyStart = 0;
int digits[] = {0, 0, 0, 0};
bool blink_on = true;

// -----------------------------------------------
// HTML Templates
// -----------------------------------------------
void sendHTML(int code, const String& html) {
  server.sendHeader("Cache-Control", "no-cache, no-store, must-revalidate");
  server.sendHeader("Pragma", "no-cache");
  server.sendHeader("Expires", "-1");
  server.sendHeader("Connection", "close");
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "*");
  server.send(code, "text/html; charset=utf-8", html);
}

void handleOptions() {
  server.sendHeader("Access-Control-Allow-Origin", "*");
  server.sendHeader("Access-Control-Allow-Methods", "GET, POST, OPTIONS");
  server.sendHeader("Access-Control-Allow-Headers", "*");
  server.send(204);
}

String getHTMLHeader(const char* title) {
  return "<!DOCTYPE html><html><head>"
         "<meta charset='UTF-8'>"
         "<meta name='viewport' content='width=device-width, initial-scale=1, user-scalable=yes'>"
         "<link rel='icon' href='data:,'>"  // Stops the browser requesting an icon
         "<title>" + String(title) + "</title>"
         "<style>"
         "body{font-family:Arial,sans-serif;margin:0;padding:20px;background:#1a1a2e;color:#eee;}"
         ".container{max-width:400px;margin:0 auto;}"
         "h1{color:#eee;text-align:center;}"
         "h2{color:#3ecf9a;border-bottom:1px solid #333;padding-bottom:10px;}"
         ".card{background:#16213e;border-radius:10px;padding:20px;margin:15px 0;box-shadow:0 4px 6px rgba(0,0,0,0.3);}"
         "label{display:block;margin:10px 0 5px;color:#aaa;}"
         "input[type=text],input[type=password],select{width:100%;padding:12px;margin:5px 0 15px;border:1px solid #333;border-radius:5px;background:#0d1b2a;color:#fff;box-sizing:border-box;font-size:16px;}"
         "input[type=submit],button{width:100%;padding:14px;background:#3ecf9a;color:#06231a;border:1px solid #3ecf9a;border-radius:5px;cursor:pointer;font-size:16px;font-weight:bold;margin:10px 0;}"
         "input[type=submit]:hover,button:hover{background:#5fdcae;}"
         "button.btn-secondary{background:transparent;color:#3ecf9a;}"
         "button.btn-secondary:hover{background:#1e3a5f;}"
         "input[type=submit].btn-danger{background:#d64545;border-color:#d64545;color:#fff;}"
         "input[type=submit].btn-danger:hover{background:#e25c5c;}"
         "input[type=range]{width:100%;accent-color:#3ecf9a;}"
         ".clock{text-align:center;}"
         ".time{font-size:56px;font-weight:bold;line-height:1.1;font-variant-numeric:tabular-nums;}"
         ".time.msg{font-size:26px;}"
         ".zone{color:#aaa;font-size:18px;margin:4px 0 14px;min-height:21px;}"
         ".badge{display:inline-block;padding:4px 12px;border:1px solid;border-radius:20px;font-size:14px;font-weight:bold;}"
         ".note{color:#aaa;font-size:14px;margin:6px 0;}"
         ".check{display:flex;align-items:center;gap:8px;margin:0 0 15px;}"
         ".reset{text-align:center;font-size:14px;}"
         ".reset a{color:#e88;}"
         ".network{padding:12px;margin:8px 0;background:#0d1b2a;border-radius:5px;cursor:pointer;border:1px solid #333;display:flex;justify-content:space-between;align-items:center;}"
         ".network:hover,.network.selected{border-color:#3ecf9a;}"
         ".network.selected{background:#14382f;}"
         ".ssid-name{flex:1;}"
         ".bars{display:inline-flex;align-items:flex-end;gap:2px;height:20px;}"
         ".bar{width:4px;border-radius:1px;}"
         ".bar.on{background:#3ecf9a;}"
         ".bar.off{background:#333;}"
         ".info .bar.off{background:#5b7694;}"
         ".info{background:#1e3a5f;padding:15px;border-radius:5px;margin:10px 0;}"
         ".info p{margin:5px 0;}"
         ".success{color:#3ecf9a;}"
         ".error{color:#ff7070;}"
         "a{color:#3ecf9a;}"
         "</style></head><body><div class='container'>";
}

// Setup page: choosing a network and showing the password
const char WIFI_SCRIPT[] = R"rawliteral(<script>
function mark(row){
  document.querySelectorAll('.network').forEach(function(n){n.classList.toggle('selected',n===row);});
}
function pick(row){
  mark(row);
  document.getElementById('ssid').value=row.dataset.ssid;
  document.getElementById('password').focus();
}
function showPassword(on){
  document.getElementById('password').type=on?'text':'password';
}
</script>)rawliteral";

// Setup page: choose the timezone matching this phone or computer, using its
// winter and summer UTC offsets. UTC is left out because privacy modes report it.
const char TIMEZONE_SCRIPT[] = R"rawliteral(<script>
(function(){
  var zones={'300,240':'Eastern','360,300':'Central','420,360':'Mountain','480,420':'Pacific',
             '540,480':'Alaska','600,600':'Hawaii','420,420':'Arizona'};
  var year=new Date().getFullYear();
  var name=zones[new Date(year,0,1).getTimezoneOffset()+','+new Date(year,6,1).getTimezoneOffset()];
  var list=document.getElementById('timezone'), note=document.getElementById('tznote');
  for(var i=0;i<list.options.length;i++){
    if(list.options[i].text===name){
      list.selectedIndex=i;
      note.textContent='Chosen to match this device. Change it if the clock is somewhere else.';
      return;
    }
  }
  note.textContent='Could not match this device\u2019s timezone. Please choose one.';
})();
</script>)rawliteral";

String getHTMLFooter() {
  return "<p style='text-align:center;color:#888;font-size:13px'>Version " FIRMWARE_VERSION "</p>"
         "</div></body></html>";
}

// Escape text placed in HTML, so quotes etc. in names and passwords survive
String htmlEscape(const String& text) {
  String out;
  out.reserve(text.length() + 16);
  for (unsigned int i = 0; i < text.length(); i++) {
    char c = text[i];
    switch (c) {
      case '&':  out += "&amp;"; break;
      case '<':  out += "&lt;"; break;
      case '>':  out += "&gt;"; break;
      case '"':  out += "&quot;"; break;
      case '\'': out += "&#39;"; break;
      default:   out += c;
    }
  }
  return out;
}

// -----------------------------------------------
// Input Checks
// -----------------------------------------------
bool isValidTimezone(int index) {
  return index >= 0 && index < NUM_TIMEZONES;
}

// Keeps the current timezone if the submitted one is not in the list
void setTimezoneFromForm() {
  int index = server.arg("timezone").toInt();
  if (isValidTimezone(index)) timezone_index = index;
}

String cleanNtpServer(String name) {
  name.trim();
  if (name.length() == 0 || name.length() >= sizeof(sntp_server_buf)) return DEFAULT_NTP_SERVER;
  return name;
}

// -----------------------------------------------
// WiFi Scanning
// -----------------------------------------------
// Signal strength as 1 to 4 bars. STATUS_SCRIPT uses the same limits.
String signalBars(int rssi) {
  int bars = 1;
  if (rssi > -50) bars = 4;
  else if (rssi > -60) bars = 3;
  else if (rssi > -70) bars = 2;

  String html = "<span class='bars'>";
  for (int b = 1; b <= 4; b++) {
    html += "<span class='bar " + String(b <= bars ? "on" : "off") + "' style='height:" + String(b * 4 + 4) + "px'></span>";
  }
  html += "</span>";
  return html;
}

// Uses the results of a background scan, so pages load without waiting for one
String scanNetworks() {
  String html = "";
  int n = WiFi.scanComplete();
  if (n < 0) {
    if (n == WIFI_SCAN_FAILED) WiFi.scanNetworks(true);  // None running, start one
    html += "<p>Scanning for networks...</p>";
    html += "<script>setTimeout(function(){location.replace('/')},1500)</script>";
  } else if (n == 0) {
    html += "<p>No networks found. <a href='/scan'>Scan again</a></p>";
  } else {
    // Collect unique SSIDs with best signal strength
    String uniqueSSIDs[20];
    int uniqueRSSI[20];
    int uniqueCount = 0;

    for (int i = 0; i < n && uniqueCount < 20; i++) {
      String ssid = WiFi.SSID(i);
      if (ssid.length() == 0) continue;  // Skip hidden networks

      // Check if SSID already exists
      bool found = false;
      for (int j = 0; j < uniqueCount; j++) {
        if (uniqueSSIDs[j] == ssid) {
          // Keep the stronger signal
          if (WiFi.RSSI(i) > uniqueRSSI[j]) {
            uniqueRSSI[j] = WiFi.RSSI(i);
          }
          found = true;
          break;
        }
      }
      if (!found) {
        uniqueSSIDs[uniqueCount] = ssid;
        uniqueRSSI[uniqueCount] = WiFi.RSSI(i);
        uniqueCount++;
      }
    }

    html += "<form action='/connect' method='post'>";
    for (int i = 0; i < uniqueCount; i++) {
      html += "<div class='network' data-ssid='" + htmlEscape(uniqueSSIDs[i]) + "' onclick='pick(this)'>";
      html += "<span class='ssid-name'>" + htmlEscape(uniqueSSIDs[i]) + "</span>";
      html += signalBars(uniqueRSSI[i]);
      html += "</div>";
    }
    html += "<label>Selected Network:</label>";
    html += "<input type='text' id='ssid' name='ssid' placeholder='Tap a network above or type its name' autocapitalize='off' autocorrect='off' oninput='mark(null)'>";
    html += "<label>Password:</label>";
    html += "<input type='password' id='password' name='password' placeholder='WiFi Password' autocapitalize='off' autocorrect='off'>";
    html += "<label class='check'><input type='checkbox' onclick='showPassword(this.checked)'>Show password</label>";
    html += "<input type='submit' value='Connect to WiFi'>";
    html += "</form>";
    html += "<p><a href='/scan'>Scan again</a></p>";
    html += WIFI_SCRIPT;
  }
  return html;
}

// -----------------------------------------------
// Web Handlers - AP Mode
// -----------------------------------------------
void handleRoot() {
  lastSetupActivity = millis();
  if (ap_mode) {
    String html = getHTMLHeader("NTP Clock Setup");
    html += "<h1>NTP Clock Setup</h1>";
    html += "<div class='card'>";
    html += "<h2>WiFi Networks</h2>";
    html += scanNetworks();
    html += "</div>";
    html += getHTMLFooter();
    sendHTML(200, html);
  } else {
    handleStatus();
  }
}

void handleScan() {
  if (WiFi.scanComplete() != WIFI_SCAN_RUNNING) WiFi.scanNetworks(true);
  server.sendHeader("Location", "/");
  server.send(302);
}

void handleConnect() {
  lastSetupActivity = millis();
  if (server.hasArg("ssid") && server.hasArg("password")) {
    wifi_ssid = server.arg("ssid");
    wifi_pass = server.arg("password");

    String html = getHTMLHeader("WiFi Setup");
    html += "<h1>NTP Clock Setup</h1>";
    html += "<div class='card'>";
    html += "<h2>WiFi Selected</h2>";
    html += "<p>Network: <strong>" + htmlEscape(wifi_ssid) + "</strong></p>";
    html += "<p>Now configure your timezone and NTP server.</p>";
    html += "</div>";

    html += "<div class='card'>";
    html += "<h2>Timezone & NTP</h2>";
    html += "<form action='/save' method='post'>";
    html += "<input type='hidden' name='ssid' value='" + htmlEscape(wifi_ssid) + "'>";
    html += "<input type='hidden' name='password' value='" + htmlEscape(wifi_pass) + "'>";

    html += "<label>Timezone:</label>";
    html += "<select id='timezone' name='timezone'>";
    for (int i = 0; i < NUM_TIMEZONES; i++) {
      String selected = (i == timezone_index) ? " selected" : "";
      html += "<option value='" + String(i) + "'" + selected + ">" + String(timezones[i].name) + "</option>";
    }
    html += "</select>";
    html += "<p class='note' id='tznote'></p>";
    html += TIMEZONE_SCRIPT;

    html += "<label>NTP Server:</label>";
    html += "<input type='text' name='ntpserver' value='pool.ntp.org' placeholder='NTP Server'>";

    html += "<label>Display Brightness: <span id='brightval'>7</span></label>";
    html += "<input type='range' name='brightness' min='0' max='7' value='7' oninput=\"document.getElementById('brightval').textContent=this.value\">";

    html += "<input type='submit' value='Save & Connect'>";
    html += "</form>";
    html += "</div>";
    html += getHTMLFooter();
    sendHTML(200, html);
  } else {
    server.sendHeader("Location", "/");
    server.send(302);
  }
}

void handleSave() {
  if (server.hasArg("ssid") && server.hasArg("password") &&
      server.hasArg("timezone") && server.hasArg("ntpserver")) {

    wifi_ssid = server.arg("ssid");
    wifi_pass = server.arg("password");
    setTimezoneFromForm();
    ntp_server = cleanNtpServer(server.arg("ntpserver"));
    if (server.hasArg("brightness")) {
      display_brightness = server.arg("brightness").toInt();
      display_brightness = constrain(display_brightness, 0, 7);
    }

    // Save to preferences
    preferences.begin("ntpclock", false);
    preferences.putString("ssid", wifi_ssid);
    preferences.putString("pass", wifi_pass);
    preferences.putInt("tz", timezone_index);
    preferences.putString("ntp", ntp_server);
    preferences.putInt("bright", display_brightness);
    preferences.end();

    config_saved = true;

    String html = getHTMLHeader("Connecting");
    html += "<h1>NTP Clock Setup</h1>";
    html += "<div class='card'>";
    html += "<h2 class='success'>Configuration Saved!</h2>";
    html += "<div class='info'>";
    html += "<p><strong>WiFi:</strong> " + htmlEscape(wifi_ssid) + "</p>";
    html += "<p><strong>Timezone:</strong> " + String(timezones[timezone_index].name) + "</p>";
    html += "<p><strong>NTP Server:</strong> " + htmlEscape(ntp_server) + "</p>";
    html += "</div>";
    html += "<p>The clock will now restart and connect to your WiFi network.</p>";
    html += "<p>Once connected, you can access this configuration page at the clock's IP address.</p>";
    html += "</div>";
    html += getHTMLFooter();
    sendHTML(200, html);

    delay(2000);
    ESP.restart();
  } else {
    server.sendHeader("Location", "/");
    server.send(302);
  }
}

// -----------------------------------------------
// Web Handlers - Station Mode
// -----------------------------------------------
// Keeps the status page current. It shows the clock's own time, counting the
// seconds between updates, and says so if the clock stops answering.
const char STATUS_SCRIPT[] = R"rawliteral(<script>
(function(){
  var base=null, at=0, zone='', fails=0, busy=false, timer=null;
  function el(id){return document.getElementById(id);}
  function two(n){return (n<10?'0':'')+n;}
  function tick(){
    if(base===null) return;
    var t=Math.floor(base+(Date.now()-at)/1000)%86400;
    var h=Math.floor(t/3600);
    el('time').className='time';
    el('time').textContent=(h%12||12)+':'+two(Math.floor(t/60)%60)+':'+two(t%60);
    el('zone').textContent=(h<12?'AM ':'PM ')+zone;
  }
  function message(text){
    base=null;
    el('time').className='time msg';
    el('time').textContent=text;
    el('zone').textContent='';
  }
  function setSync(ok,word,detail){
    el('sync').className='badge '+(ok?'success':'error');
    el('sync').textContent=word;
    el('syncago').textContent=detail;
  }
  function setBars(count){
    var bars=el('signal').firstChild.children;
    for(var i=0;i<bars.length;i++) bars[i].className='bar '+(i<count?'on':'off');
  }
  function show(d){
    fails=0;
    zone=d.zone; at=Date.now(); base=d.secs;
    if(d.set) tick(); else message('Not set yet');
    setSync(d.ok,d.ok?'Synced':'Not synced',d.ago<0?'No reply from the time server yet':'Last sync '+d.ago+' min ago');
    setBars(d.rssi>-50?4:d.rssi>-60?3:d.rssi>-70?2:1);
    el('rssi').textContent=d.rssi+' dBm';
  }
  function failed(){
    if(++fails<2) return;
    message('Clock not responding');
    setSync(false,'No connection','Trying again...');
    setBars(0);
    el('rssi').textContent='Unknown';
  }
  function poll(){
    clearTimeout(timer);
    if(busy||document.hidden) return;
    busy=true;
    var ctl=new AbortController(), limit=setTimeout(function(){ctl.abort();},4000);
    fetch('/status.json',{cache:'no-store',signal:ctl.signal})
      .then(function(r){if(!r.ok) throw 0; return r.json();})
      .then(show).catch(failed)
      .then(function(){clearTimeout(limit); busy=false; timer=setTimeout(poll,fails?3000:10000);});
  }
  document.addEventListener('visibilitychange',poll);
  setInterval(tick,1000);
  poll();
})();
</script>)rawliteral";

// Live values for the status page
void handleStatusJson() {
  struct tm now;
  bool timeIsSet = getClockTime(now);
  char zone[8];
  strftime(zone, sizeof(zone), "%Z", &now);
  uint32_t syncedAt = last_sync_sec;
  long ago = syncedAt == 0 ? -1 : (long)((uptimeSeconds() - syncedAt) / 60);

  char json[128];
  snprintf(json, sizeof(json),
           "{\"set\":%s,\"secs\":%d,\"zone\":\"%s\",\"ok\":%s,\"ago\":%ld,\"rssi\":%d}",
           timeIsSet ? "true" : "false",
           now.tm_hour * 3600 + now.tm_min * 60 + now.tm_sec, zone,
           syncIsFresh() ? "true" : "false", ago, (int)WiFi.RSSI());
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", json);
}

void handleStatus() {
  String html = getHTMLHeader("NTP Clock Status");
  html += "<h1>NTP Clock</h1>";

  // Current time, in the same 12-hour format as the display
  struct tm now;
  bool timeIsSet = getClockTime(now);
  char timeText[16] = "Not set yet";
  char zoneText[16] = "";
  if (timeIsSet) {
    int hour12 = now.tm_hour % 12 == 0 ? 12 : now.tm_hour % 12;
    snprintf(timeText, sizeof(timeText), "%d:%02d:%02d", hour12, now.tm_min, now.tm_sec);
    strftime(zoneText, sizeof(zoneText), "%p %Z", &now);
  }
  uint32_t syncedAt = last_sync_sec;
  String syncAgo = syncedAt == 0 ? "No reply from the time server yet" : "Last sync " + String((uptimeSeconds() - syncedAt) / 60) + " min ago";

  html += "<div class='card clock'>";
  html += "<div id='time' class='time" + String(timeIsSet ? "" : " msg") + "'>" + String(timeText) + "</div>";
  html += "<div id='zone' class='zone'>" + String(zoneText) + "</div>";
  html += syncIsFresh() ? "<span id='sync' class='badge success'>Synced</span>" : "<span id='sync' class='badge error'>Not synced</span>";
  html += "<p id='syncago' class='note'>" + syncAgo + "</p>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h2>Status</h2>";
  html += "<div class='info'>";
  html += "<p><strong>Device ID:</strong> " + macSuffix + "</p>";
  html += "<p><strong>WiFi Network:</strong> " + htmlEscape(wifi_ssid) + "</p>";
  html += "<p><strong>IP Address:</strong> " + WiFi.localIP().toString() + "</p>";
  int rssi = WiFi.RSSI();
  html += "<p><strong>Signal Strength:</strong> <span id='signal'>" + signalBars(rssi) + "</span> <span id='rssi'>" + String(rssi) + " dBm</span></p>";
  html += "<p><strong>Timezone:</strong> " + String(timezones[timezone_index].name) + "</p>";
  html += "<p><strong>NTP Server:</strong> " + htmlEscape(ntp_server) + "</p>";
  html += "<p><strong>Brightness:</strong> " + String(display_brightness) + "/7</p>";
  html += "</div>";
  html += "</div>";

  html += "<div class='card'>";
  html += "<h2>Settings</h2>";
  html += "<a href='/settings'><button>Change Settings</button></a>";
  html += "<button class='btn-secondary' onclick=\"var b=this;fetch('/identify',{method:'POST'})"
          ".then(function(r){b.textContent=r.ok?'Clock is showing " + macSuffix + "':'Failed, try again'})"
          ".catch(function(){b.textContent='Failed, try again'})"
          ".then(function(){setTimeout(function(){b.textContent='Identify Clock'}," + String(IDENTIFY_MSEC) + ")})\">Identify Clock</button>";
  html += "<p class='reset'><a href='/reset'>Reset &amp; Reconfigure</a></p>";
  html += "</div>";
  html += STATUS_SCRIPT;

  html += getHTMLFooter();
  sendHTML(200, html);
}

// Show the last 4 characters of the MAC address on the display for a few seconds
void handleIdentify() {
  identifying = true;
  identifyStart = millis();
  // Draw as hex digits: the text font shows B as 8 and D as 0
  for (int i = 0; i < 4; i++) {
    module.setDisplayDigit(strtol(macSuffix.substring(i, i + 1).c_str(), nullptr, 16), i, false);
  }
  server.send(200, "text/plain", macSuffix);
}

void handleSettings() {
  String html = getHTMLHeader("Clock Settings");
  html += "<h1>Clock Settings</h1>";

  html += "<div class='card'>";
  html += "<h2>Timezone & NTP</h2>";
  html += "<form action='/updatesettings' method='post'>";

  html += "<label>Timezone:</label>";
  html += "<select name='timezone'>";
  for (int i = 0; i < NUM_TIMEZONES; i++) {
    String selected = (i == timezone_index) ? " selected" : "";
    html += "<option value='" + String(i) + "'" + selected + ">" + String(timezones[i].name) + "</option>";
  }
  html += "</select>";

  html += "<label>NTP Server:</label>";
  html += "<input type='text' name='ntpserver' value='" + htmlEscape(ntp_server) + "'>";

  html += "<label>Display Brightness: <span id='brightval'>" + String(display_brightness) + "</span></label>";
  html += "<input type='range' name='brightness' min='0' max='7' value='" + String(display_brightness) + "' oninput=\"document.getElementById('brightval').textContent=this.value\">";

  html += "<input type='submit' value='Save Settings'>";
  html += "</form>";
  html += "<a href='/'><button class='btn-secondary'>Back</button></a>";
  html += "</div>";

  html += getHTMLFooter();
  sendHTML(200, html);
}

void handleUpdateSettings() {
  if (server.hasArg("timezone") && server.hasArg("ntpserver")) {
    setTimezoneFromForm();
    ntp_server = cleanNtpServer(server.arg("ntpserver"));
    if (server.hasArg("brightness")) {
      display_brightness = server.arg("brightness").toInt();
      display_brightness = constrain(display_brightness, 0, 7);
    }

    preferences.begin("ntpclock", false);
    preferences.putInt("tz", timezone_index);
    preferences.putString("ntp", ntp_server);
    preferences.putInt("bright", display_brightness);
    preferences.end();

    // Apply new timezone and force NTP resync
    startTimeSync();

    // Apply new brightness
    module.setupDisplay(true, display_brightness);

    String html = getHTMLHeader("Settings Saved");
    html += "<h1>Settings Saved</h1>";
    html += "<div class='card'>";
    html += "<h2 class='success'>Settings Updated!</h2>";
    html += "<p>Timezone: " + String(timezones[timezone_index].name) + "</p>";
    html += "<p>NTP Server: " + htmlEscape(ntp_server) + "</p>";
    html += "<p>Brightness: " + String(display_brightness) + "/7</p>";
    html += "<a href='/'><button>Back to Status</button></a>";
    html += "</div>";
    html += getHTMLFooter();
    sendHTML(200, html);
  } else {
    server.sendHeader("Location", "/settings");
    server.send(302);
  }
}

void handleReset() {
  String html = getHTMLHeader("Reset Clock");
  html += "<h1>Reset Clock</h1>";
  html += "<div class='card'>";
  html += "<h2 class='error'>Confirm Reset</h2>";
  html += "<p>This will erase all settings and restart the clock in setup mode.</p>";
  html += "<form action='/doreset' method='post'>";
  html += "<input type='submit' value='Yes, Reset Everything' class='btn-danger'>";
  html += "</form>";
  html += "<a href='/'><button class='btn-secondary'>Cancel</button></a>";
  html += "</div>";
  html += getHTMLFooter();
  sendHTML(200, html);
}

void handleDoReset() {
  preferences.begin("ntpclock", false);
  preferences.clear();
  preferences.end();

  String html = getHTMLHeader("Resetting");
  html += "<h1>Resetting...</h1>";
  html += "<div class='card'>";
  html += "<h2>Settings Cleared</h2>";
  html += "<p>The clock will restart in setup mode.</p>";
  html += "<p>Connect to WiFi network: <strong>" + apSSID + "</strong></p>";
  html += "<p>Password: <strong>" + String(AP_PASS) + "</strong></p>";
  html += "</div>";
  html += getHTMLFooter();
  sendHTML(200, html);

  delay(2000);
  ESP.restart();
}

void handleNotFound() {
  if (ap_mode) {
    // Captive portal - redirect all requests to root
    server.sendHeader("Location", "http://192.168.4.1/");
    server.send(302);
  } else {
    server.send(404, "text/plain", "Not Found");
  }
}

// -----------------------------------------------
// Helper Functions
// -----------------------------------------------
void initMacSuffix() {
  String mac = WiFi.macAddress();
  mac.replace(":", "");
  macSuffix = mac.substring(mac.length() - 4);
  macSuffix.toUpperCase();
  apSSID = "NTP-Clock-" + macSuffix;
  mdnsName = "NTP-CLOCK-" + macSuffix;
}

uint32_t uptimeSeconds() {
  return (uint32_t)(esp_timer_get_time() / 1000000);
}

// Called by the system each time an NTP reply has set the clock
void onTimeSync(struct timeval* tv) {
  last_sync_sec = uptimeSeconds();
}

// Start (or restart) background NTP sync with the current server and timezone
void startTimeSync() {
  esp_sntp_stop();  // Must be stopped before its server name buffer changes
  strlcpy(sntp_server_buf, ntp_server.c_str(), sizeof(sntp_server_buf));
  last_sync_sec = 0;  // Alarm LED stays lit until this server replies
  sntp_set_time_sync_notification_cb(onTimeSync);
  sntp_set_sync_interval(updateinterval_Msec);
  configTzTime(timezones[timezone_index].posix, sntp_server_buf);
}

// True if the time was confirmed by the NTP server recently
bool syncIsFresh() {
  uint32_t syncedAt = last_sync_sec;  // Read before the uptime, a sync may arrive in between
  return syncedAt != 0 && uptimeSeconds() - syncedAt <= SYNC_STALE_SEC;
}

// Local time; returns false if the clock has never been set
bool getClockTime(struct tm& local) {
  time_t now = time(nullptr);
  localtime_r(&now, &local);
  return now > 1704067200;  // 1 Jan 2024
}

void blink_colon(int digit1, int digit2) {
  if (blink_on) {
    module.setDisplayDigit(digit1, 1, false);
    module.setDisplayDigit(digit2, 2, false);
    blink_on = false;
  } else {
    module.setDisplayDigit(digit1, 1, true);
    module.setDisplayDigit(digit2, 2, true);
    blink_on = true;
  }
}

void startAPMode() {
  Serial.println("Starting AP Mode...");
  WiFi.mode(WIFI_AP);
  WiFi.softAP(apSSID.c_str(), AP_PASS);
  delay(100);

  Serial.print("AP SSID: ");
  Serial.println(apSSID);
  Serial.print("AP IP address: ");
  Serial.println(WiFi.softAPIP());

  // Setup DNS server for captive portal
  dnsServer.start(DNS_PORT, "*", WiFi.softAPIP());

  // Setup web server routes
  server.on("/", handleRoot);
  server.on("/scan", handleScan);
  server.on("/connect", HTTP_POST, handleConnect);
  server.on("/save", HTTP_POST, handleSave);
  server.onNotFound(handleNotFound);

  server.beginFast();
  WiFi.scanNetworks(true);  // Have the network list ready for the setup page
  Serial.println("HTTP server started in AP mode");

  ap_mode = true;
  lastSetupActivity = millis();
  module.setDisplayToString("CON");
}

void startStationMode() {
  Serial.println("Starting Station Mode...");
  Serial.print("Connecting to: ");
  Serial.println(wifi_ssid);

  WiFi.mode(WIFI_STA);
  WiFi.setHostname(mdnsName.c_str());  // Set DHCP hostname
  WiFi.begin(wifi_ssid.c_str(), wifi_pass.c_str());

  module.setDisplayToString("CON");

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 30) {
    delay(500);
    Serial.print(".");
    attempts++;
  }

  if (WiFi.status() == WL_CONNECTED) {
    Serial.println("");
    Serial.println("WiFi connected!");
    Serial.print("IP address: ");
    Serial.println(WiFi.localIP());

    wifi_connected = true;
    ap_mode = false;

    // Setup OTA
    ArduinoOTA.setPassword("admin");
    ArduinoOTA
      .onStart([]() {
        String type = (ArduinoOTA.getCommand() == U_FLASH) ? "sketch" : "filesystem";
        Serial.println("Start updating " + type);
      })
      .onEnd([]() { Serial.println("\nEnd"); })
      .onProgress([](unsigned int progress, unsigned int total) {
        Serial.printf("Progress: %u%%\r", (progress / (total / 100)));
      })
      .onError([](ota_error_t error) {
        Serial.printf("Error[%u]: ", error);
        if (error == OTA_AUTH_ERROR) Serial.println("Auth Failed");
        else if (error == OTA_BEGIN_ERROR) Serial.println("Begin Failed");
        else if (error == OTA_CONNECT_ERROR) Serial.println("Connect Failed");
        else if (error == OTA_RECEIVE_ERROR) Serial.println("Receive Failed");
        else if (error == OTA_END_ERROR) Serial.println("End Failed");
      });
    ArduinoOTA.begin();

    // Setup mDNS
    if (MDNS.begin(mdnsName.c_str())) {
      Serial.println("mDNS responder started: " + mdnsName + ".local");
    }

    // Setup NTP
    startTimeSync();

    // Setup web server for station mode
    server.on("/", HTTP_GET, handleStatus);
    server.on("/", HTTP_OPTIONS, handleOptions);
    server.on("/status.json", HTTP_GET, handleStatusJson);
    server.on("/settings", HTTP_GET, handleSettings);
    server.on("/settings", HTTP_OPTIONS, handleOptions);
    server.on("/updatesettings", HTTP_POST, handleUpdateSettings);
    server.on("/updatesettings", HTTP_OPTIONS, handleOptions);
    server.on("/identify", HTTP_POST, handleIdentify);
    server.on("/reset", HTTP_GET, handleReset);
    server.on("/reset", HTTP_OPTIONS, handleOptions);
    server.on("/doreset", HTTP_POST, handleDoReset);
    server.on("/doreset", HTTP_OPTIONS, handleOptions);
    server.onNotFound(handleNotFound);

    server.beginFast();
    Serial.println("HTTP server started in Station mode");

    module.clearDisplay();
  } else {
    Serial.println("");
    Serial.println("WiFi connection failed! Starting AP mode...");
    startAPMode();
  }
}

// -----------------------------------------------
// Setup
// -----------------------------------------------
void setup() {
  Serial.begin(115200);
  delay(100);

  // WiFi power saving delays every web request. Turn it off before WiFi first starts:
  // the ESP32 core (3.3.5) applies the previous value if this is called later.
  WiFi.setSleep(false);

  // Initialize MAC suffix for dynamic naming
  WiFi.mode(WIFI_STA);  // Temporarily set mode to get MAC
  delay(100);           // Wait for WiFi subsystem to initialize before reading MAC
  initMacSuffix();
  Serial.println("Firmware version: " FIRMWARE_VERSION);
  Serial.println("Device MAC suffix: " + macSuffix);

  // Initialize display
  pinMode(PIN_power, OUTPUT);
  digitalWrite(PIN_power, LOW);
  delay(300);
  digitalWrite(PIN_power, HIGH);
  module.begin(true, display_brightness);
  module.clearDisplay();
  module.setDisplayToString("CON");

  // Load saved preferences
  preferences.begin("ntpclock", true);
  wifi_ssid = preferences.getString("ssid", "");
  wifi_pass = preferences.getString("pass", "");
  timezone_index = preferences.getInt("tz", 0);  // Default to Eastern
  ntp_server = cleanNtpServer(preferences.getString("ntp", DEFAULT_NTP_SERVER));
  display_brightness = constrain(preferences.getInt("bright", 7), 0, 7);  // Default to max
  preferences.end();
  if (!isValidTimezone(timezone_index)) timezone_index = 0;

  Serial.println("Loaded settings:");
  Serial.println("SSID: " + wifi_ssid);
  Serial.println("TZ: " + String(timezones[timezone_index].name));
  Serial.println("NTP: " + ntp_server);

  // Decide mode based on saved credentials
  has_saved_wifi = wifi_ssid.length() > 0;
  if (has_saved_wifi) {
    startStationMode();
  } else {
    startAPMode();
  }
}

// -----------------------------------------------
// Main Loop
// -----------------------------------------------
void loop() {
  if (ap_mode) {
    dnsServer.processNextRequest();
    server.handleClient();
    // If WiFi is already configured, the router may just have been down: retry it
    if (has_saved_wifi && millis() - lastSetupActivity >= SETUP_RETRY_MSEC) {
      Serial.println("Setup idle, restarting to retry saved WiFi...");
      ESP.restart();
    }
    return;
  }

  // Station mode
  server.handleClient();
  ArduinoOTA.handle();

  // Check WiFi connection
  if (WiFi.status() != WL_CONNECTED) {
    module.setDisplayToString("CON");
    delay(5000);
    ESP.restart();
    return;
  }

  // Update time display
  struct tm now;
  bool timeIsSet = getClockTime(now);
  int hour24 = now.tm_hour;
  int hour12 = hour24 % 12;
  if (hour12 == 0) hour12 = 12;
  bool isPM = (hour24 >= 12);

  if (hour12 < 10) {
    digits[0] = 0;
    digits[1] = hour12;
  } else {
    digits[0] = 1;
    digits[1] = hour12 - 10;
  }

  digits[2] = now.tm_min / 10;
  digits[3] = now.tm_min % 10;

  unsigned long currentMillis = millis();
  if (currentMillis - lastExecutedMillis_1 >= 500) {
    lastExecutedMillis_1 = currentMillis;

    // Alarm LED (0x04) is lit while the time is not confirmed by NTP
    if (!syncIsFresh()) {
      if (isPM) {
        module.setSegments(0, 4);
        module.setSegments(6, 5);
      } else {
        module.setSegments(6, 4);
        module.setSegments(0, 5);
      }
    } else {
      if (isPM) {
        module.setSegments(0, 4);
        module.setSegments(2, 5);
      } else {
        module.setSegments(2, 4);
        module.setSegments(0, 5);
      }
    }

    if (identifying) {
      if (currentMillis - identifyStart < IDENTIFY_MSEC) return;  // Leave the device ID up
      identifying = false;
    }

    if (!timeIsSet) {
      // Never synced: show dashes instead of a wrong time
      for (int i = 0; i < 4; i++) module.setSegments(0x40, i);
      return;
    }

    if (digits[0] == 0) {
      module.setSegments(0x00, 0);
    } else {
      module.setDisplayDigit(digits[0], 0, false);
    }
    module.setDisplayDigit(digits[1], 1, true);
    module.setDisplayDigit(digits[2], 2, true);
    module.setDisplayDigit(digits[3], 3, false);
    blink_colon(digits[1], digits[2]);
  }
}
