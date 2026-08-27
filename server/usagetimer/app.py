import sqlite3
import os
import re
import time
import json
import hashlib
import secrets
import threading
import functools
from datetime import date, datetime, timedelta, timezone
from flask import Flask, request, jsonify, session, render_template

app = Flask(__name__)
DB_PATH = os.path.join(os.path.dirname(__file__), "usage.db")
SECRET_FILE = os.path.join(os.path.dirname(__file__), "secret_key")

# ==================== 通知与限额配置（按需修改） ====================
DAILY_LIMIT_SECONDS = 60 * 60      # 每日使用限额：60 分钟（设备未单独设置时）
WARN_AT_RATIO = 0.8                # 提前预警线：达到限额的 80% 时提醒一次
NOTIFY_ONLINE = True               # 设备上线提醒开关
NOTIFY_OFFLINE = True              # 掉线告警开关
OFFLINE_AFTER_SEC = 5 * 60         # 连续 N 秒没有上报即视为离线
OFFLINE_ALERT_HOURS = (8, 22)      # 掉线告警只在该本地小时区间内发送
ADMIN_KEY = "deskrobot-admin-2026" # 管理员口令（开户）

BINDING_SECRET = "deskrobot-bind-7K3fQ"   # 绑定码派生密钥，须与固件一致
# ====================================================================


def _load_secret_key():
    if os.path.exists(SECRET_FILE):
        return open(SECRET_FILE).read().strip()
    key = secrets.token_hex(32)
    with open(SECRET_FILE, "w") as f:
        f.write(key)
    os.chmod(SECRET_FILE, 0o600)
    return key


app.secret_key = _load_secret_key()


def get_db():
    conn = sqlite3.connect(DB_PATH)
    conn.row_factory = sqlite3.Row
    return conn


def init_db():
    with get_db() as conn:
        # usage 表：老结构主键是 date（单设备），迁移为 (date, device)
        row = conn.execute(
            "SELECT name FROM sqlite_master WHERE type='table' AND name='usage'"
        ).fetchone()
        need_migrate = False
        if row:
            cols = [dict(c) for c in conn.execute("PRAGMA table_info(usage)").fetchall()]
            pk_cols = [c["name"] for c in sorted(cols, key=lambda c: c["pk"]) if c["pk"] > 0]
            need_migrate = "device" not in pk_cols
        if need_migrate:
            conn.execute("ALTER TABLE usage RENAME TO usage_old")
            conn.execute("""
                CREATE TABLE usage (
                    date TEXT NOT NULL,
                    device TEXT NOT NULL,
                    seconds INTEGER NOT NULL DEFAULT 0,
                    updated_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
                    PRIMARY KEY (date, device)
                )
            """)
            conn.execute("""
                INSERT OR REPLACE INTO usage (date, device, seconds, updated_at)
                SELECT date, device, seconds, updated_at FROM usage_old
            """)
            conn.execute("DROP TABLE usage_old")
            print("[migrate] usage 表已迁移为 (date, device) 主键")
        elif not row:
            conn.execute("""
                CREATE TABLE usage (
                    date TEXT NOT NULL,
                    device TEXT NOT NULL,
                    seconds INTEGER NOT NULL DEFAULT 0,
                    updated_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP,
                    PRIMARY KEY (date, device)
                )
            """)

        conn.execute("""
            CREATE TABLE IF NOT EXISTS device_state (
                device TEXT PRIMARY KEY,
                last_seen TIMESTAMP,
                last_upload_day TEXT,
                online INTEGER NOT NULL DEFAULT 0,
                warned80 INTEGER NOT NULL DEFAULT 0,
                notified100 INTEGER NOT NULL DEFAULT 0,
                offline_notified INTEGER NOT NULL DEFAULT 0
            )
        """)
        conn.execute("""
            CREATE TABLE IF NOT EXISTS families (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                name TEXT NOT NULL UNIQUE,
                pass_hash TEXT NOT NULL,
                created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
            )
        """)
        conn.execute("""
            CREATE TABLE IF NOT EXISTS bindings (
                device_id TEXT PRIMARY KEY,
                family_id INTEGER NOT NULL,
                alias TEXT NOT NULL DEFAULT '',
                daily_limit INTEGER NOT NULL DEFAULT 0,
                created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
            )
        """)
        conn.execute("""
            CREATE TABLE IF NOT EXISTS notifications (
                id INTEGER PRIMARY KEY AUTOINCREMENT,
                family_id INTEGER NOT NULL,
                device_id TEXT NOT NULL DEFAULT '',
                title TEXT NOT NULL,
                body TEXT NOT NULL DEFAULT '',
                read INTEGER NOT NULL DEFAULT 0,
                created_at TIMESTAMP DEFAULT CURRENT_TIMESTAMP
            )
        """)
        # 老库升级：bindings 增加 daily_limit 列
        bcols = [r["name"] for r in conn.execute("PRAGMA table_info(bindings)").fetchall()]
        if bcols and "daily_limit" not in bcols:
            conn.execute("ALTER TABLE bindings ADD COLUMN daily_limit INTEGER NOT NULL DEFAULT 0")
            print("[migrate] bindings 增加 daily_limit 列")
    print(f"DB ready: {DB_PATH}")


init_db()


def _valid_date(d):
    if not d or len(d) != 10:
        return False
    try:
        date.fromisoformat(d)
        return True
    except ValueError:
        return False


def _is_device_id(s):
    """芯片ID格式：8~16位十六进制"""
    return bool(re.fullmatch(r"[0-9a-f]{8,16}", s or ""))


# ==================== 账号与会话 ====================

def _hash_pass(pw, salt=None):
    salt = salt or secrets.token_hex(16)
    h = hashlib.pbkdf2_hmac("sha256", pw.encode(), salt.encode(), 100_000).hex()
    return f"{salt}${h}"


def _verify_pass(pw, stored):
    try:
        salt, _ = stored.split("$", 1)
    except ValueError:
        return False
    return secrets.compare_digest(_hash_pass(pw, salt), stored)


def login_required(fn):
    @functools.wraps(fn)
    def wrapper(*args, **kwargs):
        if not session.get("fid"):
            return jsonify({"error": "未登录"}), 401
        return fn(*args, **kwargs)
    return wrapper


def current_family():
    with get_db() as conn:
        row = conn.execute(
            "SELECT * FROM families WHERE id = ?", (session.get("fid"),)
        ).fetchone()
    return dict(row) if row else None


def _unread_count(fid):
    with get_db() as conn:
        row = conn.execute(
            "SELECT COUNT(*) AS n FROM notifications WHERE family_id = ? AND read = 0",
            (fid,),
        ).fetchone()
    return row["n"] if row else 0


def family_devices(fid):
    with get_db() as conn:
        rows = conn.execute(
            "SELECT device_id, alias, daily_limit FROM bindings WHERE family_id = ? ORDER BY created_at",
            (fid,),
        ).fetchall()
    return [dict(r) for r in rows]


def _device_family(dev):
    with get_db() as conn:
        row = conn.execute(
            """SELECT f.*, b.alias, b.daily_limit FROM families f
               JOIN bindings b ON b.family_id = f.id
               WHERE b.device_id = ?""",
            (dev,),
        ).fetchone()
    return dict(row) if row else None


# ==================== 设备身份与绑定码 ====================

def binding_code(device_id):
    """绑定码 = md5(密钥:芯片ID) 前8位十六进制转整数 mod 1e6，与固件逻辑一致"""
    h = hashlib.md5(f"{BINDING_SECRET}:{device_id}".encode()).hexdigest()
    return "%06d" % (int(h[:8], 16) % 1_000_000)


def find_device_by_code(code):
    """在所有已上报过的设备里找绑定码匹配的芯片ID"""
    code = (code or "").strip()
    if not re.fullmatch(r"\d{6}", code):
        return None
    with get_db() as conn:
        rows = conn.execute(
            "SELECT device FROM device_state WHERE LENGTH(device) >= 8"
        ).fetchall()
    for r in rows:
        if _is_device_id(r["device"]) and binding_code(r["device"]) == code:
            return r["device"]
    return None


# ==================== 站内通知 ====================

def notify_family(family, dev, title, body):
    """站内通知：写入通知表，家长端页面查看"""
    if not family:
        return
    with get_db() as conn:
        conn.execute(
            "INSERT INTO notifications (family_id, device_id, title, body) VALUES (?, ?, ?, ?)",
            (family["id"], dev or "", title, body),
        )
        conn.commit()
    print(f"[notify] {family.get('name')} <- {title}: {body[:40]}")


def fmt_duration(seconds):
    seconds = max(0, int(seconds))
    m = seconds // 60
    h, m = divmod(m, 60)
    if h <= 0:
        return f"{m} 分钟"
    return f"{h} 小时{(' ' + str(m) + ' 分') if m else ''}"


# ==================== 设备状态与告警 ====================

def _load_state(device):
    with get_db() as conn:
        row = conn.execute(
            "SELECT * FROM device_state WHERE device = ?", (device,)
        ).fetchone()
    return dict(row) if row else None


def _save_state(device, **fields):
    allowed = {"last_seen", "last_upload_day", "online",
               "warned80", "notified100", "offline_notified"}
    cols = {k: v for k, v in fields.items() if k in allowed}
    if not cols:
        return
    keys = list(cols.keys())
    placeholders = ",".join("?" for _ in range(len(keys) + 1))
    sets = ",".join(f"{k}=excluded.{k}" for k in keys)
    sql = f"""
        INSERT INTO device_state (device, {','.join(keys)})
        VALUES ({placeholders})
        ON CONFLICT(device) DO UPDATE SET {sets}
    """
    with get_db() as conn:
        conn.execute(sql, [device] + [cols[k] for k in keys])
        conn.commit()


def _reset_if_new_day(st, today_str):
    if st and st.get("last_upload_day") and st["last_upload_day"] != today_str:
        st["warned80"] = 0
        st["notified100"] = 0
    return st


def handle_device_event(dev, d, seconds):
    """机器人每次上报后调用：维护上下线状态并按所属家庭触发限额提醒"""
    now = datetime.now()
    st = _load_state(dev) or {}
    st = _reset_if_new_day(st, d)

    was_online = bool(
        st.get("online")
        and st.get("last_seen")
        and (now - datetime.fromisoformat(st["last_seen"])).total_seconds() < OFFLINE_AFTER_SEC
    )

    family = _device_family(dev)
    alias = (family or {}).get("alias") or dev
    messages = []

    if not was_online:
        st["offline_notified"] = 0
        if NOTIFY_ONLINE and family:
            messages.append(("上线提醒",
                             f"{alias} 已开机上线。\n今日累计使用：{fmt_duration(seconds)}"))

    limit = DAILY_LIMIT_SECONDS
    if family and family.get("daily_limit"):
        limit = int(family["daily_limit"]) * 60   # 库里存分钟，转成秒；未设置则用全局默认
    if family:
        if seconds >= limit and not st.get("notified100"):
            messages.append(("已达每日限额",
                             f"{alias} 今日已使用 {fmt_duration(seconds)}，"
                             f"超过 {fmt_duration(limit)} 的每日限额。"))
            st["notified100"] = 1
        elif seconds >= limit * WARN_AT_RATIO and not st.get("warned80"):
            messages.append(("接近每日限额",
                             f"{alias} 今日已使用 {fmt_duration(seconds)}，"
                             f"即将达到 {fmt_duration(limit)} 的每日限额。"))
            st["warned80"] = 1

    _save_state(
        dev,
        last_seen=now.isoformat(sep=" "),
        last_upload_day=d,
        online=1,
        warned80=st.get("warned80", 0),
        notified100=st.get("notified100", 0),
        offline_notified=st.get("offline_notified", 0),
    )

    for title, body in messages:
        notify_family(family, dev, title, body)


def _check_offline_once():
    now = datetime.now()
    with get_db() as conn:
        rows = conn.execute(
            "SELECT device, last_seen FROM device_state WHERE online = 1"
        ).fetchall()
    for row in rows:
        last_seen = datetime.fromisoformat(row["last_seen"])
        gap = (now - last_seen).total_seconds()
        if gap >= OFFLINE_AFTER_SEC:
            dev = row["device"]
            st = _load_state(dev) or {}
            family = _device_family(dev)
            alias = (family or {}).get("alias") or dev
            should_alert = (
                NOTIFY_OFFLINE
                and family is not None
                and gap < 24 * 3600
                and OFFLINE_ALERT_HOURS[0] <= now.hour < OFFLINE_ALERT_HOURS[1]
                and not st.get("offline_notified")
            )
            _save_state(dev, online=0,
                        offline_notified=1 if should_alert
                        else st.get("offline_notified", 0))
            print(f"[watch] {alias} 离线（{int(gap)}秒无上报）")
            if should_alert:
                notify_family(family, dev, "设备离线提醒",
                              f"{alias} 已连续 {int(gap // 60)} 分钟没有上传数据，"
                              f"可能是关机或被断电。")


def offline_watcher():
    last_purge = 0.0
    while True:
        try:
            _check_offline_once()
            # 每小时清理一次7天前的旧通知
            if time.time() - last_purge > 3600:
                with get_db() as conn:
                    conn.execute("DELETE FROM notifications WHERE created_at < datetime('now', '-7 days')")
                    conn.commit()
                last_purge = time.time()
        except Exception as e:
            print("[watch] error:", repr(e))
        time.sleep(20)


threading.Thread(target=offline_watcher, daemon=True).start()


# ==================== 页面与接口 ====================

@app.route("/")
def index():
    return render_template("index.html")


@app.route("/api/me")
def me():
    fam = current_family()
    if not fam:
        return jsonify({"logged": False})
    devices = []
    for d in family_devices(fam["id"]):
        st = _load_state(d["device_id"]) or {}
        devices.append({
            "device_id": d["device_id"],
            "alias": d["alias"],
            "daily_limit": d["daily_limit"] or 0,
            "online": bool(st.get("online")),
            "last_seen": st.get("last_seen"),
        })
    return jsonify({"logged": True, "family": fam["name"],
                    "unread": _unread_count(fam["id"]), "devices": devices})


@app.route("/api/login", methods=["POST"])
def login():
    data = request.get_json(force=True, silent=True) or {}
    name = str(data.get("family", "")).strip()
    pw = str(data.get("password", ""))
    if not name or not pw:
        return jsonify({"error": "请填写家庭名和密码"}), 400
    with get_db() as conn:
        row = conn.execute(
            "SELECT * FROM families WHERE name = ?", (name,)
        ).fetchone()
    if not row or not _verify_pass(pw, row["pass_hash"]):
        time.sleep(1)
        return jsonify({"error": "家庭名或密码错误"}), 401
    session["fid"] = row["id"]
    session.permanent = True
    return jsonify({"ok": True, "family": name})


@app.route("/api/logout", methods=["POST"])
def logout():
    session.clear()
    return jsonify({"ok": True})


@app.route("/api/bind", methods=["POST"])
@login_required
def bind():
    fam = current_family()
    data = request.get_json(force=True, silent=True) or {}
    dev = find_device_by_code(data.get("code"))
    if not dev:
        return jsonify({"error": "绑定码无效，或设备尚未开机上报过"}), 400
    existing = _device_family(dev)
    if existing:
        return jsonify({"error": f"该设备已被「{existing['name']}」绑定"}), 400
    alias = str(data.get("alias", "")).strip()[:20] or f"设备{dev[-4:]}"
    with get_db() as conn:
        conn.execute(
            "INSERT INTO bindings (device_id, family_id, alias) VALUES (?, ?, ?)",
            (dev, fam["id"], alias),
        )
        conn.commit()
    print(f"[bind] {fam['name']} 绑定 {alias} ({dev})")
    return jsonify({"ok": True, "device_id": dev, "alias": alias})


@app.route("/api/device_bound")
def device_bound():
    """机器人查询自己是否已被绑定: /api/device_bound?device_id=xx&code=6位绑定码
    查询的同时完成设备登记（否则绑定模式下不上报数据，服务器无从得知该设备）"""
    dev = str(request.args.get("device_id", "")).strip().lower()
    code = str(request.args.get("code", "")).strip()
    if not _is_device_id(dev) or binding_code(dev) != code:
        return jsonify({"error": "invalid device or code"}), 400
    with get_db() as conn:
        conn.execute("""
            INSERT INTO device_state (device) VALUES (?)
            ON CONFLICT(device) DO NOTHING
        """, (dev,))
        conn.commit()
    fam = _device_family(dev)
    return jsonify({"bound": fam is not None})


@app.route("/api/unbind", methods=["POST"])
@login_required
def unbind():
    fam = current_family()
    data = request.get_json(force=True, silent=True) or {}
    dev = str(data.get("device_id", ""))
    with get_db() as conn:
        cur = conn.execute(
            "DELETE FROM bindings WHERE device_id = ? AND family_id = ?",
            (dev, fam["id"]),
        )
        conn.commit()
    if cur.rowcount == 0:
        return jsonify({"error": "设备不存在或不属于当前家庭"}), 400
    return jsonify({"ok": True})


@app.route("/api/device_limit", methods=["POST"])
@login_required
def set_device_limit():
    """设置设备每日限额（分钟）。0=恢复默认(60分钟)；修改后提醒标志立即重算"""
    fam = current_family()
    data = request.get_json(force=True, silent=True) or {}
    dev = str(data.get("device_id", ""))
    try:
        limit = int(data.get("limit_minutes", 0))
    except (TypeError, ValueError):
        return jsonify({"error": "invalid limit"}), 400
    if limit != 0 and not (10 <= limit <= 600):
        return jsonify({"error": "限额需在 10~600 分钟，留空恢复默认60分钟"}), 400
    with get_db() as conn:
        cur = conn.execute(
            "UPDATE bindings SET daily_limit = ? WHERE device_id = ? AND family_id = ?",
            (limit, dev, fam["id"]),
        )
        conn.execute(
            "UPDATE device_state SET warned80 = 0, notified100 = 0 WHERE device = ?",
            (dev,),
        )
        conn.commit()
    if cur.rowcount == 0:
        return jsonify({"error": "设备不存在或不属于当前家庭"}), 400
    print(f"[limit] {fam['name']} 将 {dev} 每日限额设为 {limit or '默认60'} 分钟")
    return jsonify({"ok": True, "limit": limit})


@app.route("/api/usage")
@login_required
def usage():
    """查询本家庭设备的使用数据；device 参数可指定单台，缺省为全部设备求和"""
    fam = current_family()
    devs = [d["device_id"] for d in family_devices(fam["id"])]

    device = request.args.get("device", "")
    if device and device not in devs:
        return jsonify({"error": "无权查看该设备"}), 403
    if not devs:
        return jsonify({"today": 0, "total": 0, "days": []})
    if device:
        devs = [device]

    try:
        days = int(request.args.get("days", 30))
    except ValueError:
        days = 30
    days = max(1, min(days, 90))
    start = (date.today() - timedelta(days=days - 1)).isoformat()

    qmarks = ",".join("?" for _ in devs)
    with get_db() as conn:
        rows = conn.execute(
            f"""SELECT date, SUM(seconds) AS s FROM usage
                WHERE date >= ? AND device IN ({qmarks})
                GROUP BY date ORDER BY date""",
            [start] + devs,
        ).fetchall()
        ua = conn.execute(
            f"""SELECT MAX(updated_at) AS ua FROM usage
                WHERE date >= ? AND device IN ({qmarks})""",
            [start] + devs,
        ).fetchone()
        st_rows = conn.execute(
            f"SELECT online FROM device_state WHERE device IN ({qmarks})",
            devs,
        ).fetchall()
    by_date = {r["date"]: r["s"] for r in rows}
    result = []
    for i in range(days):
        d = (date.today() - timedelta(days=days - 1 - i)).isoformat()
        result.append({"date": d, "seconds": by_date.get(d, 0)})
    today_seconds = by_date.get(date.today().isoformat(), 0)

    # 最后上报时间（SQLite CURRENT_TIMESTAMP 是 UTC，转成毫秒时间戳供前端外推）
    updated_ms = None
    if ua and ua["ua"]:
        try:
            dt = datetime.strptime(ua["ua"], "%Y-%m-%d %H:%M:%S").replace(tzinfo=timezone.utc)
            updated_ms = int(dt.timestamp() * 1000)
        except ValueError:
            pass
    online = any(r["online"] for r in st_rows)

    return jsonify({
        "today": today_seconds,
        "total": sum(v for v in by_date.values()),
        "days": result,
        "updated_at": updated_ms,
        "online": online,
    })


@app.route("/api/upload", methods=["POST"])
def upload():
    """机器人上报: {"date":"2025-01-01","seconds":1234,"device":"deskrobot","device_id":"aabbcc..."}"""
    data = request.get_json(force=True, silent=True)
    if not data:
        return jsonify({"error": "invalid JSON"}), 400
    d = str(data.get("date", "")).strip()
    if not _valid_date(d):
        return jsonify({"error": "invalid date, need YYYY-MM-DD"}), 400
    try:
        seconds = int(data.get("seconds", 0))
    except (TypeError, ValueError):
        return jsonify({"error": "invalid seconds"}), 400
    if seconds < 0 or seconds > 172800:
        return jsonify({"error": "seconds out of range"}), 400

    device_id = str(data.get("device_id", "")).strip().lower()
    device = device_id if _is_device_id(device_id) else str(data.get("device", "deskrobot"))[:32]

    with get_db() as conn:
        conn.execute("""
            INSERT INTO usage (date, device, seconds, updated_at)
            VALUES (?, ?, ?, CURRENT_TIMESTAMP)
            ON CONFLICT(date, device) DO UPDATE SET
                seconds = excluded.seconds,
                updated_at = CURRENT_TIMESTAMP
        """, (d, device, seconds))
        conn.commit()

    try:
        handle_device_event(device, d, seconds)
    except Exception as e:
        print("[upload] notify error:", repr(e))

    return jsonify({"ok": True, "date": d, "seconds": seconds, "device": device})


@app.route("/api/notifications")
@login_required
def get_notifications():
    """家长端通知列表（最近30条）+ 未读数"""
    fam = current_family()
    with get_db() as conn:
        rows = conn.execute(
            "SELECT id, title, body, read, created_at FROM notifications"
            " WHERE family_id = ? ORDER BY id DESC LIMIT 30",
            (fam["id"],),
        ).fetchall()
    return jsonify({"unread": _unread_count(fam["id"]),
                    "items": [dict(r) for r in rows]})


@app.route("/api/notifications/read", methods=["POST"])
@login_required
def read_notifications():
    fam = current_family()
    with get_db() as conn:
        conn.execute("UPDATE notifications SET read = 1 WHERE family_id = ? AND read = 0",
                     (fam["id"],))
        conn.commit()
    return jsonify({"ok": True})


@app.route("/api/admin/family", methods=["POST"])
def admin_create_family():
    """开户: POST {"key":"ADMIN_KEY","name":"某某家","password":"xxx"}"""
    data = request.get_json(force=True, silent=True) or {}
    if data.get("key") != ADMIN_KEY:
        return jsonify({"error": "forbidden"}), 403
    name = str(data.get("name", "")).strip()[:32]
    pw = str(data.get("password", ""))
    if not name or len(pw) < 6:
        return jsonify({"error": "需要 name 和至少6位 password"}), 400
    try:
        with get_db() as conn:
            conn.execute(
                "INSERT INTO families (name, pass_hash) VALUES (?, ?)",
                (name, _hash_pass(pw)),
            )
            conn.commit()
    except sqlite3.IntegrityError:
        return jsonify({"error": "家庭名已存在"}), 400
    return jsonify({"ok": True, "family": name})


if __name__ == "__main__":
    app.run(host="0.0.0.0", port=6011, debug=False)
