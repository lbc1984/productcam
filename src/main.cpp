// ProductCam — bàn xoay chụp ảnh sản phẩm
// ESP32-S3 + 28BYJ-48/ULN2003 + iPhone (BLE Volume Up)
// Điều khiển qua web: ESP32 tự phát WiFi, mở http://192.168.4.1

#include <Arduino.h>
#include <BleKeyboard.h>
#include <AccelStepper.h>
#include <WiFi.h>
#include <WebServer.h>

// ===== Cấu hình =====
#define IN1 4
#define IN2 5
#define IN3 6
#define IN4 7

const char* AP_SSID = "ProductCam-WiFi";
const char* AP_PASS = "12345678";        // tối thiểu 8 ký tự

const long     STEPS_PER_REV = 4096;     // 28BYJ-48 half-step (nhân tỉ số truyền nếu có)
const int      MAX_SHOTS     = 72;
const int      DEFAULT_SHOTS = 4;
const uint32_t SETTLE_MS     = 800;      // chờ hết rung
const uint32_t PRESS_MS      = 150;      // giữ phím Volume Up (iOS cần thấy nhấn-giữ-nhả rõ ràng)
const uint32_t SHOT_MS       = 700;      // chờ iPhone chụp xong

// 28BYJ-48 yếu, quay nhanh quá sẽ chỉ rung tại chỗ -> giữ tốc độ thấp
const float    MAX_SPEED     = 500;      // half-step/giây (~7.3 giây/vòng)
const float    ACCEL         = 250;      // half-step/giây²

// ===== Đối tượng =====
BleKeyboard kb("ProductCam");
AccelStepper st(AccelStepper::HALF4WIRE, IN1, IN3, IN2, IN4);
WebServer server(80);

enum State { IDLE, MOVING, SETTLING, PRESSING, SHOOTING };
State state = IDLE;

enum Mode { RUN_ALL, RETAKE, JOG, TEST_SHOT };
Mode mode = RUN_ALL;

int  shots   = DEFAULT_SHOTS;
int  curShot = -1;          // tấm đang xử lý (0-based), -1 = không có / đang về 0
bool taken[MAX_SHOTS];
bool bleWas  = false;       // để in log khi trạng thái Bluetooth đổi
uint32_t tMark;
String msg = "Sẵn sàng";

// ===== Trang web =====
const char PAGE[] = R"rawliteral(
<!DOCTYPE html><html><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>ProductCam</title>
<style>
body{font-family:sans-serif;max-width:420px;margin:auto;padding:12px}
button{font-size:18px;padding:10px;margin:4px;border-radius:8px;border:1px solid #888;background:#eee}
#grid button{width:72px}
.ok{background:#8d8!important}.cur{outline:3px solid #f80}
#st{padding:8px;background:#f4f4f4;border-radius:8px}
</style></head><body>
<h2>ProductCam</h2>
<div id="st">...</div>
<p>Số tấm/vòng:
<input id="n" type="number" min="1" max="72" value="4" style="width:60px;font-size:18px">
<button onclick="cmd('/setn?n='+n.value)">Áp dụng</button></p>
<button onclick="cmd('/start')">▶ Chụp cả vòng</button>
<button onclick="cmd('/stop')">■ Dừng</button>
<h3>Chụp lại tấm:</h3>
<div id="grid"></div>
<h3>Kiểm tra:</h3>
<button onclick="cmd('/jog?deg=-90')">↺ -90°</button>
<button onclick="cmd('/jog?deg=90')">↻ +90°</button>
<button onclick="cmd('/jog?deg=10')">↻ +10°</button>
<button onclick="cmd('/zero')">Đặt làm góc 0</button>
<button onclick="cmd('/shoot')">📷 Chụp thử</button>
<script>
let lastN=0;
async function cmd(u){const r=await fetch(u);if(!r.ok)alert(await r.text());poll();}
async function poll(){
  try{
    const s=await (await fetch('/status')).json();
    st.innerHTML=`Bluetooth: ${s.ble?'✅ đã kết nối':'❌ chưa kết nối'}<br>`+
                 `Trạng thái: ${s.busy?'Đang chạy':'Rảnh'}<br>${s.msg}`;
    if(s.shots!=lastN){
      lastN=s.shots; if(document.activeElement!==n) n.value=s.shots;
      let h='';
      for(let i=0;i<s.shots;i++)
        h+=`<button id="b${i}" onclick="cmd('/retake?i=${i+1}')">${i+1}<br><small>${Math.round(i*360/s.shots)}°</small></button>`;
      grid.innerHTML=h;
    }
    s.taken.forEach((t,i)=>{const b=document.getElementById('b'+i);
      if(b) b.className=(t?'ok':'')+(s.cur==i?' cur':'');});
  }catch(e){st.innerHTML='Mất kết nối tới ESP32';}
}
setInterval(poll,700);poll();
</script></body></html>
)rawliteral";

// ===== Điều khiển motor =====
long shotPos(int i) { return STEPS_PER_REV * i / shots; }

// Quay tới vị trí (trong 1 vòng) theo đường ngắn nhất
void goTo(long target) {
  long p = st.currentPosition();
  long d = (target - p) % STEPS_PER_REV;
  if (d >  STEPS_PER_REV / 2) d -= STEPS_PER_REV;
  if (d < -STEPS_PER_REV / 2) d += STEPS_PER_REV;
  st.enableOutputs();
  st.moveTo(p + d);
  state = MOVING;
}

// Đưa vị trí về khoảng 0..STEPS_PER_REV-1
void normalizePos() {
  long p = st.currentPosition() % STEPS_PER_REV;
  if (p < 0) p += STEPS_PER_REV;
  st.setCurrentPosition(p);
}

void finish(const String& m) {
  state = IDLE;
  st.disableOutputs();       // tắt cuộn dây cho đỡ nóng
  msg = m;
}

void stopAll(const String& m) {
  if (state == PRESSING) kb.releaseAll();       // đừng để kẹt phím
  st.setCurrentPosition(st.currentPosition());  // dừng ngay
  normalizePos();
  finish(m);
}

// ===== Web handlers =====
void sendText(int code, const String& t) {
  server.send(code, "text/plain; charset=utf-8", t);
}

bool rejectIfBusy() {
  if (state != IDLE) { sendText(409, "Đang bận, hãy chờ hoặc bấm Dừng"); return true; }
  return false;
}

void handleStatus() {
  String j = "{\"ble\":" + String(kb.isConnected() ? "true" : "false") +
             ",\"busy\":" + String(state != IDLE ? "true" : "false") +
             ",\"shots\":" + String(shots) +
             ",\"cur\":" + String(curShot) +
             ",\"msg\":\"" + msg + "\",\"taken\":[";
  for (int i = 0; i < shots; i++) { if (i) j += ','; j += taken[i] ? "true" : "false"; }
  j += "]}";
  server.send(200, "application/json", j);
}

void handleSetN() {
  if (rejectIfBusy()) return;
  int n = server.arg("n").toInt();
  if (n < 1 || n > MAX_SHOTS) { sendText(400, "Số tấm phải từ 1 đến 72"); return; }
  shots = n;
  memset(taken, 0, sizeof(taken));
  curShot = -1;
  msg = "Đã đặt " + String(n) + " tấm/vòng";
  sendText(200, "OK");
}

void handleStart() {
  if (rejectIfBusy()) return;
  if (!kb.isConnected()) { sendText(409, "iPhone chưa kết nối Bluetooth"); return; }
  memset(taken, 0, sizeof(taken));
  mode = RUN_ALL;
  curShot = 0;
  msg = "Đang chụp cả vòng";
  goTo(shotPos(0));
  sendText(200, "OK");
}

void handleRetake() {
  if (rejectIfBusy()) return;
  int i = server.arg("i").toInt();             // 1-based
  if (i < 1 || i > shots) { sendText(400, "Số tấm không hợp lệ"); return; }
  if (!kb.isConnected()) { sendText(409, "iPhone chưa kết nối Bluetooth"); return; }
  mode = RETAKE;
  curShot = i - 1;
  msg = "Đang chụp lại tấm " + String(i);
  goTo(shotPos(curShot));
  sendText(200, "OK");
}

// Quay thử một góc, không cần Bluetooth
void handleJog() {
  if (rejectIfBusy()) return;
  int deg = server.arg("deg").toInt();
  if (deg == 0 || deg < -360 || deg > 360) { sendText(400, "Góc không hợp lệ"); return; }
  mode = JOG;
  curShot = -1;
  msg = "Đang quay thử " + String(deg) + "°";
  st.enableOutputs();
  st.move(STEPS_PER_REV * deg / 360);
  state = MOVING;
  Serial.printf("Jog %d deg\n", deg);
  sendText(200, "OK");
}

// Lấy vị trí hiện tại làm góc 0
void handleZero() {
  if (rejectIfBusy()) return;
  st.setCurrentPosition(0);
  memset(taken, 0, sizeof(taken));
  curShot = -1;
  msg = "Đã đặt vị trí hiện tại làm góc 0";
  sendText(200, "OK");
}

// Gửi lệnh chụp, không quay
void handleShoot() {
  if (rejectIfBusy()) return;
  if (!kb.isConnected()) { sendText(409, "iPhone chưa kết nối Bluetooth"); return; }
  mode = TEST_SHOT;
  curShot = -1;
  msg = "Đang chụp thử";
  state = SETTLING;
  tMark = millis() - SETTLE_MS;   // bấm ngay
  sendText(200, "OK");
}

void handleStop() {
  stopAll("Đã dừng");
  sendText(200, "OK");
}

// ===== Setup / Loop =====
void setup() {
  Serial.begin(115200);
  memset(taken, 0, sizeof(taken));

  st.setMaxSpeed(MAX_SPEED);
  st.setAcceleration(ACCEL);
  st.setCurrentPosition(0);   // vị trí lúc bật nguồn = góc 0
  st.disableOutputs();

  kb.begin();

  WiFi.softAP(AP_SSID, AP_PASS);
  Serial.print("Mo web: http://");
  Serial.println(WiFi.softAPIP());   // mặc định 192.168.4.1

  server.on("/",       [] { server.send(200, "text/html; charset=utf-8", PAGE); });
  server.on("/status", handleStatus);
  server.on("/setn",   handleSetN);
  server.on("/start",  handleStart);
  server.on("/retake", handleRetake);
  server.on("/stop",   handleStop);
  server.on("/jog",    handleJog);
  server.on("/zero",   handleZero);
  server.on("/shoot",  handleShoot);
  server.begin();
}

void loop() {
  server.handleClient();
  st.run();

  bool ble = kb.isConnected();
  if (ble != bleWas) {
    bleWas = ble;
    Serial.println(ble ? "BLE: iPhone da ket noi" : "BLE: mat ket noi");
  }

  switch (state) {
    case MOVING:
      if (st.distanceToGo() == 0) {
        normalizePos();
        if (mode == JOG) finish("Đã quay thử xong");
        else if (curShot < 0) finish("Xong cả vòng");     // vừa quay về góc 0
        else { state = SETTLING; tMark = millis(); }
      }
      break;

    case SETTLING:
      if (millis() - tMark >= SETTLE_MS) {
        if (!kb.isConnected()) { stopAll("Mất kết nối Bluetooth"); break; }
        kb.press(KEY_MEDIA_VOLUME_UP);                     // nhấn nút chụp...
        Serial.println("Shutter: press");
        state = PRESSING; tMark = millis();
      }
      break;

    case PRESSING:
      if (millis() - tMark >= PRESS_MS) {
        kb.release(KEY_MEDIA_VOLUME_UP);                   // ...rồi nhả
        Serial.println("Shutter: release");
        if (curShot >= 0) taken[curShot] = true;
        state = SHOOTING; tMark = millis();
      }
      break;

    case SHOOTING:
      if (millis() - tMark >= SHOT_MS) {
        if (mode == TEST_SHOT) {
          finish("Đã gửi lệnh chụp thử");
        } else if (mode == RUN_ALL && curShot + 1 < shots) {   // tấm tiếp theo
          curShot++;
          msg = "Đang chụp tấm " + String(curShot + 1) + "/" + String(shots);
          goTo(shotPos(curShot));
        } else if (mode == RUN_ALL) {                      // xong, quay về 0
          curShot = -1;
          goTo(0);
        } else {                                           // chụp lại xong, đứng yên
          finish("Đã chụp lại tấm " + String(curShot + 1));
        }
      }
      break;

    default: break;
  }
}
