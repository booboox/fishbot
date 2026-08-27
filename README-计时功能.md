# 桌面机器人 · 每日使用时间计时功能

给 ESP32-C3 SuperMini 桌面机器人增加的**每日使用时间统计**功能：

- ✅ 开机自动计时，关机自动停止（数据存 Flash，断电不丢失）
- ✅ 按"天"统计（连上家庭 WiFi 后通过 NTP 自动对时，跨天自动归零）
- ✅ 每 60 秒自动上传到阿里云服务器（家长网页实时可查，秒级跳动显示）
- ✅ 手机控制页 + WiFi 配网页；机器人三态开机流程：配网 → 绑定 → 眼镜模式
- ✅ 多家庭账号隔离，家长登录后才能查看；设备通过 6 位绑定码绑定
- ✅ 每设备每日限额（默认 60 分钟，可单独设置），接近/达到限额站内通知
- ✅ 家长网页：当天时长 + 最近 7 天柱状图 + 14 天明细 + 站内通知中心

---

## 一、家长查看网页（已完成部署）

> **网页地址：** https://mobi666.ccwu.cc/deskrobot/ （推荐，HTTPS）
>
> 备用地址：http://8.136.110.80/tcx/deskrobot/usage/ （IP直连）

### 家长端账号（booboox 家）

| 项目 | 值 |
|------|-----|
| 家庭名 | `booboox家` |
| 密码 | `jqr-0c95524f` |

> 注意：本文档含密码，请勿外传。其他家庭请用管理员接口另行开户，不同家庭数据完全隔离。

打开网页 → 输入家庭名和密码登录，即可看到：

- 今日使用时长（大字秒级跳动，设备离线自动冻结并标注）
- 累计总时长 / 平均每天 / 有使用记录天数
- 最近 7 天柱状图
- 最近 14 天明细表格
- 页面每 30 秒自动对账刷新，在线状态每 15 秒刷新
- 「通知」中心：设备上线 / 接近限额 / 达到限额 / 离线告警（未读红点提示）
- 「设备管理」：绑定/解绑设备、设置每台设备的每日限额

### 设备绑定流程（新机器人接入）

1. 机器人首次上电 → 屏幕进入配网引导（连机器人热点 → `192.168.4.1` → 设置家庭 WiFi）
2. 联网后未绑定 → 屏幕大字显示 **6 位绑定码**
3. 家长网页 → 设备管理 → 输入绑定码 + 起名 → 绑定成功后机器人自动进入眼镜模式

> 备用地址（走域名，国内网络可能不稳定）：http://api.mobi666.ccwu.cc/tcx/deskrobot/usage/
>
> 说明：机器人固件上传仍直连 IP（8.136.110.80:80），不受域名影响。

---

## 二、机器人端使用步骤

### 1. 烧录固件

用 Arduino IDE 打开 `jiqiren.ino`（与 `FluxGarage_RoboEyes.h` 放在同一目录），开发板选择 **ESP32C3 Dev Module**，烧录即可。所需库（本机已装）：

- Adafruit SSD1306 / Adafruit GFX / Adafruit BusIO
- 无需其他库（WiFi/WebServer/Preferences/HTTPClient 均为 ESP32 自带）

### 2. 配置家庭 WiFi（只需一次，网页配网）

1. 机器人开机后，手机搜索并连接热点 **「桌面机器人」**
2. 浏览器打开 **192.168.4.1**
3. 控制页下方有「今日使用时间」面板，点 **WiFi设置**
4. 在扫描列表里点选你家 WiFi → 输入密码 → **保存并连接**
5. 机器人会自动连上家庭 WiFi（NTP 对时 + 定时上传云端），同时热点保留，手机控制不受影响

> 连上家庭 WiFi 后约 1 分钟内，家长网页就能看到数据了。
> 换 WiFi / 忘密码：控制页 → WiFi设置 → 「忘记已保存的WiFi」。

### 3. 验证计时是否正常

- OLED 左上角显示 `TODAY xx:xx:xx`，开机即走表 ✅
- 控制页「今日使用时间」面板每 3 秒刷新
- 点「立即上传」可手动上传一次，看「云端上传」状态是否为"成功"
- 断开电源再开机，时间会接着上次继续累计（最多丢 10 秒）

---

## 三、技术说明（比赛答辩可用）

| 需求 | 实现方式 |
|------|----------|
| 开机计时 | `loop()` 里用 `millis()` 秒级累加，开机即开始 |
| 关机停止 | 每 10 秒把累计秒数写入 NVS Flash，断电最多丢 10 秒，开机恢复续计 |
| 按天统计 | 连网后 NTP 对时（北京时间 UTC+8），跨天自动上传前一天并归零 |
| 上传云端 | HTTP POST JSON 到阿里云服务器，每 60 秒一次 + 跨天一次 + 手动按钮 |
| 家长查看 | 服务器 Flask + SQLite 存储，网页展示当天 + 历史 |
| 网页配网 | 机器人热点内嵌 WiFi 设置页，凭据存 Flash |

### 关键代码位置（jiqiren.ino）

- 配置区：第 27~35 行（服务器地址、上传/保存间隔）
- 计时逻辑：`setupTimer()` / `updateTimer()` / `saveTimer()`
- 跨天处理：`handleDateRollover()`
- 云端上传：`uploadToCloud()`（轻量 WiFiClient 实现，不占 TLS 库空间）
- 配网页面：`handleWifiPage()` / `handleWifiSave()`
- 状态接口：`handleApiStatus()`（控制页轮询用）

---

## 四、服务器端（已部署完毕，仅供参考）

| 项目 | 位置 |
|------|------|
| Flask 应用 | `/opt/usagetimer/app.py`（端口 6011） |
| 家长网页模板 | `/opt/usagetimer/templates/index.html` |
| 数据库 | `/opt/usagetimer/usage.db`（SQLite，含 families/bindings/notifications 表） |
| 系统服务 | `usagetimer.service`（开机自启，随系统崩溃自动重启） |
| 上传接口 | `POST /tcx/deskrobot/usage/api/upload` |
| 绑定查询 | `GET /tcx/deskrobot/usage/api/device_bound`（机器人轮询） |
| 家长接口 | 登录/设备/通知等，均需登录会话 |

常用运维命令：

```bash
systemctl status usagetimer      # 查看服务状态
systemctl restart usagetimer     # 重启服务
journalctl -u usagetimer -f      # 查看日志
```

给新家庭开户（管理员操作）：

```bash
curl -X POST https://mobi666.ccwu.cc/deskrobot/api/admin/family \
  -H "Content-Type: application/json" \
  -d '{"key":"deskrobot-admin-2026","name":"张三家","password":"至少6位密码"}'
```

接口格式（机器人上传）：

```json
POST http://8.136.110.80/tcx/deskrobot/usage/api/upload
{"date": "2026-08-25", "seconds": 3600, "device": "deskrobot", "device_id": "188f6601cc9c"}
```

---

## 五、常见问题

**Q: 家长网页打不开？**
检查服务器 `systemctl status usagetimer` 是否 running；服务器需放行 80 端口（阿里云安全组）。

**Q: 网页显示"仅热点模式"？**
机器人没连上家庭 WiFi，去 192.168.4.1 → WiFi设置 重新配置。

**Q: 断电后时间会丢吗？**
最多丢 10 秒（保存间隔），其余都会恢复。间隔可改 `SAVE_INTERVAL`。

**Q: 为什么不用 api.mobi666.ccwu.cc 域名？**
该域名走了 Cloudflare CDN，国内网络访问不稳定（实测连接被重置），所以机器人直接连服务器 IP，稳定可靠。
