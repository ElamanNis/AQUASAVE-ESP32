/* AquaSave — Final MVP with SOS + Motivation phrases
   Pins (unchanged):
     I2C SDA = 21, SCL = 27 (LCD 16x2)
     TRIG = 32, ECHO = 34
     FLOW = 33 (interrupt)
     PUMP = 26 (relay)
   Session limit = 5 L (can be bypassed with SOS)
*/

#include <WiFi.h>
#include <WebServer.h>
#include <Wire.h>
#include <LiquidCrystal_I2C.h>
#include <EEPROM.h>

// ====== HW PINS (DO NOT CHANGE) ======
#define I2C_SDA 21
#define I2C_SCL 27
#define TRIG_PIN 32
#define ECHO_PIN 34
#define FLOW_PIN 33
#define PUMP_PIN 26

// ====== CONFIG ======
const char* AP_SSID = "AquaSave-ESP32";
const char* AP_PASS = "12345678";

LiquidCrystal_I2C lcd(0x27, 16, 2);
WebServer server(80);

// Flow calibration (set to your sensor)
float PULSES_PER_LITER = 450.0f; // calibrate this

const float SESSION_LIMIT_ML = 5000.0f; // 5L
const float LITERS_PER_KID = 2.0f;      // gamification
const float HAND_ON_CM = 10.0f;
const float HAND_OFF_CM = 15.0f;
const unsigned long HAND_OFF_DELAY_MS = 800;
const unsigned long FLOW_NO_PULSE_TIMEOUT_MS = 4000;
const unsigned long STATUS_UPDATE_MS = 1000;

// EEPROM layout
#define EEPROM_SIZE 2048
#define MAGIC_ADDR 0
#define MAGIC_VAL 0xA5A5
#define MAX_USERS 24

struct UserRec {
  char name[16];
  float totalML;
  uint32_t sessions;
  uint16_t bonusPoints; // accumulated bonus points
  uint8_t streak;       // consecutive efficient sessions
};

UserRec users[MAX_USERS];

// ========== STATE ===========
volatile uint32_t flowPulses = 0;
portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;

String activeUser = "";
bool armed = false;
bool pumpOn = false;
float sessionML = 0.0f;
unsigned long lastHandMs = 0;
unsigned long lastPulseMs = 0;
unsigned long lastCalcMs = 0;
unsigned long lastLcdMs = 0;

// Flags
bool bonusEnabled = true;
bool sosEnabled = false; // NEW: SOS (remove limit) flag

// ====== HELPERS: EEPROM LOAD / SAVE ======
void eepromLoad() {
  EEPROM.begin(EEPROM_SIZE);
  uint16_t magic = 0;
  EEPROM.get(MAGIC_ADDR, magic);
  if (magic != MAGIC_VAL) {
    // init
    for (int i=0;i<MAX_USERS;i++){
      users[i].name[0]=0;
      users[i].totalML=0;
      users[i].sessions=0;
      users[i].bonusPoints=0;
      users[i].streak=0;
    }
    EEPROM.put(MAGIC_ADDR, (uint16_t)MAGIC_VAL);
    EEPROM.put(MAGIC_ADDR + 2, users);
    // store flags: bonusEnabled, sosEnabled
    uint8_t flags = (bonusEnabled?1:0) | (sosEnabled?2:0);
    EEPROM.put(MAGIC_ADDR + 2 + sizeof(users), flags);
    EEPROM.commit();
  } else {
    EEPROM.get(MAGIC_ADDR + 2, users);
    uint8_t flags = 1;
    EEPROM.get(MAGIC_ADDR + 2 + sizeof(users), flags);
    bonusEnabled = (flags & 1);
    sosEnabled = (flags & 2);
  }
}

void eepromSaveUsersAndFlags() {
  uint8_t flags = (bonusEnabled?1:0) | (sosEnabled?2:0);
  EEPROM.put(MAGIC_ADDR + 2, users);
  EEPROM.put(MAGIC_ADDR + 2 + sizeof(users), flags);
  EEPROM.commit();
}

// ====== USER HELPERS ======
int findUserIndex(const String& name) {
  for (int i=0;i<MAX_USERS;i++){
    if (users[i].name[0]==0) continue;
    String s = String(users[i].name);
    if (s.equalsIgnoreCase(name)) return i;
  }
  return -1;
}
int findFreeUserSlot() {
  for (int i=0;i<MAX_USERS;i++){
    if (users[i].name[0]==0) return i;
  }
  return -1;
}
void ensureUserExists(const String& name) {
  int idx = findUserIndex(name);
  if (idx < 0) {
    int f = findFreeUserSlot();
    if (f >= 0) {
      memset(&users[f],0,sizeof(UserRec));
      name.toCharArray(users[f].name, sizeof(users[f].name));
      users[f].totalML = 0.0f;
      users[f].sessions = 0;
      users[f].bonusPoints = 0;
      users[f].streak = 0;
      eepromSaveUsersAndFlags();
    }
  }
}

// ====== PUMP CONTROL ======
void pumpWrite(bool on) {
  digitalWrite(PUMP_PIN, on ? HIGH : LOW); // assume active HIGH relay
}
void pumpStart() {
  if (!pumpOn) {
    pumpOn = true;
    pumpWrite(true);
    portENTER_CRITICAL(&mux);
    flowPulses = 0;
    portEXIT_CRITICAL(&mux);
    lastPulseMs = millis();
  }
}
void pumpStop() {
  if (pumpOn) {
    pumpOn = false;
    pumpWrite(false);
    // collect leftover pulses
    portENTER_CRITICAL(&mux);
    uint32_t p = flowPulses;
    flowPulses = 0;
    portEXIT_CRITICAL(&mux);
    if (p > 0) {
      float ml = (p * 1000.0f) / PULSES_PER_LITER;
      sessionML += ml;
    }
  }
}

// ====== FLOW ISR ======
void IRAM_ATTR onFlowPulse() {
  portENTER_CRITICAL_ISR(&mux);
  flowPulses++;
  lastPulseMs = millis();
  portEXIT_CRITICAL_ISR(&mux);
}

// ====== ULTRASONIC ======
long measureCM() {
  digitalWrite(TRIG_PIN, LOW);
  delayMicroseconds(2);
  digitalWrite(TRIG_PIN, HIGH);
  delayMicroseconds(10);
  digitalWrite(TRIG_PIN, LOW);
  unsigned long dur = pulseIn(ECHO_PIN, HIGH, 30000);
  if (dur == 0) return -1;
  return (long)(dur * 0.0343 / 2.0);
}

// ====== CALC FLOW PERIODIC ======
void calcFlowIfNeeded() {
  unsigned long now = millis();
  if (now - lastCalcMs < STATUS_UPDATE_MS) return;
  lastCalcMs = now;

  portENTER_CRITICAL(&mux);
  uint32_t p = flowPulses;
  flowPulses = 0;
  portEXIT_CRITICAL(&mux);

  if (p > 0) {
    float ml = (p * 1000.0f) / PULSES_PER_LITER;
    sessionML += ml;
  }
}

// ====== FINALIZE SESSION ======
void finalizeSessionAndSave() {
  if (activeUser.length()==0) return;
  int idx = findUserIndex(activeUser);
  if (idx < 0) {
    ensureUserExists(activeUser);
    idx = findUserIndex(activeUser);
    if (idx < 0) return;
  }
  users[idx].totalML += sessionML;
  users[idx].sessions += 1;

  if (bonusEnabled) {
    if (sessionML <= 2000.0f) {
      users[idx].bonusPoints += 10;
      users[idx].streak = min(255, users[idx].streak + 1);
      if (users[idx].streak % 3 == 0) users[idx].bonusPoints += 10;
    } else {
      users[idx].streak = 0;
    }
  }

  eepromSaveUsersAndFlags();
}

// ====== LCD ======
void lcdShow() {
  unsigned long now = millis();
  if (now - lastLcdMs < 300) return;
  lastLcdMs = now;

  lcd.clear();
  if (activeUser.length()==0) {
    lcd.setCursor(0,0); lcd.print("Open Web: 192.168.4.1");
    lcd.setCursor(0,1); lcd.print("SSID: AquaSave-ESP32");
    return;
  }
  lcd.setCursor(0,0);
  String u = activeUser;
  if (u.length() > 10) u = u.substring(0,10);
  lcd.print(u);
  lcd.print(" ");
  char buf[16];
  snprintf(buf, sizeof(buf), "%.2fL", sessionML/1000.0f);
  lcd.print(buf);

  lcd.setCursor(0,1);
  if (!armed) {
    lcd.print("Ready: press Start");
  } else if (pumpOn) {
    lcd.print("Water Flowing...");
  } else if (sessionML >= SESSION_LIMIT_ML && !sosEnabled) {
    lcd.print("Limit reached");
  } else {
    lcd.print("Hand <10cm to run");
  }
}

// ====== Motivation phrases ======
String generateMotivation() {
  // compute totals for active user
  int idx = (activeUser.length() ? findUserIndex(activeUser) : -1);
  float totalML = (idx>=0 ? users[idx].totalML : 0.0f) + sessionML;
  float totalL = totalML / 1000.0f;
  int kids = (int)(totalL / LITERS_PER_KID);
  int pts = (idx>=0 ? users[idx].bonusPoints : 0);

  // choose phrase based on ranges
  String phrase;
  if (totalL >= 100.0f) {
    phrase = "Legend! You saved " + String(totalL,1) + "L — about " + String(kids) + " children!";
  } else if (totalL >= 10.0f) {
    phrase = "Great! " + String(totalL,1) + "L saved — that's " + String(kids) + " kids helped.";
  } else if (totalL >= 1.0f) {
    phrase = "Nice! " + String(totalL,2) + "L saved. Keep it up — " + String(pts) + " points earned.";
  } else if (sessionML > 0) {
    phrase = "Good start! This session: " + String(sessionML/1000.0f,2) + "L.";
  } else {
    // random motivational messages
    const char* pool[] = {
      "Every drop counts — you're doing great!",
      "Save water, save lives. Small steps matter.",
      "Tip: keep sessions under 2L to earn bonus points.",
      "You can help — 1L/day saves a village over time."
    };
    int r = random(0, sizeof(pool)/sizeof(pool[0]));
    phrase = String(pool[r]);
  }
  return phrase;
}

// ====== JSON STATUS ======
String getStatusJSON() {
  long d = measureCM();
  bool hand = (d>0 && d <= HAND_ON_CM);
  int idx = (activeUser.length()? findUserIndex(activeUser) : -1);
  float totalML = (idx>=0? users[idx].totalML : 0.0f) + sessionML;
  int kids = (int)((totalML/1000.0f)/LITERS_PER_KID);

  String phrase = generateMotivation();

  String j = "{";
  j += "\"user\":\"" + activeUser + "\"";
  j += ",\"session_ml\":" + String(sessionML,1);
  j += ",\"pump\":" + String(pumpOn ? "true" : "false");
  j += ",\"hand\":" + String(hand ? "true":"false");
  j += ",\"distance_cm\":" + String(d);
  j += ",\"kids_saved\":" + String(kids);
  j += ",\"bonus_enabled\":" + String(bonusEnabled ? "true":"false");
  j += ",\"sos_enabled\":" + String(sosEnabled ? "true":"false");
  // escape quotes in phrase (minimal)
  phrase.replace("\"","'");
  j += ",\"motivation\":\"" + phrase + "\"";
  j += "}";
  return j;
}

// ====== WEB HANDLERS ======
String htmlMain(); // forward declare

void handleRoot() { server.send(200, "text/html", htmlMain()); }

void handleStart() {
  String name = server.hasArg("name") ? server.arg("name") : "";
  name.trim();
  if (name.length()==0) {
    server.send(200,"application/json","{\"ok\":false,\"msg\":\"Name empty\"}");
    return;
  }
  if (name.length()>15) name = name.substring(0,15);
  ensureUserExists(name);
  activeUser = name;
  armed = true;
  sessionML = 0.0f;
  lastHandMs = millis();
  server.send(200,"application/json","{\"ok\":true,\"msg\":\"Session armed\"}");
}

void handleStop() {
  pumpStop();
  armed = false;
  finalizeSessionAndSave();
  activeUser = "";
  sessionML = 0.0f;
  server.send(200,"application/json","{\"ok\":true,\"msg\":\"Stopped\"}");
}

void handleStatus() {
  server.send(200,"application/json", getStatusJSON());
}

void handleLeaderboard() {
  struct Row { String n; float t; uint32_t s; int k; };
  Row arr[MAX_USERS]; int n=0;
  for (int i=0;i<MAX_USERS;i++){
    if (users[i].name[0]==0) continue;
    arr[n++] = Row{ String(users[i].name), users[i].totalML, users[i].sessions, (int)((users[i].totalML/1000.0f)/LITERS_PER_KID) };
  }
  for (int i=0;i<n;i++) for (int j=i+1;j<n;j++) if (arr[j].t > arr[i].t) { Row tmp = arr[i]; arr[i]=arr[j]; arr[j]=tmp; }
  String j = "[";
  for (int i=0;i<n;i++){
    if (i) j += ",";
    j += "{\"name\":\""+arr[i].n+"\",\"total_ml\":"+String(arr[i].t,1)+",\"sessions\":"+String(arr[i].s)+",\"kids\":"+String(arr[i].k)+"}";
  }
  j += "]";
  server.send(200,"application/json", j);
}

void handleBonusToggle() {
  bonusEnabled = !bonusEnabled;
  eepromSaveUsersAndFlags();
  String resp = "{\"ok\":true,\"enabled\":" + String(bonusEnabled ? "true":"false") + "}";
  server.send(200,"application/json", resp);
}

void handleSosToggle() {
  sosEnabled = !sosEnabled;
  eepromSaveUsersAndFlags();
  String resp = "{\"ok\":true,\"sos\":" + String(sosEnabled ? "true":"false") + "}";
  server.send(200,"application/json", resp);
}

void handleClaim() {
  int idx = findUserIndex(activeUser);
  if (idx < 0) { server.send(200,"application/json","{\"ok\":false}"); return; }
  if (users[idx].bonusPoints >= 30) {
    users[idx].bonusPoints -= 30;
    users[idx].totalML += 500.0f; // +0.5 L
    eepromSaveUsersAndFlags();
    server.send(200,"application/json","{\"ok\":true,\"msg\":\"Converted 30 pts -> +0.5L\"}");
  } else {
    server.send(200,"application/json","{\"ok\":false,\"msg\":\"Not enough points\"}");
  }
}

void handleClearBoard() {
  for (int i=0;i<MAX_USERS;i++){
    users[i].name[0]=0;
    users[i].totalML=0;
    users[i].sessions=0;
    users[i].bonusPoints=0;
    users[i].streak=0;
  }
  eepromSaveUsersAndFlags();
  server.send(200,"application/json","{\"ok\":true}");
}

// ====== SETUP ======
void setup() {
  Serial.begin(115200);
  delay(50);
  Wire.begin(I2C_SDA, I2C_SCL);
  lcd.init(); lcd.backlight();
  lcd.clear(); lcd.setCursor(0,0); lcd.print("AquaSave starting");
  eepromLoad();

  WiFi.mode(WIFI_AP);
  WiFi.softAP(AP_SSID, AP_PASS);
  Serial.print("AP IP: "); Serial.println(WiFi.softAPIP());

  server.on("/", handleRoot);
  server.on("/start", handleStart);
  server.on("/stop", handleStop);
  server.on("/status", handleStatus);
  server.on("/leaderboard", handleLeaderboard);
  server.on("/bonusToggle", handleBonusToggle);
  server.on("/sosToggle", handleSosToggle); // NEW
  server.on("/claim", handleClaim);
  server.on("/clearBoard", handleClearBoard);
  server.begin();

  pinMode(PUMP_PIN, OUTPUT);
  pumpWrite(false);

  pinMode(TRIG_PIN, OUTPUT);
  pinMode(ECHO_PIN, INPUT);
  digitalWrite(TRIG_PIN, LOW);

  pinMode(FLOW_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(FLOW_PIN), onFlowPulse, RISING);

  lcd.clear(); lcd.setCursor(0,0); lcd.print("AP: AquaSave-ESP32");
  lcd.setCursor(0,1); lcd.print("Open 192.168.4.1");
  delay(800);
}

// ====== LOOP ======
void loop() {
  server.handleClient();
  calcFlowIfNeeded();

  if (armed && activeUser.length()>0) {
    long d = measureCM();
    bool handNow = (d>0 && d <= HAND_ON_CM);
    bool handFar = (d<0) || (d > HAND_OFF_CM);

    // pump logic: if sosEnabled => ignore limit
    bool limitReached = (sessionML >= SESSION_LIMIT_ML) && (!sosEnabled);

    if (handNow && !limitReached) {
      lastHandMs = millis();
      pumpStart();
    } else {
      if (pumpOn && (handFar && (millis() - lastHandMs > HAND_OFF_DELAY_MS))) {
        pumpStop();
      }
    }

    if (pumpOn && (millis() - lastPulseMs > FLOW_NO_PULSE_TIMEOUT_MS)) {
      // safety
      pumpStop();
    }

    if (limitReached) {
      pumpStop();
      armed = false;
      finalizeSessionAndSave();
      // keep activeUser to show summary until user stops manually
    }
  } else {
    if (pumpOn) pumpStop();
  }

  lcdShow();
}

// ====== HTML (web UI) ======
String htmlMain() {
  String html = R"rawliteral(
<!doctype html><html><head><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>AquaSave — Smart Water</title>
<style>
body{font-family:Arial,Helvetica,sans-serif;background:#071021;color:#e6f7ff;margin:0;padding:12px}
.header{display:flex;gap:12px;align-items:center}
.logo{width:56px;height:56px;border-radius:8px;background:linear-gradient(90deg,#00d4ff,#00ffa3);display:flex;align-items:center;justify-content:center;font-weight:800;color:#001}
.container{max-width:980px;margin:12px auto}
.card{background:rgba(255,255,255,0.03);padding:12px;border-radius:10px;margin-top:12px}
.input{display:flex;gap:8px}
input{flex:1;padding:10px;border-radius:8px;border:1px solid rgba(255,255,255,0.06);background:transparent;color:inherit}
.btn{padding:8px 12px;border-radius:8px;border:0;background:linear-gradient(90deg,#00d4ff,#00ffa3);color:#001;font-weight:700;cursor:pointer}
.small{color:#9fb0c8;font-size:13px}
.row{display:flex;gap:8px;align-items:center}
.mot{font-weight:700;margin-top:8px}
.sos{background:#ff4d4d;color:#fff}
</style>
</head><body>
<div class="container">
  <div class="header"><div class="logo">Aq</div><div><h2 style="margin:0">AquaSave</h2><div class="small">Local web control — SSID: AquaSave-ESP32</div></div></div>

  <div class="card">
    <div class="input">
      <input id="name" placeholder="Your name (or scan QR)"/>
      <button class="btn" onclick="startSession()">Start</button>
      <button class="btn" onclick="stopSession()">Stop</button>
      <button id="sosBtn" class="btn sos" onclick="toggleSOS()">SOS</button>
      <button class="btn" onclick="toggleBonus()">Bonus</button>
    </div>
    <div class="row" style="margin-top:12px">
      <div style="flex:1">
        <div class="small">User</div><div id="ui_user">—</div>
      </div>
      <div style="flex:1">
        <div class="small">Session</div><div id="ui_session">0.00 L</div>
      </div>
      <div style="flex:1">
        <div class="small">Remaining</div><div id="ui_remain">5.00 L</div>
      </div>
      <div style="flex:1">
        <div class="small">Kids saved</div><div id="ui_kids">0</div>
      </div>
    </div>

    <div class="mot" id="motivation">Keep going — every drop counts!</div>
  </div>

  <div class="card">
    <h3>Leaderboard</h3>
    <div id="leaders" class="small">Loading...</div>
    <div style="margin-top:8px"><button class="btn" onclick="claimReward()">Claim reward</button> <button class="btn" onclick="clearBoard()">Clear</button></div>
  </div>

</div>

<script>
async function updateStatus(){
  try{
    const r = await fetch('/status'); const s = await r.json();
    document.getElementById('ui_user').innerText = s.user || '—';
    document.getElementById('ui_session').innerText = (s.session_ml/1000).toFixed(2) + ' L';
    document.getElementById('ui_remain').innerText = Math.max(0, (5000 - s.session_ml)/1000).toFixed(2) + ' L';
    document.getElementById('ui_kids').innerText = s.kids_saved;
    document.getElementById('motivation').innerText = s.motivation;
    // SOS button state
    const sosBtn = document.getElementById('sosBtn');
    if (s.sos_enabled) sosBtn.style.opacity = '1.0'; else sosBtn.style.opacity = '0.6';
    // leaderboard
    const lr = await fetch('/leaderboard'); const la = await lr.json();
    let out = '<table style="width:100%;border-collapse:collapse"><tr><th>#</th><th>Name</th><th>Total L</th></tr>';
    la.forEach((it, idx)=>{ out += '<tr><td>'+(idx+1)+'</td><td>'+it.name+'</td><td>'+(it.total_ml/1000).toFixed(2)+'</td></tr>'; });
    out += '</table>';
    document.getElementById('leaders').innerHTML = out;
  }catch(e){}
}
setInterval(updateStatus,1000);
updateStatus();

async function startSession(){
  const name = document.getElementById('name').value.trim();
  if(!name){ alert('Enter name'); return; }
  const res = await fetch('/start?name='+encodeURIComponent(name));
  const j = await res.json();
  if (j.ok) { alert('Session started'); document.getElementById('name').value=''; }
  updateStatus();
}
async function stopSession(){ const r = await fetch('/stop'); const j = await r.json(); if(j.ok) alert('Stopped'); updateStatus(); }
async function toggleBonus(){ const r = await fetch('/bonusToggle'); const j = await r.json(); alert('Bonus: ' + (j.enabled? 'ON':'OFF')); updateStatus(); }
async function toggleSOS(){ const r = await fetch('/sosToggle'); const j = await r.json(); alert('SOS: ' + (j.sos? 'ON':'OFF')); updateStatus(); }
async function claimReward(){ const r = await fetch('/claim'); const j = await r.json(); alert(j.msg || (j.ok?'Claimed':'No reward')); updateStatus(); }
async function clearBoard(){ if(!confirm('Clear leaderboard?')) return; const r = await fetch('/clearBoard'); const j = await r.json(); if(j.ok) alert('Cleared'); updateStatus(); }
</script>
</body></html>
)rawliteral";
  return html;
}