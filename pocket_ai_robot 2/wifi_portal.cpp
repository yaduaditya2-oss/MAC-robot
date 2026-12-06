#include "wifi_portal.h"
#include "config.h"
#include "secrets.h"
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Preferences.h>
#include <esp_mac.h>

// ================================================================
// MAC Wi-Fi manager
//  * remembers several networks (home router, phone hotspot, friend's Wi-Fi ...)
//  * after a drop or a reboot it scans and reconnects to a known network by itself
//  * the "MAC-xxxxxx" setup hotspot + web page lets you pick ANY nearby network from a
//    scan list, type its password, and connect. Open it any time with 5 taps (Wi-Fi page).
//  * the built-in default network (secrets.h) always stays available as a fallback
// ================================================================

static WebServer server(WIFI_AP_PORT);
static DNSServer dns;
static Preferences prefs;

// ---------------- state ----------------
static bool portalRunning = false;        // hotspot + web server are up
static bool serverStarted = false;
static bool handlersRegistered = false;
static bool portalUserRequested = false;  // opened on purpose (5 taps / API / serial): idle timeout is longer
static unsigned long lastPortalActivity = 0;
static unsigned long apStopAt = 0;        // close hotspot at this time (after a successful connect from the web page)
static String apName;
static int apChannel = WIFI_AP_CHANNEL;

enum Phase { PH_IDLE, PH_SCANNING, PH_SETTLE, PH_CONNECTING };
enum ScanPurpose { SCAN_FOR_CONNECT, SCAN_FOR_UI };
static Phase phase = PH_IDLE;
static ScanPurpose scanPurpose = SCAN_FOR_UI;
static bool uiScanRequested = false;
static unsigned long scanStartedAt = 0;
static unsigned long settleUntil = 0;
static unsigned long connectStartedAt = 0;
static unsigned long nextAutoAt = 0;
static unsigned long lastDisconnectEventAt = 0;
static bool wasConnected = false;
static int lastDisconnectReason = -1;
static uint32_t totalConnectAttempts = 0;
static String lastError;

// the network we are connecting to right now
static String tgtSSID, tgtPass;
static int tgtChannel = 0;
static bool tgtExplicit = false;          // chosen by the user (web page) rather than automatically

// a request from the web page waiting for the radio to be free
static bool hasPending = false;
static String pendSSID, pendPass;

// ---------------- saved networks (NVS) ----------------
struct SavedNet { String ssid, pass; };
static SavedNet nets[WIFI_MAX_SAVED_NETWORKS];
static int netCount = 0;

static void saveNets() {
  prefs.begin("macwifi", false);
  prefs.putUChar("cnt", (uint8_t)netCount);
  for (int i = 0; i < WIFI_MAX_SAVED_NETWORKS; i++) {
    char ks[4], kp[4];
    snprintf(ks, sizeof(ks), "s%d", i);
    snprintf(kp, sizeof(kp), "p%d", i);
    if (i < netCount) { prefs.putString(ks, nets[i].ssid); prefs.putString(kp, nets[i].pass); }
    else              { prefs.remove(ks); prefs.remove(kp); }
  }
  prefs.end();
}

static void loadNets() {
  netCount = 0;
  prefs.begin("macwifi", false);
  if (prefs.isKey("cnt")) {
    int c = prefs.getUChar("cnt", 0);
    if (c > WIFI_MAX_SAVED_NETWORKS) c = WIFI_MAX_SAVED_NETWORKS;
    for (int i = 0; i < c; i++) {
      char ks[4], kp[4];
      snprintf(ks, sizeof(ks), "s%d", i);
      snprintf(kp, sizeof(kp), "p%d", i);
      String s = prefs.getString(ks, "");
      if (s.length()) { nets[netCount].ssid = s; nets[netCount].pass = prefs.getString(kp, ""); netCount++; }
    }
  } else if (prefs.isKey("ssid")) {                   // migrate the single network saved by older versions
    String s = prefs.getString("ssid", "");
    if (s.length()) { nets[0].ssid = s; nets[0].pass = prefs.getString("pass", ""); netCount = 1; }
    prefs.remove("ssid");
    prefs.remove("pass");
  }
  prefs.end();
  if (netCount) saveNets();
}

static int findNet(const String& ssid) {
  for (int i = 0; i < netCount; i++) if (nets[i].ssid.equalsIgnoreCase(ssid)) return i;
  return -1;
}

static void moveToFront(int i) {
  if (i <= 0 || i >= netCount) return;
  SavedNet t = nets[i];
  for (int k = i; k > 0; k--) nets[k] = nets[k - 1];
  nets[0] = t;
}

// Add or update a network and make it the most recently used one.
static void rememberNet(const String& ssid, const String& pass) {
  int i = findNet(ssid);
  if (i >= 0) { nets[i].ssid = ssid; nets[i].pass = pass; }
  else {
    if (netCount == WIFI_MAX_SAVED_NETWORKS) netCount--;        // drop the oldest
    nets[netCount].ssid = ssid; nets[netCount].pass = pass; netCount++;
    i = netCount - 1;
  }
  moveToFront(i);
  saveNets();
}

static void forgetNet(const String& ssid) {
  int i = findNet(ssid);
  if (i < 0) return;
  for (int k = i; k < netCount - 1; k++) nets[k] = nets[k + 1];
  netCount--;
  saveNets();
}

// "Known" = saved networks (most recently used first), then the built-in default from secrets.h.
static bool defaultIsSaved() { return findNet(String(DEFAULT_WIFI_SSID)) >= 0; }
static int knownCount() {
  int n = netCount;
  if (strlen(DEFAULT_WIFI_SSID) && !defaultIsSaved()) n++;
  return n;
}
static bool getKnown(int i, String& ssid, String& pass, bool* builtin = nullptr) {
  if (i < 0) return false;
  if (builtin) *builtin = false;
  if (i < netCount) { ssid = nets[i].ssid; pass = nets[i].pass; return true; }
  if (i == netCount && strlen(DEFAULT_WIFI_SSID) && !defaultIsSaved()) {
    ssid = DEFAULT_WIFI_SSID; pass = DEFAULT_WIFI_PASSWORD;
    if (builtin) *builtin = true;
    return true;
  }
  return false;
}

// ---------------- helpers ----------------
static const char* reasonName(int r) {
  switch (r) {
    case 2:   return "AUTH_EXPIRE";
    case 3:   return "AUTH_LEAVE";
    case 4:   return "ASSOC_EXPIRE";
    case 6:   return "ASSOC_TOOMANY";
    case 15:  return "4WAY_HANDSHAKE_TIMEOUT";
    case 17:  return "AP_UNABLE_TO_HANDLE_NEW_STA";
    case 201: return "NO_AP_FOUND";
    case 202: return "AUTH_FAIL";
    case 203: return "ASSOC_FAIL";
    case 204: return "HANDSHAKE_TIMEOUT";
    case 205: return "CONNECTION_FAIL";
    case 210: return "NO_AP_FOUND_SECURITY";
    default:  return "OTHER";
  }
}

static const char* authName(int a) {
  switch (a) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA2/WPA3";
    default: return "other";
  }
}

static String errorFromReason(int r) {
  switch (r) {
    case 201: case 210:        return "Network not found";
    case 202: case 15: case 204: return "Wrong password?";
    case 2:                    return "Auth expired, retry";
    case 205:                  return "Connection failed";
    case -1:                   return "No response (too far?)";
    default: { char b[32]; snprintf(b, sizeof(b), "Failed (reason %d)", r); return String(b); }
  }
}

static String toHex(const String& s) {
  static const char* H = "0123456789abcdef";
  String o; o.reserve(s.length() * 2);
  for (size_t i = 0; i < s.length(); i++) { uint8_t c = (uint8_t)s[i]; o += H[c >> 4]; o += H[c & 15]; }
  return o;
}
static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}
static String fromHex(const String& h) {
  String o;
  if (h.length() % 2) return o;
  for (size_t i = 0; i + 1 < h.length(); i += 2) {
    int a = hexVal(h[i]), b = hexVal(h[i + 1]);
    if (a < 0 || b < 0) return String();
    o += (char)((a << 4) | b);
  }
  return o;
}

// JSON string escaping that keeps valid UTF-8 (iPhone hotspots are called "Name’s iPhone")
// and replaces invalid bytes, so one odd SSID can never break the whole page.
static String jsonEsc(const String& s) {
  String o; o.reserve(s.length() + 8);
  size_t n = s.length();
  for (size_t i = 0; i < n; i++) {
    uint8_t c = (uint8_t)s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += (char)c; }
    else if (c < 0x20 || c == 0x7F) o += '?';
    else if (c < 0x80) o += (char)c;
    else {
      int len = (c >= 0xC2 && c <= 0xDF) ? 1 : (c >= 0xE0 && c <= 0xEF) ? 2 : (c >= 0xF0 && c <= 0xF4) ? 3 : 0;
      bool ok = len > 0 && (i + (size_t)len) < n;
      for (int k = 1; ok && k <= len; k++) if ((((uint8_t)s[i + k]) & 0xC0) != 0x80) ok = false;
      if (ok) { for (int k = 0; k <= len; k++) o += s[i + k]; i += len; }
      else o += '?';
    }
  }
  return o;
}

static String makeAPName() {
  uint8_t mac[6] = {};
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  char name[24];
  snprintf(name, sizeof(name), "%s-%02X%02X%02X", WIFI_AP_PREFIX, mac[3], mac[4], mac[5]);
  return String(name);
}

static void radioTweaks() {
  WiFi.setSleep(false);
  WiFi.setTxPower(WIFI_TX_POWER);   // C3 SuperMini antenna/power fix
}

static void wifiEvent(WiFiEvent_t event, WiFiEventInfo_t info) {
  if (event == ARDUINO_EVENT_WIFI_STA_DISCONNECTED) {
    lastDisconnectReason = info.wifi_sta_disconnected.reason;
    lastDisconnectEventAt = millis();
    Serial.printf("[WiFi] DISCONNECTED reason=%d (%s)\n", lastDisconnectReason, reasonName(lastDisconnectReason));
  } else if (event == ARDUINO_EVENT_WIFI_STA_CONNECTED) {
    Serial.println("[WiFi] STA associated with access point.");
  } else if (event == ARDUINO_EVENT_WIFI_STA_GOT_IP) {
    Serial.printf("[WiFi] GOT IP=%s gateway=%s RSSI=%d dBm channel=%d\n",
                  WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(), WiFi.RSSI(), WiFi.channel());
  } else if (event == ARDUINO_EVENT_WIFI_STA_LOST_IP) {
    Serial.println("[WiFi] LOST IP");
  } else if (event == ARDUINO_EVENT_WIFI_AP_STACONNECTED) {
    Serial.println("[WiFi] A phone joined the MAC hotspot.");
  }
}

// ---------------- scan results ----------------
static const int MAX_SCAN = 24;
struct ScanEntry { String ssid; int rssi; uint8_t auth; uint8_t ch; };
static ScanEntry scanList[MAX_SCAN];
static int scanCount = 0;
static unsigned long scanDoneAt = 0;

static void harvestScan(int n) {
  scanCount = 0;
  for (int i = 0; i < n; i++) {
    String s = WiFi.SSID(i);
    if (!s.length()) continue;                         // hidden network
    int rssi = WiFi.RSSI(i);
    int dup = -1;
    for (int j = 0; j < scanCount; j++) if (scanList[j].ssid == s) { dup = j; break; }
    if (dup >= 0) {
      if (rssi > scanList[dup].rssi) { scanList[dup].rssi = rssi; scanList[dup].ch = WiFi.channel(i); scanList[dup].auth = WiFi.encryptionType(i); }
      continue;
    }
    if (scanCount < MAX_SCAN) {
      scanList[scanCount].ssid = s; scanList[scanCount].rssi = rssi;
      scanList[scanCount].ch = WiFi.channel(i); scanList[scanCount].auth = WiFi.encryptionType(i);
      scanCount++;
    }
  }
  for (int i = 1; i < scanCount; i++) {                // strongest first
    ScanEntry t = scanList[i];
    int j = i - 1;
    while (j >= 0 && scanList[j].rssi < t.rssi) { scanList[j + 1] = scanList[j]; j--; }
    scanList[j + 1] = t;
  }
  scanDoneAt = millis();
  Serial.printf("[WiFi] Scan found %d networks\n", scanCount);
}

static int findScan(const String& ssid) {
  for (int i = 0; i < scanCount; i++) if (scanList[i].ssid.equalsIgnoreCase(ssid)) return i;
  return -1;
}

// Known networks in priority order (most recently used first); the first one in range wins.
static bool chooseKnown(String& ssid, String& pass, int& channel) {
  for (int k = 0; k < knownCount(); k++) {
    String ks, kp;
    if (!getKnown(k, ks, kp)) continue;
    int idx = findScan(ks);
    if (idx >= 0 && scanList[idx].rssi > -90) {
      ssid = scanList[idx].ssid;                       // use the spelling the router really broadcasts
      pass = kp;
      channel = scanList[idx].ch;
      return true;
    }
  }
  return false;
}

// ---------------- hotspot ----------------
static bool beginAP() {
  apName = makeAPName();
  const bool online = (WiFi.status() == WL_CONNECTED);
  if (online) apChannel = WiFi.channel();              // hotspot must share the router's channel (one radio)

  WiFi.mode(WIFI_AP_STA);
  radioTweaks();
  if (!online) { WiFi.softAPdisconnect(true); delay(100); WiFi.mode(WIFI_AP_STA); radioTweaks(); }

  IPAddress ip(WIFI_AP_IP);
  IPAddress gw(WIFI_AP_IP);
  IPAddress mask(255, 255, 255, 0);
  if (!WiFi.softAPConfig(ip, gw, mask)) Serial.println("[WiFi] AP config failed.");

  bool ok = WiFi.softAP(apName.c_str(), nullptr, apChannel, false, WIFI_AP_MAX_CONNECTIONS);   // open hotspot
  delay(400);
  IPAddress actualIP = WiFi.softAPIP();
  Serial.printf("[WiFi] CONFIG AP start=%s SSID=%s channel=%d IP=%s mac=%s\n",
                ok ? "OK" : "FAILED", apName.c_str(), apChannel, actualIP.toString().c_str(),
                WiFi.softAPmacAddress().c_str());
  return ok && actualIP != IPAddress(0, 0, 0, 0);
}

// ---------------- web page ----------------
static const char PAGE[] PROGMEM = R"HTML(<!doctype html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>MAC Wi-Fi</title>
<style>:root{color-scheme:dark}*{box-sizing:border-box}body{margin:0;background:#080b11;color:#f4f7fb;font-family:-apple-system,BlinkMacSystemFont,Segoe UI,Arial,sans-serif}
.wrap{max-width:560px;margin:auto;padding:22px 14px 44px}.card{background:#141a24;border:1px solid #2b3446;border-radius:24px;padding:20px}
h1{margin:0 0 4px;font-size:32px}h2{font-size:16px;margin:22px 0 8px;display:flex;align-items:center;justify-content:space-between}
.pill{display:inline-block;padding:6px 11px;border-radius:999px;background:#202a3b;color:#bcd0ff;font-size:13px;margin:4px 0 14px}
.msg{background:#1d2737;border:1px solid #374a68;padding:12px 14px;border-radius:12px;font-size:14px;line-height:1.4}
.msg.ok{border-color:#2f8f5b;background:#12281d}.msg.bad{border-color:#a1473f;background:#2a1513}
.list{background:#0e141e;border-radius:14px;overflow:hidden}.row{display:flex;align-items:center;gap:8px;padding:12px 13px;border-bottom:1px solid #1c2535;cursor:pointer}
.row:last-child{border-bottom:0}.nm{flex:1;word-break:break-all;font-size:15px}.sg{color:#8f9bae;font-size:12px;white-space:nowrap}.empty{padding:14px;color:#8f9bae;font-size:14px}
label{display:block;margin:14px 0 6px;color:#d5dbea;font-size:14px}input[type=text],input[type=password]{width:100%;background:#0c111a;color:#fff;border:1px solid #303b50;border-radius:13px;padding:13px;font-size:16px}
button{border:0;border-radius:12px;font-weight:700;font-size:15px;color:#07101d;background:#8eadff;padding:12px 16px}
#go{width:100%;margin-top:16px;padding:15px;font-size:16px}button.ghost{background:#202a3b;color:#bcd0ff;padding:8px 12px;font-size:13px}
button.mini{padding:7px 10px;font-size:12px}button.del{background:#3a1f1d;color:#ffb4ab}button:disabled{opacity:.5}
.small{font-size:12.5px;color:#8f9bae;line-height:1.5;margin-top:16px}.chk{display:flex;align-items:center;gap:8px;margin-top:8px;font-size:14px;color:#adb7c8}</style></head>
<body><div class="wrap"><div class="card"><h1>MAC</h1><div class="pill">Wi-Fi manager</div>
<div id="status" class="msg">Loading...</div>
<h2>Networks nearby <button id="rescan" class="ghost">Rescan</button></h2><div id="nets" class="list"></div>
<h2>Connect</h2>
<label>Wi-Fi name</label><input id="ssid" type="text" autocomplete="off" autocapitalize="none" placeholder="Tap a network above or type a name">
<label>Password</label><input id="pass" type="password" autocomplete="new-password" placeholder="Password">
<label class="chk"><input id="show" type="checkbox"> Show password</label>
<button id="go">Connect</button>
<h2>Saved networks</h2><div id="saved" class="list"></div>
<p class="small">MAC remembers these and reconnects to them by itself (the one you used last comes first).
Phone hotspot: turn it ON first and use 2.4 GHz (iPhone: enable "Maximize Compatibility"). When MAC switches network this page may
disconnect for a few seconds: wait, it comes back. MAC only has a 2.4 GHz radio.</p>
</div></div>
<script>
const $=id=>document.getElementById(id);let chosenHex='',chosenName='';
function dom(t,c,x){const e=document.createElement(t);if(c)e.className=c;if(x!==undefined)e.textContent=x;return e;}
function bars(r){return r>-55?'▂▄▆█':r>-65?'▂▄▆':r>-75?'▂▄':'▂';}
async function api(p,d){const o=d?{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:new URLSearchParams(d)}:{};return (await fetch(p,o)).text();}
function pick(n){chosenHex=n.h;chosenName=n.s;$('ssid').value=n.s;$('pass').value='';$('pass').placeholder=n.sec?'Password':'Open network: leave empty';$('pass').focus();}
function render(s){
 const st=$('status');st.className='msg';
 if(s.connected){st.textContent='Connected to '+s.ssid+'  •  '+s.ip+'  •  '+s.rssi+' dBm';st.classList.add('ok');}
 else if(s.busy||s.scanning){st.textContent=s.status;}
 else{st.textContent='Not connected'+(s.error?' — '+s.error:'');if(s.error)st.classList.add('bad');}
 const nets=$('nets');nets.textContent='';
 if(!s.networks.length)nets.appendChild(dom('div','empty',s.scanning?'Scanning...':'No networks yet. Tap Rescan.'));
 s.networks.forEach(n=>{const r=dom('div','row');r.appendChild(dom('span','nm',(n.sec?'🔒 ':'')+n.s));r.appendChild(dom('span','sg',bars(n.r)+' '+n.r));r.onclick=()=>pick(n);nets.appendChild(r);});
 const sv=$('saved');sv.textContent='';
 if(!s.saved.length)sv.appendChild(dom('div','empty','Nothing saved yet'));
 s.saved.forEach(n=>{const r=dom('div','row');r.appendChild(dom('span','nm',n.s+(n.cur?'  ✓':'')));
  const b=dom('button','mini','Connect');b.onclick=e=>{e.stopPropagation();api('/use',{h:n.h}).then(()=>setTimeout(poll,600));};r.appendChild(b);
  if(!n.builtin){const f=dom('button','mini del','Forget');let armed=false;f.onclick=e=>{e.stopPropagation();if(!armed){armed=true;f.textContent='Sure?';setTimeout(()=>{armed=false;f.textContent='Forget';},3000);}else{api('/forget',{h:n.h}).then(poll);}};r.appendChild(f);}
  else r.appendChild(dom('span','sg','built-in'));
  sv.appendChild(r);});
 $('rescan').disabled=s.scanning;$('rescan').textContent=s.scanning?'Scanning...':'Rescan';
}
async function poll(){try{render(await (await fetch('/state')).json());}catch(e){$('status').className='msg';$('status').textContent='Waiting for MAC... (if the page stays stuck, rejoin the MAC hotspot)';}}
$('rescan').onclick=async()=>{await api('/scan',{});setTimeout(poll,500);};
$('go').onclick=async()=>{const ssid=$('ssid').value.trim();if(!ssid){$('status').className='msg bad';$('status').textContent='Choose a network above or type its name first.';return;}
 const d={ssid:ssid,password:$('pass').value};if(chosenHex&&ssid===chosenName)d.h=chosenHex;
 $('status').className='msg';$('status').textContent='Sent. MAC is connecting to '+ssid+'... if this page disconnects, wait about 10 seconds.';
 await api('/connect',d);setTimeout(poll,1000);};
$('show').onchange=e=>{$('pass').type=e.target.checked?'text':'password';};
poll();setInterval(poll,2000);
</script></body></html>)HTML";

static void touchPortal() { lastPortalActivity = millis(); }

static void sendPage() { touchPortal(); server.send_P(200, "text/html; charset=utf-8", PAGE); }

static String statusText() {
  switch (phase) {
    case PH_SCANNING:   return "Scanning...";
    case PH_SETTLE:
    case PH_CONNECTING: return "Connecting: " + tgtSSID;
    default: break;
  }
  if (hasPending) return "Connecting: " + pendSSID;
  if (WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0)) return "Connected";
  if (lastError.length()) return lastError;
  return "Searching for Wi-Fi...";
}

static void handleState() {
  touchPortal();
  const bool conn = WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
  String cur = conn ? WiFi.SSID() : String("");
  String j; j.reserve(2800);
  j += "{\"ap\":\""; j += jsonEsc(apName);
  j += "\",\"connected\":"; j += conn ? "true" : "false";
  j += ",\"ssid\":\""; j += jsonEsc(cur);
  j += "\",\"ip\":\""; j += conn ? WiFi.localIP().toString() : String("");
  j += "\",\"rssi\":"; j += String(conn ? WiFi.RSSI() : 0);
  j += ",\"busy\":"; j += (phase == PH_SETTLE || phase == PH_CONNECTING || hasPending) ? "true" : "false";
  j += ",\"scanning\":"; j += (phase == PH_SCANNING) ? "true" : "false";
  j += ",\"status\":\""; j += jsonEsc(statusText());
  j += "\",\"error\":\""; j += jsonEsc(lastError);
  j += "\",\"networks\":[";
  for (int i = 0; i < scanCount; i++) {
    if (i) j += ',';
    j += "{\"s\":\""; j += jsonEsc(scanList[i].ssid);
    j += "\",\"h\":\""; j += toHex(scanList[i].ssid);
    j += "\",\"r\":"; j += String(scanList[i].rssi);
    j += ",\"sec\":"; j += (scanList[i].auth != WIFI_AUTH_OPEN) ? "true" : "false";
    j += '}';
  }
  j += "],\"saved\":[";
  bool first = true;
  for (int i = 0; i < knownCount(); i++) {
    String ks, kp; bool builtin = false;
    if (!getKnown(i, ks, kp, &builtin)) continue;
    if (!first) j += ',';
    first = false;
    j += "{\"s\":\""; j += jsonEsc(ks);
    j += "\",\"h\":\""; j += toHex(ks);
    j += "\",\"cur\":"; j += (conn && cur.equalsIgnoreCase(ks)) ? "true" : "false";
    j += ",\"builtin\":"; j += builtin ? "true" : "false";
    j += '}';
  }
  j += "]}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

static void handleScan() {
  touchPortal();
  uiScanRequested = true;
  server.send(200, "text/plain", "ok");
}

static void queueConnect(const String& ssid, const String& pass) {
  pendSSID = ssid;
  pendPass = pass;
  hasPending = true;
  lastError = "";
  Serial.printf("[WiFi] Web page asked to connect to '%s' (password %u chars)\n", ssid.c_str(), (unsigned)pass.length());
}

static void handleConnect() {
  touchPortal();
  String ssid = server.arg("ssid");
  String h = server.arg("h");
  if (h.length()) { String d = fromHex(h); if (d.length()) ssid = d; }
  ssid.trim();
  if (!ssid.length()) { server.send(400, "text/plain", "ssid missing"); return; }
  queueConnect(ssid, server.arg("password"));
  server.send(200, "text/plain", "ok");
}

static void handleUse() {                               // connect to a saved / built-in network
  touchPortal();
  String ssid = fromHex(server.arg("h"));
  for (int k = 0; k < knownCount(); k++) {
    String ks, kp;
    if (getKnown(k, ks, kp) && ks == ssid) { queueConnect(ks, kp); server.send(200, "text/plain", "ok"); return; }
  }
  server.send(404, "text/plain", "unknown network");
}

static void handleForget() {
  touchPortal();
  String ssid = fromHex(server.arg("h"));
  if (ssid.length()) { forgetNet(ssid); Serial.printf("[WiFi] Forgot '%s'\n", ssid.c_str()); }
  server.send(200, "text/plain", "ok");
}

static void startWebPortal() {
  if (!serverStarted) {
    dns.setErrorReplyCode(DNSReplyCode::NoError);
    dns.start(53, "*", WiFi.softAPIP());
    if (!handlersRegistered) {
      server.on("/", HTTP_GET, sendPage);
      server.on("/state", HTTP_GET, handleState);
      server.on("/scan", HTTP_ANY, handleScan);
      server.on("/connect", HTTP_POST, handleConnect);
      server.on("/save", HTTP_POST, handleConnect);      // older page name
      server.on("/use", HTTP_POST, handleUse);
      server.on("/forget", HTTP_POST, handleForget);
      server.on("/generate_204", HTTP_ANY, sendPage);    // captive-portal probes of Android / iOS / Windows
      server.on("/hotspot-detect.html", HTTP_ANY, sendPage);
      server.on("/connecttest.txt", HTTP_ANY, sendPage);
      server.on("/ncsi.txt", HTTP_ANY, sendPage);
      server.on("/fwlink", HTTP_ANY, sendPage);
      server.onNotFound(sendPage);
      handlersRegistered = true;
    }
    server.begin();
    serverStarted = true;
  }
  portalRunning = true;
  touchPortal();
  Serial.printf("[WiFi] CONFIG URL: http://%s\n", WiFi.softAPIP().toString().c_str());
  Serial.printf("[WiFi] Connect phone/Mac to hotspot: %s\n", apName.c_str());
}

static void stopPortal() {
  if (serverStarted) server.stop();
  dns.stop();
  serverStarted = false;
  portalRunning = false;
  portalUserRequested = false;
  apStopAt = 0;
  WiFi.softAPdisconnect(true);
  Serial.println("[WiFi] Setup hotspot closed.");
}

// ---------------- connecting ----------------
static void startScan(ScanPurpose purpose) {
  scanPurpose = purpose;
  int r = WiFi.scanNetworks(true, true);               // asynchronous: the face keeps animating
  if (r == WIFI_SCAN_FAILED) {
    Serial.println("[WiFi] Scan could not start.");
    nextAutoAt = millis() + 5000UL;
    return;
  }
  phase = PH_SCANNING;
  scanStartedAt = millis();
}

static void startConnect(const String& ssid, const String& pass, int channel, bool explicitChoice) {
  tgtSSID = ssid; tgtPass = pass; tgtChannel = channel; tgtExplicit = explicitChoice;
  lastDisconnectReason = -1;
  lastError = "";
  Serial.printf("[WiFi] Attempt #%lu SSID='%s' (len=%u) channel=%d%s\n",
                (unsigned long)(++totalConnectAttempts), ssid.c_str(), (unsigned)ssid.length(), channel,
                explicitChoice ? " [chosen by you]" : "");
  WiFi.mode(portalRunning ? WIFI_AP_STA : WIFI_STA);
  radioTweaks();
  WiFi.setAutoReconnect(false);
  // Older routers advertise WPA/TKIP; lower the minimum so they are accepted. Open networks need OPEN.
  WiFi.setMinSecurity(pass.length() ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN);
  WiFi.disconnect(false, false);
  settleUntil = millis() + 900UL;                      // let the previous STA session settle before begin()
  phase = PH_SETTLE;
}

static void beginConnect() {
  const char* pw = tgtPass.length() ? tgtPass.c_str() : nullptr;
  if (tgtChannel) WiFi.begin(tgtSSID.c_str(), pw, tgtChannel);
  else            WiFi.begin(tgtSSID.c_str(), pw);
  radioTweaks();                                        // some cores reset TX power on begin()
  connectStartedAt = millis();
  phase = PH_CONNECTING;
}

static void onConnected() {
  phase = PH_IDLE;
  lastError = "";
  Serial.printf("[WiFi] CONNECTED! SSID='%s' IP=%s gateway=%s RSSI=%d dBm channel=%d\n",
                WiFi.SSID().c_str(), WiFi.localIP().toString().c_str(), WiFi.gatewayIP().toString().c_str(),
                WiFi.RSSI(), WiFi.channel());
  if (tgtExplicit) {
    rememberNet(tgtSSID, tgtPass);                      // chosen by you and it worked: save + make it the first choice
    Serial.println("[WiFi] Network saved.");
    if (portalRunning) apStopAt = millis() + WIFI_PORTAL_AFTER_CONNECT_MS;   // leave the page open long enough to read "Connected"
  } else {
    int i = findNet(tgtSSID);
    if (i > 0) { moveToFront(i); saveNets(); }          // last used = first choice next time
  }
  touchPortal();
}

static void onConnectFailed() {
  phase = PH_IDLE;
  lastError = errorFromReason(lastDisconnectReason);
  Serial.printf("[WiFi] TIMEOUT reason=%d (%s) -> %s\n", lastDisconnectReason, reasonName(lastDisconnectReason), lastError.c_str());
  WiFi.disconnect(false, false);
  nextAutoAt = millis() + (tgtExplicit ? 3000UL : WIFI_RETRY_MS);   // after a failed choice, fall back to a known network quickly
}

static void pollScan() {
  int n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) {
    if (millis() - scanStartedAt > 15000UL) { WiFi.scanDelete(); phase = PH_IDLE; nextAutoAt = millis() + 5000UL; }
    return;
  }
  phase = PH_IDLE;
  if (n < 0) { nextAutoAt = millis() + 5000UL; return; }
  harvestScan(n);
  WiFi.scanDelete();

  if (scanPurpose == SCAN_FOR_CONNECT && !(WiFi.status() == WL_CONNECTED)) {
    String ssid, pass; int ch = 0;
    if (chooseKnown(ssid, pass, ch)) {
      startConnect(ssid, pass, ch, false);
    } else {
      // none of the known networks was seen: still try the most recently used one (hidden network / weak signal)
      if (getKnown(0, ssid, pass)) {
        Serial.println("[WiFi] No known network seen in the scan; trying the last used one anyway.");
        startConnect(ssid, pass, 0, false);
      } else {
        nextAutoAt = millis() + WIFI_RETRY_MS;
      }
    }
  }
}

// ---------------- public API ----------------
void wifiPortalBegin() {
  WiFi.onEvent(wifiEvent);
  WiFi.persistent(false);
  loadNets();

  WiFi.disconnect(true, true);                         // clear old library state left by another firmware
  delay(250);
  WiFi.setHostname("MAC-Robot");

  // One blocking scan at power-on: tells us which known networks are in range and on which channel,
  // so the setup hotspot can share that channel (with one radio they must match).
  WiFi.mode(WIFI_STA);
  radioTweaks();
  Serial.println("[WiFi] Scanning...");
  int n = WiFi.scanNetworks(false, true);
  harvestScan(n < 0 ? 0 : n);
  WiFi.scanDelete();
  for (int i = 0; i < scanCount; i++)
    Serial.printf("[WiFi]   %-32s ch%-2d %4d dBm %s\n", scanList[i].ssid.c_str(), scanList[i].ch, scanList[i].rssi, authName(scanList[i].auth));

  String ssid, pass; int ch = 0;
  bool seen = chooseKnown(ssid, pass, ch);
  if (!seen) {
    getKnown(0, ssid, pass);
    Serial.printf("[WiFi] None of the %d known network(s) was seen. Will try '%s' anyway.\n", knownCount(), ssid.c_str());
  } else {
    apChannel = ch;
  }

  bool apOK = beginAP();                               // hotspot first: setup works even if the router is unreachable
  startWebPortal();
  if (!apOK) Serial.println("[WiFi] ERROR: SoftAP failed to start.");

  Serial.printf("[WiFi] Startup target: %s\n", ssid.c_str());
  if (ssid.length()) startConnect(ssid, pass, ch, false);
}

void wifiPortalLoop() {
  if (serverStarted) {
    dns.processNextRequest();
    server.handleClient();
  }

  const unsigned long now = millis();
  const bool connected = wifiPortalConnected();
  if (wasConnected && !connected && phase == PH_IDLE) {
    Serial.println("[WiFi] Connection lost. Will look for a known network.");
    nextAutoAt = now + 4000UL;
  }
  wasConnected = connected;

  if (hasPending && (phase == PH_SETTLE || phase == PH_CONNECTING)) phase = PH_IDLE;   // a new choice replaces the attempt in progress

  switch (phase) {
    case PH_SCANNING:
      pollScan();
      break;

    case PH_SETTLE:
      if (now >= settleUntil) beginConnect();
      break;

    case PH_CONNECTING:
      if (connected) onConnected();
      else if (now - connectStartedAt >= WIFI_CONNECT_TIMEOUT_MS) onConnectFailed();
      break;

    case PH_IDLE:
      if (hasPending) {                                // a network chosen on the web page
        hasPending = false;
        int idx = findScan(pendSSID);
        bool fresh = scanDoneAt && (now - scanDoneAt < 10UL * 60UL * 1000UL);
        String ssid = (idx >= 0) ? scanList[idx].ssid : pendSSID;
        startConnect(ssid, pendPass, (idx >= 0 && fresh) ? scanList[idx].ch : 0, true);
      } else if (uiScanRequested) {
        uiScanRequested = false;
        startScan(SCAN_FOR_UI);
      } else if (!connected && now >= nextAutoAt && now - lastDisconnectEventAt >= 2500UL &&
                 WiFi.softAPgetStationNum() == 0) {    // never scan/retry while a phone is using the setup hotspot
        nextAutoAt = now + WIFI_RETRY_MS;
        startScan(SCAN_FOR_CONNECT);
      }
      break;
  }

  // ---- hotspot housekeeping: it never closes while MAC is offline (you may need it) ----
  if (portalRunning && connected && phase == PH_IDLE) {
    if (WiFi.softAPgetStationNum() > 0) touchPortal();
    if (apStopAt && now >= apStopAt) stopPortal();
    else if (now - lastPortalActivity > (portalUserRequested ? WIFI_PORTAL_IDLE_STOP_MS : 5000UL)) stopPortal();
  }
}

bool wifiPortalConnected() {
  return WiFi.status() == WL_CONNECTED && WiFi.localIP() != IPAddress(0, 0, 0, 0);
}

String wifiPortalIP() { return wifiPortalConnected() ? WiFi.localIP().toString() : String("0.0.0.0"); }
String wifiPortalSSID() { return wifiPortalConnected() ? WiFi.SSID() : String(""); }
String wifiPortalAPName() { return apName; }
int wifiPortalDisconnectReason() { return lastDisconnectReason; }
String wifiPortalDisconnectReasonName() { return String(reasonName(lastDisconnectReason)); }

void wifiPortalStartConfig() {
  if (!portalRunning) {
    beginAP();
    startWebPortal();
  }
  portalUserRequested = true;
  apStopAt = 0;
  touchPortal();
  if (!scanCount || millis() - scanDoneAt > 60000UL) uiScanRequested = true;   // fresh list for the web page
}

void wifiPortalStopConfig() {
  if (portalRunning && wifiPortalConnected()) stopPortal();
}

void wifiPortalResetCredentials() {
  prefs.begin("macwifi", false);
  prefs.clear();
  prefs.end();
  netCount = 0;
  for (int i = 0; i < WIFI_MAX_SAVED_NETWORKS; i++) { nets[i].ssid = ""; nets[i].pass = ""; }
  hasPending = false;
  Serial.println("[WiFi] All saved Wi-Fi networks cleared. Only the built-in default remains.");
}

bool wifiPortalApActive() { return portalRunning; }
int wifiPortalClients() { return portalRunning ? WiFi.softAPgetStationNum() : 0; }
int wifiPortalRSSI() { return wifiPortalConnected() ? WiFi.RSSI() : 0; }
String wifiPortalStatus() { return statusText(); }
int wifiPortalSavedCount() { return knownCount(); }
