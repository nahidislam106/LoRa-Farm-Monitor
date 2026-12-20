/*
  FARM MONITOR - single ESP32
  Reads soil moisture, temperature/humidity (DHT) and rain sensor, creates its
  own WiFi network and serves a login-protected dashboard (plain HTML/CSS/JS).

  USE:
    1. Connect phone/laptop to WiFi  "Nahid-Farm"  (password 12345678)
    2. Open  http://192.168.4.1
    3. Login:  admin / 1234   (change WEB_USER / WEB_PASS below)

  Library needed (Library Manager): "DHT sensor library" (Adafruit) + "Adafruit Unified Sensor"
  WebServer / WiFi are built into the ESP32 core. No internet needed - charts are drawn locally.

  WIRING (all sensors on 3.3V)
    DHT22/DHT11  DATA -> GPIO4
    Soil sensor  AOUT -> GPIO34
    Rain sensor  AO   -> GPIO35
    (VCC -> 3V3, GND -> GND for each)

  LoRa (SX1276/78 / Ra-02)  *** 3.3V ONLY - ATTACH THE ANTENNA BEFORE POWER ***
    3.3V->3V3  GND->GND  SCK->GPIO18  MISO->GPIO19  MOSI->GPIO23
    NSS->GPIO5  RST->GPIO14  DIO0->GPIO26

  The ESP32 sends every reading over LoRa too. A second ESP32 + LoRa running
  lora_gateway.ino (same settings) can receive it later. The dashboard works without it.
*/
#include <WiFi.h>
#include <WebServer.h>
#include <SPI.h>
#include <LoRa.h>
#include <DHT.h>

// ---------- Settings ----------
const char* AP_SSID  = "******";
const char* AP_PASS  = "*****";      // min 8 characters
const char* WEB_USER = "******";
const char* WEB_PASS = "*******";

#define DHT_PIN   4
#define DHT_TYPE  DHT22                 // DHT11 if you have the blue one
#define SOIL_PIN  34
#define RAIN_PIN  35

// ---------- LoRa (must match the receiver) ----------
#define LORA_FREQ     433E6             // 433E6 for Ra-02/SX1278; 868E6/915E6 for SX1276 boards
#define LORA_SF       9                 // 7 = fast/short range ... 12 = slow/long range
#define LORA_BW       125E3
#define LORA_CR       5                 // coding rate 4/5
#define LORA_SYNC     0xF3              // private network id
#define LORA_TX_POWER 17                // dBm (2..20)
#define LORA_SS       5
#define LORA_RST      14
#define LORA_DIO0     26
#define NODE_ID       "N1"
#define LORA_INTERVAL_S 15              // seconds between LoRa packets

// Calibration: raw ADC (0..4095). Check "Raw ADC" at the bottom of the page.
#define SOIL_DRY_RAW 3200               // sensor in air
#define SOIL_WET_RAW 1400               // sensor in water
#define RAIN_DRY_RAW 4000               // board dry
#define RAIN_WET_RAW 1500               // board wet

#define SAMPLE_MS 5000                  // one reading every 5 s
#define HIST      120                   // keep last 120 readings (10 min)

// ---------- State ----------
DHT dht(DHT_PIN, DHT_TYPE);
WebServer server(80);

struct Sample { float t, h; uint8_t soil, rain; int16_t ch; uint8_t tx; };
Sample hist[HIST];
int histCount = 0;
int soilRaw = 0, rainRaw = 0;
unsigned long lastSample = 0;
String token = "";                      // current login session

bool loraOk = false;
uint32_t loraSeq = 0, txCount = 0, totalAirMs = 0, lastAirMs = 0;
unsigned long lastTxMs = 0;
char lastPayload[80] = "";
uint8_t loraVer = 0;                    // chip version register, SX127x answers 0x12
unsigned long lastInitTry = 0;

extern const char LOGIN_PAGE[] PROGMEM;
extern const char DASH_PAGE[] PROGMEM;

// ---------- Sensors ----------
int readAvg(int pin) {
  long s = 0;
  for (int i = 0; i < 16; i++) { s += analogRead(pin); delay(2); }
  return s / 16;
}
uint8_t pct(int raw, int dry, int wet) { return constrain(map(raw, dry, wet, 0, 100), 0, 100); }

// ---------- LoRa ----------
// Time on air in ms (Semtech formula, explicit header, CRC on, 8-symbol preamble)
uint32_t loraAirtimeMs(int payloadLen) {
  float tsym = (float)(1 << LORA_SF) / (LORA_BW / 1000.0);       // ms per symbol
  int de = tsym > 16 ? 1 : 0;                                     // low data-rate optimise
  float n = 8 + fmaxf(ceilf((8.0f * payloadLen - 4.0f * LORA_SF + 28 + 16) / (4.0f * (LORA_SF - 2 * de))) * LORA_CR, 0);
  return (uint32_t)((12.25f + n) * tsym + 0.5f);
}

// Reads the module's version register over SPI: a real "is it there?" check
uint8_t loraChipVersion() {
  SPI.beginTransaction(SPISettings(8E6, MSBFIRST, SPI_MODE0));
  digitalWrite(LORA_SS, LOW);
  SPI.transfer(0x42 & 0x7f);
  uint8_t v = SPI.transfer(0);
  digitalWrite(LORA_SS, HIGH);
  SPI.endTransaction();
  return v;
}

void loraInit() {
  lastInitTry = millis();
  LoRa.setPins(LORA_SS, LORA_RST, LORA_DIO0);
  loraOk = LoRa.begin(LORA_FREQ);
  if (!loraOk) { Serial.println("LoRa NOT found - check wiring / 3.3V (dashboard still works)"); return; }
  LoRa.setSpreadingFactor(LORA_SF);
  LoRa.setSignalBandwidth(LORA_BW);
  LoRa.setCodingRate4(LORA_CR);
  LoRa.setSyncWord(LORA_SYNC);
  LoRa.setTxPower(LORA_TX_POWER);
  LoRa.enableCrc();
  LoRa.receive();                       // listen when idle so channel RSSI can be read
  Serial.println("LoRa ready");
}

// packet: ID,seq,temp,hum,soil%,rain%,interval  (same format lora_gateway.ino expects)
void sendLoRaIfDue() {
  if (!loraOk || histCount == 0) return;
  if (txCount > 0 && millis() - lastTxMs < LORA_INTERVAL_S * 1000UL - 200) return;
  Sample& v = hist[histCount - 1];
  int len = snprintf(lastPayload, sizeof(lastPayload), "%s,%lu,%.1f,%.1f,%d,%d,%d",
                     NODE_ID, (unsigned long)loraSeq, v.t, v.h, v.soil, v.rain, LORA_INTERVAL_S);
  LoRa.beginPacket();
  LoRa.print(lastPayload);
  LoRa.endPacket();                     // blocks ~0.2-0.4 s while transmitting
  LoRa.receive();
  v.tx = 1;
  lastAirMs = loraAirtimeMs(len);
  totalAirMs += lastAirMs;
  loraSeq++; txCount++; lastTxMs = millis();
  Serial.printf("LoRa TX: %s (%lu ms on air)\n", lastPayload, (unsigned long)lastAirMs);
}

void sample() {
  float t = dht.readTemperature(), h = dht.readHumidity();
  if (isnan(t)) t = -99;
  if (isnan(h)) h = -99;
  soilRaw = readAvg(SOIL_PIN);
  rainRaw = readAvg(RAIN_PIN);
  if (histCount == HIST) { memmove(&hist[0], &hist[1], sizeof(Sample) * (HIST - 1)); histCount--; }
  loraVer = loraChipVersion();                         // live check every sample
  if (loraVer != 0x12) {
    loraOk = false;
    if (millis() - lastInitTry > 10000) loraInit();    // auto-retry (e.g. loose wire)
  } else if (!loraOk) loraInit();
  int16_t ch = loraOk ? LoRa.rssi() : 0;               // channel noise level, dBm
  hist[histCount++] = { t, h, pct(soilRaw, SOIL_DRY_RAW, SOIL_WET_RAW), pct(rainRaw, RAIN_DRY_RAW, RAIN_WET_RAW), ch, 0 };
  Serial.printf("T=%.1f H=%.1f soil=%d%% (raw %d) rain=%d%% (raw %d)\n",
                t, h, hist[histCount-1].soil, soilRaw, hist[histCount-1].rain, rainRaw);
  sendLoRaIfDue();
}

// ---------- Auth ----------
bool authed() {
  if (token.length() == 0) return false;
  return server.header("Cookie").indexOf("sid=" + token) >= 0;
}

void handleRoot() {
  server.sendHeader("Cache-Control", "no-store");
  server.send_P(200, "text/html", authed() ? DASH_PAGE : LOGIN_PAGE);
}

void handleLogin() {
  if (server.arg("u") == WEB_USER && server.arg("p") == WEB_PASS) {
    char buf[33];
    for (int i = 0; i < 4; i++) snprintf(buf + i * 8, 9, "%08x", esp_random());
    token = String(buf);
    server.sendHeader("Set-Cookie", "sid=" + token + "; Path=/; HttpOnly; SameSite=Strict");
    server.send(200, "text/plain", "ok");
  } else {
    delay(800);                         // slow down password guessing
    server.send(401, "text/plain", "bad");
  }
}

void handleLogout() {
  token = "";
  server.sendHeader("Set-Cookie", "sid=; Path=/; Max-Age=0");
  server.sendHeader("Location", "/");
  server.send(302);
}

String arr(int which) {
  String s = "[";
  for (int i = 0; i < histCount; i++) {
    if (i) s += ",";
    switch (which) {
      case 0: s += hist[i].t <= -90 ? String("null") : String(hist[i].t, 1); break;
      case 1: s += hist[i].h <= -90 ? String("null") : String(hist[i].h, 1); break;
      case 2: s += hist[i].soil; break;
      case 3: s += hist[i].rain; break;
      case 4: s += hist[i].ch == 0 ? String("null") : String(hist[i].ch); break;
      default: s += hist[i].tx; break;
    }
  }
  return s + "]";
}

void handleData() {
  if (!authed()) { server.send(401, "text/plain", "login"); return; }
  String j; j.reserve(3000);
  j += "{\"iv\":"; j += SAMPLE_MS / 1000;
  j += ",\"up\":"; j += millis() / 1000;
  j += ",\"rawSoil\":"; j += soilRaw;
  j += ",\"rawRain\":"; j += rainRaw;
  j += ",\"lora\":{\"ok\":"; j += loraOk ? "true" : "false";
  j += ",\"ver\":\"0x"; j += String(loraVer, HEX); j += "\"";
  j += ",\"tx\":"; j += txCount;
  j += ",\"age\":"; j += txCount ? (millis() - lastTxMs) : 0;
  j += ",\"air\":"; j += lastAirMs;
  j += ",\"tot\":"; j += totalAirMs;
  j += ",\"f\":"; j += String(LORA_FREQ / 1E6, 1);
  j += ",\"sf\":"; j += LORA_SF;
  j += ",\"bw\":"; j += (int)(LORA_BW / 1000);
  j += ",\"cr\":"; j += LORA_CR;
  j += ",\"sw\":\"0x"; j += String(LORA_SYNC, HEX);
  j += "\",\"pw\":"; j += LORA_TX_POWER;
  j += ",\"iv\":"; j += LORA_INTERVAL_S;
  j += ",\"pl\":\""; j += lastPayload; j += "\"}";
  j += ",\"t\":" + arr(0) + ",\"h\":" + arr(1) + ",\"s\":" + arr(2) + ",\"r\":" + arr(3) + ",\"ch\":" + arr(4) + ",\"x\":" + arr(5) + "}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json", j);
}

// ---------- Setup / loop ----------
void setup() {
  Serial.begin(115200);
  analogReadResolution(12);
  dht.begin();
  loraInit();

  WiFi.softAP(AP_SSID, AP_PASS);
  Serial.print("Open http://"); Serial.println(WiFi.softAPIP());

  const char* keys[] = { "Cookie" };
  server.collectHeaders(keys, 1);
  server.on("/", handleRoot);
  server.on("/login", HTTP_POST, handleLogin);
  server.on("/logout", handleLogout);
  server.on("/data", handleData);
  server.begin();

  delay(2000);                          // DHT warm-up
  sample();
  lastSample = millis();
}

void loop() {
  server.handleClient();
  if (millis() - lastSample >= SAMPLE_MS) { lastSample = millis(); sample(); }
}

// ======================= LOGIN PAGE =======================
const char LOGIN_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Farm Monitor - Login</title>
<style>
*{box-sizing:border-box}body{margin:0;min-height:100vh;display:grid;place-items:center;background:radial-gradient(circle at 30% 20%,#17324a,#0b121a 70%);font:15px system-ui,sans-serif;color:#e8eef4}
form{width:min(340px,90vw);background:#151f2b;border:1px solid #263544;border-radius:16px;padding:26px;box-shadow:0 20px 50px #0008}
h1{font-size:20px;margin:0 0 4px}p{margin:0 0 18px;color:#8a9bab;font-size:13px}
label{display:block;font-size:12px;color:#8a9bab;margin:12px 0 4px}
input{width:100%;padding:11px 12px;border-radius:10px;border:1px solid #263544;background:#0b121a;color:#e8eef4;font-size:15px;outline:none}
input:focus{border-color:#4aa8ff}
button{width:100%;margin-top:18px;padding:12px;border:0;border-radius:10px;background:linear-gradient(135deg,#4aa8ff,#6f7bff);color:#fff;font-size:15px;font-weight:600;cursor:pointer}
#e{color:#ef5b5b;font-size:13px;min-height:18px;margin-top:10px}
</style></head><body>
<form id="f"><h1>🌱 Farm Monitor</h1><p>Sign in to view live sensor data</p>
<label>Username</label><input id="u" autocomplete="username" autofocus>
<label>Password</label><input id="p" type="password" autocomplete="current-password">
<div id="e"></div><button>Sign in</button></form>
<script>
document.getElementById('f').onsubmit=async ev=>{
 ev.preventDefault();const e=document.getElementById('e');e.textContent='';
 try{
  const r=await fetch('/login',{method:'POST',body:new URLSearchParams({u:document.getElementById('u').value,p:document.getElementById('p').value})});
  if(r.ok)location.reload();else e.textContent='Wrong username or password';
 }catch(x){e.textContent='Connection error'}
};
</script></body></html>
)rawliteral";

// ======================= DASHBOARD PAGE =======================
const char DASH_PAGE[] PROGMEM = R"rawliteral(
<!DOCTYPE html><html lang="en"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Farm Monitor</title>
<style>
:root{--bg:#0b121a;--card:#151f2b;--line:#263544;--tx:#e8eef4;--mut:#8a9bab;--ok:#3ecf8e;--warn:#f5b942;--bad:#ef5b5b;--blue:#4aa8ff}
*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--tx);font:15px system-ui,sans-serif;padding:14px;max-width:1100px;margin:auto}
header{display:flex;align-items:center;justify-content:space-between;gap:10px;margin-bottom:14px}
h1{font-size:19px;margin:0}.sub{color:var(--mut);font-size:12px;display:flex;align-items:center;gap:6px;margin-top:3px}
.dot{width:8px;height:8px;border-radius:50%;background:var(--bad)}.dot.on{background:var(--ok);box-shadow:0 0 8px var(--ok)}
a.out{color:var(--mut);text-decoration:none;border:1px solid var(--line);padding:7px 12px;border-radius:9px;font-size:13px}
a.out:hover{color:var(--tx);border-color:var(--mut)}
.grid{display:grid;gap:12px;grid-template-columns:repeat(auto-fit,minmax(230px,1fr));margin-bottom:12px}
.g2{grid-template-columns:repeat(auto-fit,minmax(320px,1fr))}.g3{grid-template-columns:repeat(auto-fit,minmax(240px,1fr))}
.card{background:var(--card);border:1px solid var(--line);border-radius:14px;padding:14px}
.lbl{color:var(--mut);font-size:12px;text-transform:uppercase;letter-spacing:.05em;display:flex;justify-content:space-between;align-items:center}
.val{font-size:34px;font-weight:700;margin:6px 0 2px}.val small{font-size:15px;color:var(--mut);font-weight:400}
.chip{font-size:11px;font-weight:700;padding:3px 8px;border-radius:20px;background:#ffffff14}
canvas{width:100%;display:block}.tall{height:220px;margin-top:8px}.sq{height:170px;margin-top:6px}
.leg{display:flex;gap:14px;flex-wrap:wrap;font-size:12px;color:var(--mut);margin-top:6px}.leg i{display:inline-block;width:10px;height:10px;border-radius:3px;margin-right:5px;vertical-align:-1px}
.tb{width:100%;border-collapse:collapse;margin-top:6px}.tb td{padding:7px 0;border-bottom:1px solid var(--line)}.tb td:last-child{text-align:right;font-variant-numeric:tabular-nums}
.pl{font-family:ui-monospace,monospace;font-size:12px;background:#0b121a;border:1px solid var(--line);border-radius:8px;padding:8px;margin-top:10px;word-break:break-all;color:#9fd3ff}
details{border-top:1px solid var(--line);padding:9px 0}summary{cursor:pointer;font-weight:600;font-size:14px}details ul{margin:8px 0 0;padding-left:18px;color:#c5d1dc;line-height:1.55;font-size:13px}
code{background:#0b121a;padding:1px 5px;border-radius:4px;font-size:12px}
.pb{height:6px;background:var(--line);border-radius:4px;margin-top:8px;overflow:hidden}.pb i{display:block;height:100%;width:0;background:var(--blue);transition:width .4s}
.sf{display:flex;gap:4px;margin-top:10px}.sf span{flex:1;text-align:center;font-size:11px;padding:5px 0;border-radius:6px;background:#ffffff0d;color:var(--mut)}.sf span.on{background:var(--blue);color:#06182a;font-weight:700}
.hint{background:#ef5b5b1f;border:1px solid #ef5b5b55;color:#ffb3b3;border-radius:10px;padding:9px 12px;font-size:13px;margin-bottom:10px}
.foot{color:var(--mut);font-size:12px;text-align:center;margin-top:14px}
</style></head><body>
<header><div><h1>🌱 Farm Monitor</h1><div class="sub"><span class="dot" id="dot"></span><span id="st">connecting…</span> · up <span id="up">--</span></div></div><a class="out" href="/logout">Logout</a></header>

<div class="lbl" style="margin:2px 2px 8px;font-size:14px"><b>LoRa module</b><span class="chip" id="lS"></span></div>
<div class="hint" id="lHint" style="display:none">Module not responding. Check 3.3V, the antenna and the wiring (NSS to D5, RST to D14, SCK/MISO/MOSI to D18/D19/D23). Retrying every 10 s.</div>
<div class="grid">
 <div class="card"><div class="lbl">Packets sent</div><div class="val"><span id="lTx">--</span></div></div>
 <div class="card"><div class="lbl">Last packet</div><div class="val" style="font-size:22px"><span id="lAge">--</span></div><div class="pb"><i id="lBar"></i></div></div>
 <div class="card"><div class="lbl">Airtime per packet</div><div class="val"><span id="lAir">--</span></div></div>
 <div class="card"><div class="lbl">Chip version</div><div class="val"><span id="lVer">--</span></div><div class="lbl" style="margin-top:2px">SX127x reports 0x12</div></div>
</div>
<div class="grid g2">
 <div class="card"><div class="lbl">Channel RSSI<span id="lCh">--</span></div><canvas id="cCh" class="tall"></canvas><div class="lbl" style="margin-top:4px">Noise level the module hears (dBm)</div></div>
 <div class="card"><div class="lbl">Packets sent per minute</div><canvas id="cPk" class="tall"></canvas><div class="lbl" style="margin-top:4px">Expected: 4 per minute</div></div>
</div>
<div class="grid g3">
 <div class="card"><div class="lbl">Duty cycle</div><canvas id="dDuty" class="sq"></canvas><div class="lbl" style="justify-content:center"><span id="lDuty">--</span></div></div>
 <div class="card"><div class="lbl">TX power</div><canvas id="dPw" class="sq"></canvas><div class="lbl" style="justify-content:center">max 20 dBm</div></div>
 <div class="card"><div class="lbl">Radio settings</div>
  <table class="tb"><tr><td>Frequency</td><td id="lF">--</td></tr><tr><td>Bandwidth</td><td id="lBw">--</td></tr><tr><td>Coding rate</td><td id="lCr">--</td></tr><tr><td>Sync word</td><td id="lSw">--</td></tr></table>
  <div class="sf" id="sfm"></div><div class="lbl" style="margin-top:4px">Spreading factor: SF7 fast, SF12 far</div></div>
</div>
<div class="card" style="margin-bottom:14px"><div class="lbl">Last payload sent</div><div class="pl" id="lPl">--</div>
 <details><summary>Using the LoRa module properly</summary><ul>
  <li><b>Attach the antenna first.</b> Transmitting without one can damage the module.</li>
  <li><b>3.3 V only.</b> SX127x pins are not 5 V tolerant.</li>
  <li>Receiver must match: frequency, SF, bandwidth, coding rate and sync word.</li>
  <li>Higher SF gives longer range but longer airtime. Keep duty cycle near 1% or less.</li>
  <li>Antenna vertical, high up, away from metal and walls.</li></ul></details>
</div>

<div class="grid">
 <div class="card"><div class="lbl">Temperature <span class="chip" id="tS"></span></div><div class="val"><span id="t">--</span><small> °C</small></div></div>
 <div class="card"><div class="lbl">Humidity <span class="chip" id="hS"></span></div><div class="val"><span id="h">--</span><small> %</small></div></div>
 <div class="card"><div class="lbl">Soil moisture <span class="chip" id="sS"></span></div><div class="val"><span id="s">--</span><small> %</small></div></div>
 <div class="card"><div class="lbl">Rain <span class="chip" id="rS"></span></div><div class="val"><span id="r">--</span><small> %</small></div></div>
</div>

<div class="grid g2">
 <div class="card"><div class="lbl">Temperature &amp; humidity</div><canvas id="c1" class="tall"></canvas>
  <div class="leg"><span><i style="background:#ff8a4c"></i>Temperature °C</span><span><i style="background:#4aa8ff"></i>Humidity %</span></div></div>
 <div class="card"><div class="lbl">Soil moisture &amp; rain</div><canvas id="c2" class="tall"></canvas>
  <div class="leg"><span><i style="background:#6fd08c"></i>Soil %</span><span><i style="background:#8b7bff"></i>Rain %</span></div></div>
</div>

<div class="grid g3">
 <div class="card"><div class="lbl">Soil moisture level</div><canvas id="d1" class="sq"></canvas></div>
 <div class="card"><div class="lbl">Rain level</div><canvas id="d2" class="sq"></canvas></div>
 <div class="card"><div class="lbl">Soil condition (last 10 min)</div><canvas id="p1" class="sq"></canvas><div class="leg" id="pl"></div></div>
</div>

<div class="card"><div class="lbl">Rain intensity – last 24 readings</div><canvas id="b1" class="tall" style="height:150px"></canvas></div>

<div class="foot">Raw ADC – soil: <span id="rs">--</span> · rain: <span id="rr">--</span> (use these to calibrate the sensors)</div>

<script>
const $=id=>document.getElementById(id);
const C={mut:'#8a9bab',grid:'#263544',bg:'#151f2b'};
let D=null,IV=5;
function prep(c){const d=window.devicePixelRatio||1,w=c.clientWidth,h=c.clientHeight;c.width=w*d;c.height=h*d;const x=c.getContext('2d');x.setTransform(d,0,0,d,0,0);x.clearRect(0,0,w,h);return[x,w,h]}

function lineChart(id,series,fMin,fMax){
 const[x,w,h]=prep($(id));const L=30,R=8,T=8,B=20,pw=w-L-R,ph=h-T-B;
 let v=[];series.forEach(s=>s.d.forEach(n=>{if(n!==null)v.push(n)}));
 let mn=fMin!==undefined?fMin:(v.length?Math.min(...v):0),mx=fMax!==undefined?fMax:(v.length?Math.max(...v):1);
 if(fMin===undefined&&mx-mn<2){mx+=1;mn-=1}
 x.font='11px system-ui';x.textAlign='right';x.textBaseline='middle';
 for(let i=0;i<=4;i++){const y=T+ph*i/4;x.strokeStyle=C.grid;x.lineWidth=1;x.beginPath();x.moveTo(L,y);x.lineTo(w-R,y);x.stroke();x.fillStyle=C.mut;x.fillText(Math.round(mx-(mx-mn)*i/4),L-5,y)}
 const n=Math.max(...series.map(s=>s.d.length));
 x.textBaseline='alphabetic';x.textAlign='left';x.fillStyle=C.mut;x.fillText(n>1?'-'+(n*IV/60).toFixed(1)+' min':'',L,h-4);x.textAlign='right';x.fillText('now',w-R,h-4);
 if(n<2)return;
 series.forEach(s=>{
  const X=i=>L+pw*i/(n-1),Y=val=>T+ph*(1-(val-mn)/(mx-mn));
  x.strokeStyle=s.c;x.lineWidth=2;x.lineJoin='round';x.beginPath();let pen=false;
  s.d.forEach((val,i)=>{if(val===null){pen=false;return}if(pen)x.lineTo(X(i),Y(val));else x.moveTo(X(i),Y(val));pen=true});
  x.stroke();
  if(!s.d.includes(null)){
   const g=x.createLinearGradient(0,T,0,T+ph);g.addColorStop(0,s.c+'55');g.addColorStop(1,s.c+'00');
   x.lineTo(X(n-1),T+ph);x.lineTo(X(0),T+ph);x.closePath();x.fillStyle=g;x.fill();
  }
 });
}

function donut(id,p,color,sub){
 const[x,w,h]=prep($(id));const cx=w/2,cy=h/2,r=Math.min(w,h)/2-12;
 x.lineWidth=14;x.lineCap='round';x.strokeStyle=C.grid;x.beginPath();x.arc(cx,cy,r,0,Math.PI*2);x.stroke();
 if(p>0){x.strokeStyle=color;x.beginPath();x.arc(cx,cy,r,-Math.PI/2,-Math.PI/2+Math.PI*2*p/100);x.stroke()}
 x.fillStyle='#e8eef4';x.textAlign='center';x.font='700 28px system-ui';x.textBaseline='middle';x.fillText(p+'%',cx,cy-6);
 x.fillStyle=C.mut;x.font='12px system-ui';x.fillText(sub,cx,cy+18);
}

function pie(id,legId,sl){
 const[x,w,h]=prep($(id));const cx=w/2,cy=h/2,r=Math.min(w,h)/2-6;
 const tot=sl.reduce((a,s)=>a+s.v,0);
 if(!tot){x.strokeStyle=C.grid;x.lineWidth=2;x.beginPath();x.arc(cx,cy,r,0,7);x.stroke();$(legId).innerHTML='';return}
 let a=-Math.PI/2;
 sl.forEach(s=>{if(!s.v)return;const b=a+Math.PI*2*s.v/tot;x.fillStyle=s.c;x.beginPath();x.moveTo(cx,cy);x.arc(cx,cy,r,a,b);x.closePath();x.fill();x.strokeStyle=C.bg;x.lineWidth=2;x.stroke();a=b});
 $(legId).innerHTML=sl.map(s=>'<span><i style="background:'+s.c+'"></i>'+s.n+' '+Math.round(s.v/tot*100)+'%</span>').join('');
}

function bars(id,arr,color){
 const[x,w,h]=prep($(id));const a=arr.slice(-24),L=30,R=6,T=8,B=6,pw=w-L-R,ph=h-T-B;
 x.font='11px system-ui';x.textAlign='right';x.textBaseline='middle';
 [0,50,100].forEach(v=>{const y=T+ph*(1-v/100);x.strokeStyle=C.grid;x.lineWidth=1;x.beginPath();x.moveTo(L,y);x.lineTo(w-R,y);x.stroke();x.fillStyle=C.mut;x.fillText(v,L-5,y)});
 if(!a.length)return;const bw=pw/a.length,g=Math.min(4,bw*.25);
 a.forEach((v,i)=>{const bh=Math.max(2,ph*v/100),X=L+i*bw+g/2,Y=T+ph-bh;x.fillStyle=color;x.beginPath();
  if(x.roundRect)x.roundRect(X,Y,bw-g,bh,3);else x.rect(X,Y,bw-g,bh);x.fill()});
}

function bars2(id,arr,color,mx){
 const[x,w,h]=prep($(id));const L=28,R=4,T=8,B=16,pw=w-L-R,ph=h-T-B;
 x.font='11px system-ui';x.textAlign='right';x.textBaseline='middle';
 [0,mx/2,mx].forEach(v=>{const y=T+ph*(1-v/mx);x.strokeStyle=C.grid;x.lineWidth=1;x.beginPath();x.moveTo(L,y);x.lineTo(w-R,y);x.stroke();x.fillStyle=C.mut;x.fillText(Math.round(v),L-5,y)});
 const bw=pw/arr.length;
 arr.forEach((v,i)=>{const bh=Math.max(v?2:0,ph*Math.min(v,mx)/mx);x.fillStyle=color;x.beginPath();if(x.roundRect)x.roundRect(L+i*bw+2,T+ph-bh,bw-4,bh,3);else x.rect(L+i*bw+2,T+ph-bh,bw-4,bh);x.fill()});
 x.textAlign='left';x.textBaseline='alphabetic';x.fillStyle=C.mut;x.fillText('-'+arr.length+' min',L,h-3);x.textAlign='right';x.fillText('now',w-R,h-3);
}
function chip(id,txt,col){const e=$(id);e.textContent=txt;e.style.color=col;e.style.background=col+'22'}
const OK='#3ecf8e',WARN='#f5b942',BAD='#ef5b5b',BLUE='#4aa8ff';
const last=a=>a.length?a[a.length-1]:null;
function fmtUp(s){return s<60?s+'s':s<3600?Math.floor(s/60)+'m':Math.floor(s/3600)+'h '+Math.floor(s%3600/60)+'m'}

function render(){
 if(!D)return;IV=D.iv;
 const t=last(D.t),h=last(D.h),s=last(D.s),r=last(D.r);
 $('t').textContent=t===null?'ERR':t;$('h').textContent=h===null?'ERR':h;$('s').textContent=s;$('r').textContent=r;
 chip('tS',t===null?'sensor error':t>35?'Hot':t<15?'Cool':'Normal',t===null||t>35?BAD:t<15?WARN:OK);
 chip('hS',h===null?'sensor error':h>85?'Very humid':h<30?'Dry air':'Normal',h===null?BAD:(h>85||h<30)?WARN:OK);
 chip('sS',s<30?'Dry – irrigate':s>70?'Wet':'Good',s<30?BAD:s>70?BLUE:OK);
 chip('rS',r>60?'Raining':r>15?'Light rain':'No rain',r>15?BLUE:OK);
 $('up').textContent=fmtUp(D.up);$('rs').textContent=D.rawSoil;$('rr').textContent=D.rawRain;
 lineChart('c1',[{d:D.t,c:'#ff8a4c'},{d:D.h,c:'#4aa8ff'}]);
 lineChart('c2',[{d:D.s,c:'#6fd08c'},{d:D.r,c:'#8b7bff'}],0,100);
 donut('d1',s,s<30?BAD:s>70?BLUE:OK,'soil');
 donut('d2',r,'#8b7bff','rain');
 pie('p1','pl',[{n:'Dry',v:D.s.filter(v=>v<30).length,c:BAD},{n:'Good',v:D.s.filter(v=>v>=30&&v<=70).length,c:OK},{n:'Wet',v:D.s.filter(v=>v>70).length,c:BLUE}]);
 bars('b1',D.r,'#8b7bff');
 const L=D.lora;
 if(L){
  chip('lS',L.ok?'Connected':'Not detected',L.ok?OK:BAD);
  $('lHint').style.display=L.ok?'none':'block';
  $('lTx').textContent=L.tx;
  $('lAge').textContent=L.tx?fmtUp(Math.round(L.age/1000))+' ago':'--';
  $('lBar').style.width=(L.tx?Math.min(100,L.age/(L.iv*1000)*100):0)+'%';
  $('lAir').textContent=L.air+' ms';
  $('lVer').textContent=L.ver;
  const duty=D.up?L.tot/(D.up*1000)*100:0;
  $('lDuty').textContent=duty.toFixed(2)+' % of airtime used';
  $('lF').textContent=L.f+' MHz';$('lBw').textContent=L.bw+' kHz';$('lCr').textContent='4/'+L.cr;$('lSw').textContent=L.sw;
  $('sfm').innerHTML=[7,8,9,10,11,12].map(n=>'<span class="'+(n==L.sf?'on':'')+'">'+n+'</span>').join('');
  $('lPl').textContent=L.pl||'--';
  const cl=D.ch.filter(v=>v!==null);$('lCh').textContent=cl.length?cl[cl.length-1]+' dBm':'--';
  lineChart('cCh',[{d:D.ch,c:'#4aa8ff'}],-140,-40);
  const ppm=[];for(let i=9;i>=0;i--){const e=D.x.length-12*i;ppm.push(e>0?D.x.slice(Math.max(0,e-12),e).reduce((a,b)=>a+b,0):0)}
  bars2('cPk',ppm,'#4aa8ff',6);
  donut('dDuty',Math.min(100,Math.round(duty*100)),duty>0.8?BAD:duty>0.5?WARN:OK,'of 1% limit');
  donut('dPw',Math.round(L.pw/20*100),'#8b7bff',L.pw+' dBm');
 }
}

async function tick(){
 try{
  const r=await fetch('/data',{cache:'no-store'});
  if(r.status==401){location.reload();return}
  D=await r.json();$('dot').className='dot on';$('st').textContent='live';render();
 }catch(e){$('dot').className='dot';$('st').textContent='offline'}
}
window.addEventListener('resize',render);
tick();setInterval(tick,3000);
</script></body></html>
)rawliteral";
