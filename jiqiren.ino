#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>
#include <Wire.h>
#include <Adafruit_SSD1306.h>
#include <FluxGarage_RoboEyes.h>

// FluxGarage_RoboEyes.h 在全局定义了 N/NE/E/SE/S/SW/W/NW 方向宏，
// 会与后续包含的系统头文件（如 mbedtls）里的同名标识符冲突，
// 本程序未用到这些方向宏，include 后立即取消定义
#undef N
#undef NE
#undef E
#undef SE
#undef S
#undef SW
#undef W
#undef NW

#include <Preferences.h>
#include <time.h>
#include <MD5Builder.h>

/* =================代码原作者为Huy Vector================= */
/* ================= 千秋我不见 仅转译优化================= */
/* ================= 新增：每日使用时间计时 + 云端上传 ================ */

/* ================= 计时功能配置区（按需修改） ================= */
// 云端服务器（阿里云直连IP，国内网络稳定；也可换回域名
// "api.mobi666.ccwu.cc"，但该域名走Cloudflare，国内可能不稳定）
#define CLOUD_HOST    "8.136.110.80"                              // 服务器地址（IP或域名）
#define CLOUD_PORT    80                                          // 服务器端口
#define CLOUD_PATH    "/tcx/deskrobot/usage/api/upload"           // 上传接口路径
#define UPLOAD_INTERVAL 60        // 每 60 秒向云端上传一次当前使用时间
#define SAVE_INTERVAL   10        // 每 10 秒把计时写入Flash（断电最多丢失这几秒）
#define TZ_OFFSET_SEC   8 * 3600  // 时区：北京时间 UTC+8
#define BINDING_SECRET  "deskrobot-bind-7K3fQ"  // 绑定码派生密钥，须与服务器一致

/* ================= OLED显示屏配置 ================= */
#define SCREEN_WIDTH 128
#define SCREEN_HEIGHT 64
#define OLED_RESET -1
#define OLED_SDA 8
#define OLED_SCL 9

Adafruit_SSD1306 display(SCREEN_WIDTH, SCREEN_HEIGHT, &Wire, OLED_RESET);
RoboEyes<Adafruit_SSD1306> roboEyes(display);

/* ================= 电机引脚定义 ================= */
#define LF   0
#define LB   1
#define RF   2
#define RB   3
#define STBY 10

/* ================= WiFi配置 ================= */
WebServer server(80);
DNSServer dnsServer;

/* ================= 状态变量 ================= */
volatile bool manualActive = false;  // 手动控制激活标志

/* ================= 随机模式 ================= */
enum RandomMode {
  RANDOM_OFF,     // 关闭随机模式
  RANDOM_SOFT,    // 柔和随机模式
  RANDOM_NORMAL   // 正常随机模式
};

volatile RandomMode randomMode = RANDOM_NORMAL;  // 当前随机模式

/* ================= 计时功能：全局变量 ================= */
Preferences prefs;                    // NVS闪存存储（断电不丢失）
String staSSID = "";                  // 家庭WiFi账号（网页配网写入）
String staPass = "";                  // 家庭WiFi密码
bool ntpSynced = false;               // NTP时间是否已同步
String todayDate = "";                // 当天日期（如 2025-01-01）
unsigned long todaySeconds = 0;       // 当天累计使用秒数（开机即计时）
unsigned long lastTimerTick = 0;      // 计时基准点（millis）
unsigned long lastSaveMs = 0;         // 上次写入Flash的时间
unsigned long lastUploadMs = 0;       // 上次云端上传的时间
String lastUploadResult = "尚未上传";  // 上传结果显示用

/* ================= 设备身份与绑定码 ================= */
String DEVICE_ID = "";                // 芯片出厂ID（12位十六进制），设备唯一身份
String BIND_CODE = "";                // 6位绑定码，OLED显示，家长网页输入即可绑定
bool deviceBound = false;             // 绑定状态：未绑定时停留在绑定模式（显示绑定码）
unsigned long lastBindCheck = 0;      // 上次向服务器查询绑定状态的时间

/* ================= 运行状态机 =================
 * ST_SETUP      未配网：屏幕引导用户连热点配网
 * ST_CONNECTING 已配网但WiFi未连上
 * ST_BIND       已联网未绑定：屏幕显示绑定码
 * ST_NORMAL     已绑定：眼镜模式（计时/上传/随机动作）
 */
enum SysState { ST_SETUP, ST_CONNECTING, ST_BIND, ST_NORMAL };
int lastDrawnState = -1;              // 上次刷屏的状态（-1=强制首帧绘制）

// 芯片ID：取eFuse MAC，12位十六进制小写
String getDeviceID() {
  uint64_t mac = ESP.getEfuseMac();
  char buf[16];
  snprintf(buf, sizeof(buf), "%04x%08x",
           (uint16_t)(mac >> 32), (uint32_t)mac);
  return String(buf);
}

// 绑定码：md5(密钥:芯片ID) 前8位十六进制转整数 mod 100万（与服务器逻辑一致）
String getBindCode() {
  MD5Builder md5;
  md5.begin();
  md5.add(String(BINDING_SECRET) + ":" + DEVICE_ID);
  md5.calculate();
  String h = md5.toString();
  unsigned long v = strtoul(h.substring(0, 8).c_str(), NULL, 16);
  char code[8];
  snprintf(code, sizeof(code), "%06lu", v % 1000000UL);
  return String(code);
}

/* ================= 计时功能：工具函数 ================= */

// 把秒数格式化为 时:分:秒
String fmtDuration(unsigned long s) {
  unsigned long h = s / 3600;
  unsigned long m = (s % 3600) / 60;
  unsigned long sec = s % 60;
  char buf[16];
  snprintf(buf, sizeof(buf), "%02lu:%02lu:%02lu", h, m, sec);
  return String(buf);
}

// 获取当天日期（YYYY-MM-DD），NTP未同步时返回空字符串
String getDateStr() {
  time_t now = time(nullptr);
  struct tm* ti = localtime(&now);
  if (ti == nullptr || ti->tm_year < 120) return "";  // 年份<2020视为未同步
  char buf[16];
  strftime(buf, sizeof(buf), "%Y-%m-%d", ti);
  return String(buf);
}

// 计时器初始化：从Flash读取已保存的数据 + 启动NTP对时
void setupTimer() {
  prefs.begin("usagetimer", false);
  staSSID = prefs.getString("sta_ssid", "");
  staPass = prefs.getString("sta_pass", "");
  todayDate = prefs.getString("date", "");
  todaySeconds = prefs.getULong("secs", 0);
  lastTimerTick = millis();
  lastSaveMs = millis();
  configTime(TZ_OFFSET_SEC, 0, "ntp.aliyun.com", "ntp1.aliyun.com", "pool.ntp.org");
  Serial.printf("计时器已启动：日期=%s 已计时=%lu秒\n",
                todayDate.length() ? todayDate.c_str() : "未知(等待网络对时)",
                todaySeconds);
}

// 把当前计时写入Flash（断电保护）
void saveTimer() {
  prefs.putString("date", todayDate);
  prefs.putULong("secs", todaySeconds);
  lastSaveMs = millis();
}

// 上传指定日期的使用时间到阿里云服务器（轻量WiFiClient实现，不占用TLS库空间）
bool uploadToCloud(const String& date, unsigned long seconds) {
  if (date.length() == 0) return false;
  if (WiFi.status() != WL_CONNECTED) {
    lastUploadResult = "失败：未连接WiFi";
    return false;
  }

  String body = String("{\"date\":\"") + date + "\",\"seconds\":" + String(seconds) +
                ",\"device\":\"deskrobot\",\"device_id\":\"" + DEVICE_ID + "\"}";

  WiFiClient client;
  if (!client.connect(CLOUD_HOST, CLOUD_PORT, 8000)) {
    lastUploadResult = "失败：连不上服务器";
    Serial.println("[云端] 连接服务器失败");
    return false;
  }

  // 发送HTTP POST请求
  client.print("POST " + String(CLOUD_PATH) + " HTTP/1.1\r\n");
  client.print("Host: " + String(CLOUD_HOST) + "\r\n");
  client.print("Content-Type: application/json\r\n");
  client.print("Content-Length: " + String(body.length()) + "\r\n");
  client.print("Connection: close\r\n\r\n");
  client.print(body);

  // 等待并读取服务器响应（最多8秒）
  String resp;
  unsigned long timeout = millis() + 8000;
  while (client.connected() && millis() < timeout) {
    if (client.available()) {
      resp += client.readString();
    }
  }
  client.stop();

  // 解析状态码（"HTTP/1.1 200 OK"）
  int code = 0;
  int p1 = resp.indexOf(' ');
  int p2 = resp.indexOf(' ', p1 + 1);
  if (p1 >= 0 && p2 > p1) code = resp.substring(p1 + 1, p2).toInt();
  bool ok = (code == 200 || code == 201);
  lastUploadResult = ok ? ("成功 HTTP " + String(code)) : ("失败 HTTP " + String(code));
  Serial.printf("[云端] 上传 %s %lu秒 -> HTTP %d\n", date.c_str(), seconds, code);
  return ok;
}

// 日期切换处理：跨天后把前一天的数据上传并清零
void handleDateRollover(const String& newDate) {
  if (todayDate.length() == 0) {
    todayDate = newDate;
    saveTimer();
    return;
  }
  if (todayDate != newDate) {
    Serial.printf("[计时] 日期变更 %s -> %s，上传前一天 %lu 秒\n",
                  todayDate.c_str(), newDate.c_str(), todaySeconds);
    uploadToCloud(todayDate, todaySeconds);
    todayDate = newDate;
    todaySeconds = 0;
    saveTimer();
  }
}

// 计时主逻辑：每秒累加 + 定时保存 + 定时上传（在loop中调用）
void updateTimer() {
  unsigned long now = millis();

  // 1) 秒级累加（unsigned long 减法自动处理 millis 回绕）
  unsigned long diff = (unsigned long)(now - lastTimerTick);
  if (diff >= 1000) {
    todaySeconds += diff / 1000;
    lastTimerTick += (diff / 1000) * 1000;
  }

  // 2) NTP时间同步检测（连上家庭WiFi后自动对时）
  if (!ntpSynced && WiFi.status() == WL_CONNECTED) {
    if (getDateStr().length() > 0) {
      ntpSynced = true;
      lastUploadMs = millis() - (unsigned long)UPLOAD_INTERVAL * 1000UL;  // 对时完成立即上报一次（上线即报）
      Serial.println("[计时] NTP时间已同步");
    }
  }

  // 3) 每 SAVE_INTERVAL 秒保存一次（断电最多丢 SAVE_INTERVAL 秒）
  if ((unsigned long)(now - lastSaveMs) >= (unsigned long)SAVE_INTERVAL * 1000UL) {
    saveTimer();
  }

  // 4) 日期切换检测（跨天归零并上传前一天数据）
  if (ntpSynced) {
    String d = getDateStr();
    if (d.length() > 0 && d != todayDate) {
      handleDateRollover(d);
    }
  }

  // 5) 每 UPLOAD_INTERVAL 秒上传一次当前使用时间
  if (ntpSynced && (unsigned long)(now - lastUploadMs) >= (unsigned long)UPLOAD_INTERVAL * 1000UL) {
    lastUploadMs = now;
    uploadToCloud(todayDate, todaySeconds);
  }
}

// 家庭WiFi自动重连（15秒重试一次）
void handleWiFiReconnect() {
  if (staSSID.length() == 0) return;           // 未配置家庭WiFi
  if (WiFi.status() == WL_CONNECTED) return;   // 已连接
  static unsigned long lastTry = 0;
  unsigned long now = millis();
  if ((unsigned long)(now - lastTry) >= 15000UL) {
    lastTry = now;
    Serial.println("[WiFi] 尝试连接家庭WiFi: " + staSSID);
    WiFi.begin(staSSID.c_str(), staPass.c_str());
  }
}

// 配网模式画面：引导用户连热点设置WiFi
void drawSetupScreen() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("STEP 1 SETUP WIFI");
  display.println();
  display.println("1.Connect hotspot");
  display.println("  of this robot");
  display.println("2.Open 192.168.4.1");
  display.print("3.Set your WiFi");
  display.display();
}

// 连接中画面：顺便预告绑定码
void drawConnectingScreen() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("WIFI CONNECTING...");
  display.setTextSize(2);
  display.setCursor(0, 22);
  display.print(BIND_CODE);
  display.setTextSize(1);
  display.setCursor(0, 48);
  display.println("check router/passwd");
  display.println("if this persists");
  display.display();
}

// OLED绑定模式画面：大字显示绑定码，等待家长网页绑定
void drawBindScreen() {
  display.clearDisplay();
  display.setTextSize(1);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(0, 0);
  display.println("DEVICE NOT BOUND");
  display.setTextSize(3);
  display.setCursor(0, 16);
  display.print(BIND_CODE);
  display.setTextSize(1);
  display.setCursor(0, 48);
  display.println("enter code at");
  display.println("parent web page");
  display.display();
}

// 查询服务器本设备是否已被绑定（1=已绑定 0=未绑定 -1=查询失败/离线）
int queryBoundState() {
  if (WiFi.status() != WL_CONNECTED) return -1;
  WiFiClient client;
  if (!client.connect(CLOUD_HOST, CLOUD_PORT, 2000)) return -1;
  String url = String("/tcx/deskrobot/usage/api/device_bound?device_id=") + DEVICE_ID + "&code=" + BIND_CODE;
  client.print("GET " + url + " HTTP/1.1\r\n");
  client.print("Host: " + String(CLOUD_HOST) + "\r\n");
  client.print("Connection: close\r\n\r\n");
  String resp;
  unsigned long timeout = millis() + 3000;
  while (client.connected() && millis() < timeout) {
    if (client.available()) resp += client.readString();
  }
  client.stop();
  if (resp.indexOf("\"bound\":true") >= 0) return 1;
  if (resp.indexOf("\"bound\":false") >= 0) return 0;
  return -1;
}

/* ================= WiFi控制电机函数 ================= */
void motorWifi(byte c) {
  digitalWrite(STBY, HIGH);  // 使能电机驱动
  switch (c) {
    case 0:  // 停止
      digitalWrite(LF, LOW); digitalWrite(LB, LOW);
      digitalWrite(RF, LOW); digitalWrite(RB, LOW);
      break;
    case 1:  // 前进
      digitalWrite(LF, HIGH); digitalWrite(LB, LOW);
      digitalWrite(RF, LOW);  digitalWrite(RB, HIGH);
      break;
    case 2:  // 后退
      digitalWrite(LF, LOW);  digitalWrite(LB, HIGH);
      digitalWrite(RF, HIGH); digitalWrite(RB, LOW);
      break;
    case 3:  // 左转
      digitalWrite(LF, LOW);  digitalWrite(LB, HIGH);
      digitalWrite(RF, LOW);  digitalWrite(RB, HIGH);
      break;
    case 4:  // 右转
      digitalWrite(LF, HIGH); digitalWrite(LB, LOW);
      digitalWrite(RF, HIGH); digitalWrite(RB, LOW);
      break;
  }
}

/* ================= 随机控制电机函数 ================= */
void MOTOR(byte c, int t1, int t2, int Time) {
  for (int i = 0; i < Time; i++) {
    switch (c) {
      case 0: digitalWrite(LF, LOW); digitalWrite(LB, LOW); digitalWrite(RF, LOW); digitalWrite(RB, LOW); break;  // 停止
      case 1: digitalWrite(LF, LOW); digitalWrite(LB, HIGH); digitalWrite(RF, LOW); digitalWrite(RB, HIGH); break; // 后退
      case 2: digitalWrite(LF, HIGH); digitalWrite(LB, LOW); digitalWrite(RF, HIGH); digitalWrite(RB, LOW); break; // 前进
      case 3: digitalWrite(LF, LOW); digitalWrite(LB, HIGH); digitalWrite(RF, HIGH); digitalWrite(RB, LOW); break; // 左转
      case 4: digitalWrite(LF, HIGH); digitalWrite(LB, LOW); digitalWrite(RF, LOW); digitalWrite(RB, HIGH); break; // 右转
      case 5: digitalWrite(LF, LOW); digitalWrite(LB, HIGH); digitalWrite(RF, LOW); digitalWrite(RB, LOW); break; // 左轮后退
      case 6: digitalWrite(LF, LOW); digitalWrite(LB, LOW); digitalWrite(RF, LOW); digitalWrite(RB, HIGH); break; // 右轮后退
      case 7: digitalWrite(LF, HIGH); digitalWrite(LB, LOW); digitalWrite(RF, LOW); digitalWrite(RB, LOW); break; // 左轮前进
      case 8: digitalWrite(LF, LOW); digitalWrite(LB, LOW); digitalWrite(RF, HIGH); digitalWrite(RB, LOW); break; // 右轮前进
    }

    delay(t1);  // 动作持续时间

    // 停止电机
    digitalWrite(LF, LOW); digitalWrite(LB, LOW);
    digitalWrite(RF, LOW); digitalWrite(RB, LOW);

    delay(t2);  // 停止时间
  }
}

/* ================= 网页界面 ================= */
void handleRoot() {
  String page = R"rawliteral(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>桌面机器人控制</title>
<style>
body{
  margin:0;height:100vh;
  background:radial-gradient(circle at top,#0f2027,#000);
  color:#00ffe1;
  font-family:"Microsoft YaHei",Arial,sans-serif;
  display:flex;align-items:center;justify-content:center;
}
.panel{
  width:260px;
  padding:20px;
  border-radius:18px;
  background:rgba(0,255,225,0.05);
  border:1px solid rgba(0,255,225,0.4);
  box-shadow:0 0 25px rgba(0,255,225,0.3);
}
h2{text-align:center;margin:0 0 14px;letter-spacing:2px;}
.grid{
  display:grid;
  grid-template-columns:1fr 1fr 1fr;
  grid-template-rows:60px 60px 60px;
  gap:10px;
}
button{
  border:none;border-radius:12px;
  font-size:16px;font-weight:bold;
  background:linear-gradient(145deg,#0ff,#00b3a4);
  cursor:pointer;
}
button:hover{
  opacity:0.8;
}
.stop{background:linear-gradient(145deg,#ff5555,#aa0000);color:#fff;}
.empty{background:none;}

.mode{
  margin-top:12px;
  display:flex;
  gap:6px;
}
.mode button{
  flex:1;
  font-size:13px;
  opacity:0.6;
  padding:8px 4px;
}
.mode button.active{
  opacity:1;
  background:linear-gradient(145deg,#00ff9c,#00c46a);
  box-shadow:0 0 12px rgba(0,255,180,0.8);
}

/* 计时功能面板 */
.usage{
  margin-top:12px;
  padding:10px;
  border-radius:12px;
  background:rgba(0,255,225,0.06);
  border:1px solid rgba(0,255,225,0.3);
}
.usage-head{font-size:13px;letter-spacing:1px;opacity:0.8;margin-bottom:4px;}
.usage-time{font-size:22px;font-weight:bold;text-align:center;margin:6px 0;text-shadow:0 0 10px rgba(0,255,225,0.8);}
.usage-row{display:flex;justify-content:space-between;font-size:12px;opacity:0.75;padding:2px 0;}
.usage-btns{display:flex;gap:6px;margin-top:8px;}
.usage-btns button{flex:1;font-size:12px;padding:7px 0;opacity:0.9;}
.usage-btns a{flex:1;}

.footer{
  margin-top:14px;
  text-align:center;
  font-size:11px;
  opacity:0.6;
  letter-spacing:1px;
}
</style>
</head>
<body>

<div class="panel">
<h2>桌面机器人</h2>

<div class="grid">
  <div class="empty"></div>
  <button onclick="sendCommand('/f')">前进</button>
  <div class="empty"></div>

  <button onclick="sendCommand('/l')">左转</button>
  <button class="stop" onclick="sendCommand('/s')">停止</button>
  <button onclick="sendCommand('/r')">右转</button>

  <div class="empty"></div>
  <button onclick="sendCommand('/b')">后退</button>
  <div class="empty"></div>
</div>

<div class="mode">
  <button id="btn_sleep" onclick="setMode('off')">睡眠模式</button>
  <button id="btn_wiggle" onclick="setMode('soft')">摆动模式</button>
  <button id="btn_curious" class="active" onclick="setMode('normal')">好奇模式</button>
</div>

<div class="usage">
  <div class="usage-head">今日使用时间</div>
  <div class="usage-time" id="usageTime">00:00:00</div>
  <div class="usage-row"><span>日期</span><b id="usageDate">--</b></div>
  <div class="usage-row"><span>网络</span><b id="usageWifi">--</b></div>
  <div class="usage-row"><span>绑定码</span><b id="usageBind">--</b></div>
  <div class="usage-row"><span>云端上传</span><b id="usageCloud">--</b></div>
  <div class="usage-btns">
    <button onclick="fetch('/upload').then(r=>r.text()).then(t=>alert(t))">立即上传</button>
    <a href="/wifi"><button>WiFi设置</button></a>
  </div>
</div>

<div class="footer">抖音：千秋我不见</div>
</div>

<script>
// 增强版命令发送函数
function sendCommand(cmd) {
  fetch(cmd)
    .then(response => {
      if (!response.ok) {
        console.error('命令发送失败:', response.status);
      }
    })
    .catch(error => {
      console.error('网络错误:', error);
    });
}

// 模式切换函数
function clearActive(){
  document.getElementById('btn_sleep').classList.remove('active');
  document.getElementById('btn_wiggle').classList.remove('active');
  document.getElementById('btn_curious').classList.remove('active');
}

function setMode(mode){
  sendCommand('/mode_' + mode);
  clearActive();

  if(mode === 'off') document.getElementById('btn_sleep').classList.add('active');
  if(mode === 'soft') document.getElementById('btn_wiggle').classList.add('active');
  if(mode === 'normal') document.getElementById('btn_curious').classList.add('active');
}

// 每3秒刷新一次计时面板
setInterval(function(){
  fetch('/api/status').then(r=>r.json()).then(d=>{
    document.getElementById('usageTime').textContent = d.today;
    document.getElementById('usageDate').textContent = d.date || '未同步';
    document.getElementById('usageWifi').textContent = d.staConnected ? ('已连接 '+d.ssid) : '仅热点模式';
    document.getElementById('usageBind').textContent = d.bindcode || '--';
    document.getElementById('usageCloud').textContent = d.lastUpload;
  }).catch(function(){});
}, 3000);

// 页面加载完成后的初始化
document.addEventListener('DOMContentLoaded', function() {
  console.log('桌面机器人控制页面已加载');
});
</script>

</body>
</html>
)rawliteral";

  // 发送响应时明确指定UTF-8编码
  server.sendHeader("Content-Type", "text/html; charset=utf-8");
  server.send(200, "text/html", page);
}

/* ================= 网页：WiFi配网页面 ================= */
void handleWifiPage() {
  // 扫描附近的WiFi网络
  String listHtml = "";
  int n = WiFi.scanNetworks();
  for (int i = 0; i < n && i < 15; i++) {
    String ssid = WiFi.SSID(i);
    ssid.replace("'", "");  // 防止破坏onclick引号
    listHtml += "<li onclick=\"pick('" + ssid + "')\">" + ssid +
                " &nbsp;<span>(" + String(WiFi.RSSI(i)) + " dBm)</span></li>";
  }
  WiFi.scanDelete();

  // 当前状态
  String status;
  if (staSSID.length() == 0) {
    status = "未配置家庭WiFi（仅热点模式）";
  } else if (WiFi.status() == WL_CONNECTED) {
    status = "已连接：" + staSSID;
  } else {
    status = "已保存：" + staSSID + "（正在尝试连接...）";
  }

  String page = R"rawliteral(
<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>WiFi 设置</title>
<style>
body{margin:0;min-height:100vh;background:radial-gradient(circle at top,#0f2027,#000);color:#00ffe1;font-family:"Microsoft YaHei",Arial,sans-serif;display:flex;align-items:center;justify-content:center;padding:20px;box-sizing:border-box;}
.panel{width:300px;padding:20px;border-radius:18px;background:rgba(0,255,225,0.05);border:1px solid rgba(0,255,225,0.4);box-shadow:0 0 25px rgba(0,255,225,0.3);}
h2{text-align:center;margin:0 0 14px;letter-spacing:2px;}
.status{font-size:13px;background:rgba(0,255,225,0.08);border-radius:8px;padding:8px 10px;margin-bottom:12px;word-break:break-all;}
label{display:block;font-size:13px;margin:10px 0 4px;opacity:0.8;}
input{width:100%;box-sizing:border-box;padding:9px;border-radius:8px;border:1px solid rgba(0,255,225,0.4);background:rgba(0,0,0,0.4);color:#00ffe1;font-size:14px;outline:none;}
input:focus{border-color:#0ff;}
button{width:100%;margin-top:14px;padding:11px;border:none;border-radius:10px;background:linear-gradient(145deg,#0ff,#00b3a4);color:#002;font-size:15px;font-weight:bold;cursor:pointer;}
button:hover{opacity:0.85;}
.scan-title{margin:16px 0 6px;font-size:13px;opacity:0.8;}
ul{list-style:none;padding:0;margin:0;max-height:220px;overflow:auto;}
li{font-size:13px;padding:8px 10px;border-radius:8px;background:rgba(0,255,225,0.05);margin-bottom:6px;cursor:pointer;}
li:hover{background:rgba(0,255,225,0.15);}
li span{opacity:0.5;font-size:11px;}
a{display:block;text-align:center;margin-top:14px;color:#00ffe1;font-size:13px;opacity:0.7;}
</style>
</head>
<body>
<div class="panel">
<h2>WiFi 设置</h2>
<div class="status">当前：__STATUS__</div>
<form method="POST" action="/wifi">
  <label>WiFi 名称（SSID）</label>
  <input type="text" name="ssid" id="ssid" placeholder="点击下方网络自动填入" required>
  <label>WiFi 密码</label>
  <input type="password" name="pass" placeholder="密码（可留空）">
  <button type="submit">保存并连接</button>
</form>
<div class="scan-title">扫描到的网络（点击选择）</div>
<ul>
__AP_LIST__
</ul>
<a href="/wififorget">忘记已保存的WiFi</a>
<a href="/">← 返回控制页</a>
</div>
<script>
function pick(s){document.getElementById('ssid').value=s;}
</script>
</body>
</html>
)rawliteral";

  page.replace("__STATUS__", status);
  page.replace("__AP_LIST__", listHtml);
  server.sendHeader("Content-Type", "text/html; charset=utf-8");
  server.send(200, "text/html", page);
}

// 保存WiFi并尝试连接
void handleWifiSave() {
  String msg = "参数错误，请返回重试";
  if (server.hasArg("ssid")) {
    String ssid = server.arg("ssid");
    String pass = server.arg("pass");
    ssid.trim();
    pass.trim();
    if (ssid.length() > 0) {
      staSSID = ssid;
      staPass = pass;
      prefs.putString("sta_ssid", ssid);
      prefs.putString("sta_pass", pass);
      WiFi.disconnect();
      delay(200);
      WiFi.begin(ssid.c_str(), pass.c_str());
      msg = "已保存并尝试连接：" + ssid;
    }
  }
  String page = "<html><head><meta charset='utf-8'><meta http-equiv='refresh' content='4;url=/wifi'></head>"
                "<body style='background:#0f2027;color:#00ffe1;font-family:sans-serif;display:flex;justify-content:center;align-items:center;height:100vh;'>"
                "<div style='text-align:center'><h2>" + msg + "</h2><p>正在返回设置页...</p></div></body></html>";
  server.sendHeader("Content-Type", "text/html; charset=utf-8");
  server.send(200, "text/html", page);
}

// 忘记已保存的WiFi
void handleWifiForget() {
  prefs.remove("sta_ssid");
  prefs.remove("sta_pass");
  staSSID = "";
  staPass = "";
  WiFi.disconnect();
  String page = "<html><head><meta charset='utf-8'><meta http-equiv='refresh' content='3;url=/wifi'></head>"
                "<body style='background:#0f2027;color:#00ffe1;font-family:sans-serif;display:flex;justify-content:center;align-items:center;height:100vh;'>"
                "<div style='text-align:center'><h2>已忘记WiFi，正在返回...</h2></div></body></html>";
  server.sendHeader("Content-Type", "text/html; charset=utf-8");
  server.send(200, "text/html", page);
}

// 计时状态接口（供控制页轮询）
void handleApiStatus() {
  bool staOk = (WiFi.status() == WL_CONNECTED);
  String json = String("{\"date\":\"") + todayDate +
                "\",\"seconds\":" + String(todaySeconds) +
                "\",\"today\":\"" + fmtDuration(todaySeconds) +
                "\",\"staConnected\":" + (staOk ? "true" : "false") +
                ",\"ssid\":\"" + staSSID +
                "\",\"ntpSynced\":" + (ntpSynced ? "true" : "false") +
                ",\"bindcode\":\"" + BIND_CODE +
                "\",\"lastUpload\":\"" + lastUploadResult + "\"}";
  server.sendHeader("Content-Type", "application/json; charset=utf-8");
  server.send(200, "application/json", json);
}

// 手动立即上传
void handleManualUpload() {
  bool ok = uploadToCloud(todayDate, todaySeconds);
  server.sendHeader("Content-Type", "text/plain; charset=utf-8");
  server.send(200, "text/plain", ok ? ("上传成功：" + fmtDuration(todaySeconds)) : lastUploadResult);
}

/* ================= 服务器路由设置 ================= */
void setupServer() {
  server.on("/", handleRoot);

  // 控制路由 - 添加UTF-8头
  server.on("/f", []() {
    manualActive = true;
    motorWifi(1);
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "前进命令已发送");
    manualActive = false;
  });

  server.on("/b", []() {
    manualActive = true;
    motorWifi(2);
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "后退命令已发送");
    manualActive = false;
  });

  server.on("/l", []() {
    manualActive = true;
    motorWifi(3);
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "左转命令已发送");
    manualActive = false;
  });

  server.on("/r", []() {
    manualActive = true;
    motorWifi(4);
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "右转命令已发送");
    manualActive = false;
  });

  server.on("/s", []() {
    manualActive = true;
    motorWifi(0);
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "停止命令已发送");
    manualActive = false;
  });

  // 模式切换路由
  server.on("/mode_off", []() {
    randomMode = RANDOM_OFF;
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "已切换到睡眠模式");
  });

  server.on("/mode_soft", []() {
    randomMode = RANDOM_SOFT;
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "已切换到摆动模式");
  });

  server.on("/mode_normal", []() {
    randomMode = RANDOM_NORMAL;
    server.sendHeader("Content-Type", "text/plain; charset=utf-8");
    server.send(200, "text/plain", "已切换到好奇模式");
  });

  // 计时功能路由
  server.on("/wifi", HTTP_GET, handleWifiPage);
  server.on("/wifi", HTTP_POST, handleWifiSave);
  server.on("/wififorget", handleWifiForget);
  server.on("/api/status", handleApiStatus);
  server.on("/upload", handleManualUpload);

  server.onNotFound(handleRoot);
  server.begin();
}

/* ================= 初始化设置 ================= */
void setup() {
  // 增加启动延迟
  delay(2000);

  // 初始化串口通信
  Serial.begin(115200);
  Serial.println("===== 桌面机器人启动 =====");

  // 初始化电机引脚
  pinMode(STBY, OUTPUT); digitalWrite(STBY, LOW);
  pinMode(LF, OUTPUT); pinMode(LB, OUTPUT);
  pinMode(RF, OUTPUT); pinMode(RB, OUTPUT);
  Serial.println("电机引脚初始化完成");

  // 初始化OLED显示屏
  Wire.begin(OLED_SDA, OLED_SCL);
  if (!display.begin(SSD1306_SWITCHCAPVCC, 0x3C)) {
    Serial.println("OLED初始化失败！");
  } else {
    display.clearDisplay();
    display.setTextSize(1);
    display.setTextColor(SSD1306_WHITE);
    display.setCursor(0, 0);
    display.println("正在启动...");
    display.display();
    Serial.println("OLED初始化完成");
  }

  // 初始化机器人眼睛动画
  roboEyes.begin(SCREEN_WIDTH, SCREEN_HEIGHT, 100);
  roboEyes.setAutoblinker(ON, 3, 2);    // 开启自动眨眼
  roboEyes.setIdleMode(ON, 2, 2);       // 开启空闲模式
  roboEyes.setMood(DEFAULT);            // 设置默认情绪
  Serial.println("机器人眼睛初始化完成");

  // 初始化随机种子
  randomSeed(esp_random());

  // 初始化设备身份与绑定码
  DEVICE_ID = getDeviceID();
  BIND_CODE = getBindCode();
  Serial.println("设备ID: " + DEVICE_ID + "  绑定码: " + BIND_CODE);

  // 初始化计时功能（从Flash恢复数据 + 启动NTP对时）
  setupTimer();

  // 读取本地绑定标记（服务器查不到时以此为准）
  deviceBound = prefs.getBool("bound", false);
  Serial.println(deviceBound ? "[绑定] 本地标记：已绑定" : "[绑定] 本地标记：未绑定，进入绑定模式");

  // 启动WiFi：热点(手机控制) + 家庭WiFi(云端上传) 双模式
  Serial.println("正在启动WiFi热点...");
  WiFi.mode(WIFI_AP_STA);
  WiFi.softAP("桌面机器人");
  
  Serial.print("热点名称: 桌面机器人");
  Serial.print("IP地址: ");
  Serial.println(WiFi.softAPIP());
  Serial.print("MAC地址: ");
  Serial.println(WiFi.softAPmacAddress());

  // 如果有保存的家庭WiFi，自动连接（用于NTP对时和云端上传）
  if (staSSID.length() > 0) {
    Serial.println("正在连接家庭WiFi: " + staSSID);
    WiFi.begin(staSSID.c_str(), staPass.c_str());
  }

  // 启动DNS和Web服务器
  dnsServer.start(53, "*", WiFi.softAPIP());
  setupServer();
  Serial.println("DNS和Web服务器启动完成");

  // 使能电机驱动
  digitalWrite(STBY, HIGH);

  Serial.println("===== 系统启动完成 =====");
  Serial.println("请用手机搜索WiFi：桌面机器人");
  Serial.println("然后访问：192.168.4.1");

  // 开机画面（随后由主循环状态机接管屏幕）
  display.clearDisplay();
  display.setTextSize(2);
  display.setTextColor(SSD1306_WHITE);
  display.setCursor(18, 14);
  display.println("DESK");
  display.setCursor(18, 36);
  display.println("ROBOT");
  display.display();
  delay(900);
}

/* ================= 主循环 ================= */
void loop() {
  // 处理客户端请求（任何模式下网页都保持可用）
  server.handleClient();
  dnsServer.processNextRequest();

  // 家庭WiFi自动重连
  handleWiFiReconnect();

  // ===== 状态机：根据 配网/联网/绑定 情况决定当前模式 =====
  SysState st;
  if (deviceBound)                        st = ST_NORMAL;
  else if (staSSID.length() == 0)         st = ST_SETUP;
  else if (WiFi.status() != WL_CONNECTED) st = ST_CONNECTING;
  else                                    st = ST_BIND;

  // 状态切换时刷新屏幕
  if (st != lastDrawnState) {
    lastDrawnState = st;
    if (st == ST_SETUP)      drawSetupScreen();
    if (st == ST_CONNECTING) drawConnectingScreen();
    if (st == ST_BIND)     { drawBindScreen(); lastBindCheck = 0; }
    if (st == ST_NORMAL)   { display.clearDisplay(); }
  }

  // 未进入眼镜模式时：连着网就每5秒查一次是否已被绑定
  if (st != ST_NORMAL && WiFi.status() == WL_CONNECTED &&
      millis() - lastBindCheck > 5000UL) {
    lastBindCheck = millis();
    if (queryBoundState() == 1) {
      deviceBound = true;
      prefs.putBool("bound", true);
      Serial.println("[绑定] 设备已绑定，进入眼镜模式");
    }
  }

  // 眼镜模式下：每10分钟复查一次（监测网页端解绑）
  if (st == ST_NORMAL && WiFi.status() == WL_CONNECTED &&
      millis() - lastBindCheck > 600000UL) {
    lastBindCheck = millis();
    if (queryBoundState() == 0) {
      deviceBound = false;
      prefs.putBool("bound", false);
      Serial.println("[绑定] 设备已被解绑");
    }
  }

  // 未绑定/未配网：停留在引导画面，不计时不乱动
  if (st != ST_NORMAL) return;

  // 更新机器人眼睛动画
  roboEyes.update();

  // 随机模式控制
  static unsigned long lastTick = 0;
  if (!manualActive && millis() - lastTick > 40) {
    lastTick = millis();

    if (randomMode == RANDOM_SOFT) {
      // 柔和随机模式：低频率小幅度动作
      if (random(120) == 1) {
        MOTOR(random(9), random(6, 18), random(40, 90), 1);
      }
    }
    else if (randomMode == RANDOM_NORMAL) {
      // 正常随机模式：较高频率和幅度动作
      if (random(100) == 1) {
        MOTOR(random(9), random(5, 50), random(10, 100), random(20));
      }
    }
  }

  // 计时功能：秒级累加 + Flash保存 + 云端上传
  updateTimer();

  // 每5秒打印一次连接状态
  static unsigned long lastStatus = 0;
  if (millis() - lastStatus > 5000) {
    lastStatus = millis();
    Serial.print("已连接设备数: ");
    Serial.println(WiFi.softAPgetStationNum());
  }
}
