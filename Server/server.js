const express = require('express');
const { WebSocketServer } = require('ws');
const path = require('path');
const fs = require('fs');
const crypto = require('crypto');
const db = require('./db');

const app = express();
app.use(express.json());

const PORT = 3000;

// ====== CẤU HÌNH CAMERA ======
// IP camera được đặt từ ô nhập trên web (POST /api/cam). Giá trị dưới chỉ là mặc định lúc server mới khởi động.
let camIp = process.env.CAM_IP || '';
const IPV4_RE = /^(25[0-5]|2[0-4]\d|1?\d?\d)(\.(25[0-5]|2[0-4]\d|1?\d?\d)){3}$/;
const SNAP_DIR = path.join(__dirname, 'captures');
fs.mkdirSync(SNAP_DIR, { recursive: true });

// ====== CÔNG SUẤT 3 ĐÈN (W) để tính điện năng tiết kiệm ======
// (bản cũ dùng LED_WATT nhưng chưa khai báo nên /api/energy báo lỗi)
const LED_WATT = [3, 3, 3];   // gian 1, gian 2, lối vào: đổi theo công suất thật của đèn

// UID thẻ: 4 byte đầu, hex viết hoa (giống STM32 và ESP32), ví dụ A1B2C3D4
const UID_RE = /^[0-9A-F]{8}$/;

let lastPacket = null;      // gói dữ liệu mới nhất từ ESP32

function logEvent(type) {
    db.query('INSERT INTO customer_events (ts, type) VALUES (?, ?)', [new Date(), type])
        .catch(e => console.error('❌ MySQL (customer_events):', e.message));
}

// Bỏ dấu tiếng Việt để đưa vào SMS (SMS dạng GSM không có dấu)
const toAscii = s => String(s || '')
    .normalize('NFD').replace(/[\u0300-\u036f]/g, '')
    .replace(/đ/g, 'd').replace(/Đ/g, 'D')
    .replace(/[^\x20-\x7E]/g, '').replace(/[,*$]/g, ' ')
    .trim().slice(0, 40);

// Ghi số liệu cảm biến mỗi 60 giây
let lastSensorLog = 0;
const num = v => (typeof v === 'number' && Number.isFinite(v)) ? v : null;
function logSensors(d) {
    const now = Date.now();
    if (now - lastSensorLog < 60000) return;
    lastSensorLog = now;
    const m = /CNT=(\d+)/.exec(d.stm32_data || '');
    const L = d.lighting || {};
    db.query(
        `INSERT INTO sensor_readings
         (ts,temp1,hum1,weight1,fan1,temp2,hum2,weight2,fan2,light,customers,duty1,duty2,duty3,lstate)
         VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`,
        [new Date(), num(d.zone1.temp), num(d.zone1.humidity), num(d.zone1.weight), num(d.zone1.fan_percent),
        num(d.zone2.temp), num(d.zone2.humidity), num(d.zone2.weight), num(d.zone2.fan_percent),
        num(d.environment && d.environment.light), m ? parseInt(m[1], 10) : null,
        num(L.z1), num(L.z2), num(L.lobby), L.state || null]
    ).catch(e => console.error('❌ MySQL (sensor_readings):', e.message));
}

// Chặn tải các file chứa mã nguồn / mật khẩu CSDL qua đường static
app.use((req, res, next) => {
    if (/^\/(server|db)\.js$|^\/package(-lock)?\.json$|^\/node_modules(\/|$)|^\/\.env/i.test(req.path)) {
        return res.status(404).end();
    }
    next();
});


// ====================== ĐĂNG NHẬP ======================
// Đổi user/mật khẩu bằng biến môi trường DASH_USER, DASH_PASS (hoặc sửa trực tiếp 2 giá trị mặc định dưới đây)
const DASH_USER = process.env.DASH_USER || 'admin';
const DASH_PASS = process.env.DASH_PASS || 'admin123';
const SESSION_MS = 12 * 3600 * 1000;      // đăng nhập có hiệu lực 12 giờ

const sessions = new Map();               // token -> thời điểm hết hạn
const failed = new Map();                 // ip -> { n, until }

const sameStr = (a, b) => {
    const ha = crypto.createHash('sha256').update(String(a)).digest();
    const hb = crypto.createHash('sha256').update(String(b)).digest();
    return crypto.timingSafeEqual(ha, hb);
};
const getCookie = (header, name) => {
    const m = new RegExp('(?:^|;\\s*)' + name + '=([^;]+)').exec(header || '');
    return m ? m[1] : null;
};
const validSession = header => {
    const t = getCookie(header, 'sid');
    const exp = t && sessions.get(t);
    if (!exp) return false;
    if (exp < Date.now()) { sessions.delete(t); return false; }
    return true;
};

app.get('/login', (req, res) => {
    if (validSession(req.headers.cookie)) return res.redirect('/');
    res.sendFile(path.join(__dirname, 'login.html'));
});

app.post('/api/login', (req, res) => {
    const ip = req.socket.remoteAddress;
    const f = failed.get(ip);
    if (f && f.until > Date.now()) return res.status(429).json({ error: 'Sai quá nhiều lần, thử lại sau 1 phút' });

    const { username, password } = req.body || {};
    if (sameStr(username, DASH_USER) && sameStr(password, DASH_PASS)) {
        failed.delete(ip);
        const token = crypto.randomBytes(32).toString('hex');
        sessions.set(token, Date.now() + SESSION_MS);
        res.setHeader('Set-Cookie', `sid=${token}; HttpOnly; SameSite=Lax; Path=/; Max-Age=${SESSION_MS / 1000}`);
        return res.json({ ok: true });
    }
    const n = (f ? f.n : 0) + 1;
    failed.set(ip, n >= 5 ? { n: 0, until: Date.now() + 60000 } : { n, until: 0 });   // sai 5 lần: khóa 1 phút
    res.status(401).json({ error: 'Sai tên đăng nhập hoặc mật khẩu' });
});

app.post('/api/logout', (req, res) => {
    sessions.delete(getCookie(req.headers.cookie, 'sid'));
    res.setHeader('Set-Cookie', 'sid=; HttpOnly; SameSite=Lax; Path=/; Max-Age=0');
    res.json({ ok: true });
});

// Từ đây trở xuống (trang web, API, ảnh chụp) đều phải đăng nhập
app.use((req, res, next) => {
    if (validSession(req.headers.cookie)) return next();
    if (req.path.startsWith('/api/') || req.path.startsWith('/captures/')) {
        return res.status(401).json({ error: 'Chưa đăng nhập' });
    }
    res.redirect('/login');
});

// ====== IP CAMERA: lấy từ ô nhập trên web ======
app.get('/api/cam', (req, res) => res.json({ ip: camIp }));
app.post('/api/cam', (req, res) => {
    const ip = String((req.body && req.body.ip) || '').trim();
    if (!IPV4_RE.test(ip)) return res.status(400).json({ error: 'IP không hợp lệ' });
    camIp = ip;
    res.json({ ok: true, ip });
});

// Phục vụ các file tĩnh (HTML, CSS, JS) từ thư mục hiện tại
app.use(express.static(path.join(__dirname)));

// Phục vụ ảnh sự cố
app.use('/captures', express.static(SNAP_DIR));

// Dashboard mới mở sẽ lấy 12 ảnh gần nhất
app.get('/api/captures', (req, res) => {
    const files = fs.readdirSync(SNAP_DIR)
        .filter(f => f.endsWith('.jpg'))
        .map(f => ({ f, t: fs.statSync(path.join(SNAP_DIR, f)).mtimeMs }))
        .sort((a, b) => b.t - a.t)
        .slice(0, 12)
        .map(({ f, t }) => ({
            url: '/captures/' + f,
            type: f.includes('_SMOKE_') ? 'SMOKE' : f.includes('_THEFT_') ? 'THEFT' : f.includes('_RFID_') ? 'RFID' : 'INTRUSION',
            time: t
        }));
    res.json(files);
});

app.get('/api/traffic', async (req, res) => {
    try {
        const days = Math.min(parseInt(req.query.days, 10) || 7, 90);
        const since = new Date(Date.now() - days * 86400000);
        const [rows] = await db.query(
            `SELECT DATE_FORMAT(ts,'%Y-%m-%d') d, HOUR(ts) h,
                    SUM(type='in') ins, SUM(type='out') outs
             FROM customer_events
             WHERE ts >= ? ${req.query.real === '1' ? 'AND sim = 0' : ''}
             GROUP BY d, h`, [since]);

        const todayStr = new Date().toLocaleDateString('sv-SE');   // YYYY-MM-DD
        const inByHour = Array(24).fill(0), todayIn = Array(24).fill(0);
        let totalIn = 0, totalOut = 0;
        const dayKeys = new Set();
        rows.forEach(r => {
            const ins = Number(r.ins), outs = Number(r.outs);
            dayKeys.add(r.d);
            inByHour[r.h] += ins; totalIn += ins; totalOut += outs;
            if (r.d === todayStr) todayIn[r.h] += ins;
        });

        const nDays = Math.max(dayKeys.size, 1);
        const avgIn = inByHour.map(v => +(v / nDays).toFixed(1));
        const open = []; for (let h = 8; h <= 21; h++) open.push(h);
        const mean = open.reduce((s, h) => s + avgIn[h], 0) / open.length;
        let peakHour = null, quietHour = null;
        if (totalIn > 0) {
            peakHour = open.reduce((a, h) => avgIn[h] > avgIn[a] ? h : a, open[0]);
            quietHour = open.reduce((a, h) => avgIn[h] < avgIn[a] ? h : a, open[0]);
        }
        const peakHours = open.filter(h => avgIn[h] > 0 && avgIn[h] >= 1.5 * mean);

        res.json({
            days, daysWithData: dayKeys.size, avgIn, todayIn, totalIn, totalOut,
            peakHour, peakValue: peakHour === null ? 0 : avgIn[peakHour],
            peakHours, quietHour, mean: +mean.toFixed(1)
        });
    } catch (e) {
        res.status(500).json({ error: e.message });
    }
});

app.get('/api/incidents', async (req, res) => {
    try {
        let rows;
        try {
            [rows] = await db.query('SELECT ts, type, snapshot, uid, product_name FROM incidents ORDER BY ts DESC LIMIT 30');
        } catch (e) {
            if (e.code !== 'ER_BAD_FIELD_ERROR') throw e;   // bảng incidents chưa thêm cột uid/product_name
            [rows] = await db.query('SELECT ts, type, snapshot FROM incidents ORDER BY ts DESC LIMIT 30');
        }
        res.json(rows);
    } catch (e) { res.status(500).json({ error: e.message }); }
});

app.get('/api/today', async (req, res) => {
    try {
        const [[r]] = await db.query(
            `SELECT COALESCE(SUM(type='in'),0) ins, COALESCE(SUM(type='out'),0) outs
             FROM customer_events WHERE ts >= CURDATE()`);
        res.json({ in: Number(r.ins), out: Number(r.outs) });
    } catch (e) { res.status(500).json({ error: e.message }); }
});

app.get('/api/daily', async (req, res) => {
    try {
        const m = /^(\d{4})-(\d{2})$/.exec(req.query.month || '');
        const now = new Date();
        const y = m ? +m[1] : now.getFullYear(), mo = m ? +m[2] - 1 : now.getMonth();
        const start = new Date(y, mo, 1), end = new Date(y, mo + 1, 1);
        const n = new Date(y, mo + 1, 0).getDate();
        const [rows] = await db.query(
            `SELECT DAY(ts) d, SUM(type='in') ins FROM customer_events WHERE ts >= ? AND ts < ? GROUP BY d`,
            [start, end]);
        const days = Array(n).fill(0);
        rows.forEach(r => { days[r.d - 1] = Number(r.ins); });
        res.json({ month: `${y}-${String(mo + 1).padStart(2, '0')}`, days, total: days.reduce((a, b) => a + b, 0) });
    } catch (e) { res.status(500).json({ error: e.message }); }
});

app.get('/api/energy', async (req, res) => {
    try {
        const days = Math.min(parseInt(req.query.days, 10) || 1, 30);
        const since = new Date(Date.now() - days * 86400000);
        const [rows] = await db.query(
            `SELECT HOUR(ts) h, COUNT(*) n, AVG(duty1) d1, AVG(duty2) d2, AVG(duty3) d3
             FROM sensor_readings WHERE ts >= ? AND duty1 IS NOT NULL AND duty2 IS NOT NULL AND duty3 IS NOT NULL
             GROUP BY h`, [since]);

        const wBase = LED_WATT[0] + LED_WATT[1] + LED_WATT[2];
        let used = 0, base = 0;
        const savedByHour = Array(24).fill(null);
        rows.forEach(r => {
            const hours = Number(r.n) / 60;                       // mỗi dòng ≈ 1 phút
            const wUsed = (r.d1 * LED_WATT[0] + r.d2 * LED_WATT[1] + r.d3 * LED_WATT[2]) / 100;
            used += wUsed * hours; base += wBase * hours;
            savedByHour[r.h] = Math.round(100 - 100 * wUsed / wBase);
        });
        res.json({
            days, usedKWh: +(used / 1000).toFixed(3), baseKWh: +(base / 1000).toFixed(3),
            savedPercent: base ? +(100 * (1 - used / base)).toFixed(1) : 0, savedByHour
        });
    } catch (e) { res.status(500).json({ error: e.message }); }
});

// ====================== RFID: SẢN PHẨM, THẺ, THANH TOÁN ======================

// Danh sách sản phẩm (cho ô chọn khi gán thẻ)
app.get('/api/products', async (req, res) => {
    try {
        const [rows] = await db.query('SELECT id, name, price FROM products ORDER BY name');
        res.json(rows);
    } catch (e) { res.status(500).json({ error: e.message }); }
});

// Thêm sản phẩm mới
app.post('/api/products', async (req, res) => {
    const name = String(req.body.name || '').trim().slice(0, 100);
    const price = parseInt(req.body.price, 10);
    if (!name || !Number.isFinite(price) || price < 0) {
        return res.status(400).json({ error: 'Tên hoặc giá không hợp lệ' });
    }
    try {
        const [r] = await db.query('INSERT INTO products (name, price) VALUES (?, ?)', [name, price]);
        res.json({ id: r.insertId });
    } catch (e) {
        if (e.code === 'ER_DUP_ENTRY') return res.status(409).json({ error: 'Sản phẩm này đã tồn tại' });
        res.status(500).json({ error: e.message });
    }
});

// Tồn kho theo thẻ: số thẻ còn gắn trên hàng chưa bán, và số thẻ đã thanh toán nhưng chưa được tháo
app.get('/api/inventory', async (req, res) => {
    try {
        const [rows] = await db.query(
            `SELECT p.id, p.name, p.price,
                    COALESCE(SUM(t.status = 'ATTACHED'), 0) AS on_shelf,
                    COALESCE(SUM(t.status = 'PAID'), 0) AS paid_attached
             FROM products p LEFT JOIN tags t ON t.product_id = p.id
             GROUP BY p.id, p.name, p.price ORDER BY p.name`);
        res.json(rows.map(r => ({
            id: r.id, name: r.name, price: r.price,
            on_shelf: Number(r.on_shelf), paid_attached: Number(r.paid_attached)
        })));
    } catch (e) { res.status(500).json({ error: e.message }); }
});

// Tra thẻ theo UID
app.get('/api/tags/:uid', async (req, res) => {
    const uid = String(req.params.uid || '').toUpperCase();
    if (!UID_RE.test(uid)) return res.status(400).json({ error: 'UID không hợp lệ' });
    try {
        const [rows] = await db.query(
            `SELECT t.uid, t.status, p.id AS product_id, p.name, p.price
             FROM tags t LEFT JOIN products p ON p.id = t.product_id
             WHERE t.uid = ?`, [uid]);
        if (!rows.length) return res.status(404).json({ error: 'Thẻ chưa gán' });
        res.json(rows[0]);
    } catch (e) { res.status(500).json({ error: e.message }); }
});

// Gán thẻ cho sản phẩm. Thẻ mới thì thêm, thẻ cũ thì ghi đè (chính là "tái sử dụng")
app.post('/api/tags/assign', async (req, res) => {
    const uid = String(req.body.uid || '').toUpperCase();
    const productId = parseInt(req.body.productId, 10);
    if (!UID_RE.test(uid) || !Number.isFinite(productId)) {
        return res.status(400).json({ error: 'UID hoặc sản phẩm không hợp lệ' });
    }
    try {
        const [p] = await db.query('SELECT id FROM products WHERE id = ?', [productId]);
        if (!p.length) return res.status(400).json({ error: 'Sản phẩm không tồn tại' });
        await db.query(
            `INSERT INTO tags (uid, product_id, status) VALUES (?, ?, 'ATTACHED')
             ON DUPLICATE KEY UPDATE product_id = VALUES(product_id), status = 'ATTACHED'`,
            [uid, productId]);
        res.json({ ok: true });
    } catch (e) { res.status(500).json({ error: e.message }); }
});

// Thanh toán: nhận danh sách UID, tạo hóa đơn, đổi trạng thái thẻ sang PAID. Giá luôn lấy từ CSDL
app.post('/api/checkout', async (req, res) => {
    const raw = Array.isArray(req.body.uids) ? req.body.uids : [];
    const uids = [...new Set(raw.map(u => String(u).toUpperCase()))];
    if (!uids.length || uids.some(u => !UID_RE.test(u))) {
        return res.status(400).json({ error: 'Giỏ hàng trống hoặc UID không hợp lệ' });
    }
    const conn = typeof db.getConnection === 'function' ? await db.getConnection() : db;
    try {
        await conn.beginTransaction();
        const items = [];
        for (const uid of uids) {
            const [rows] = await conn.query(
                `SELECT t.status, p.name, p.price FROM tags t
                 JOIN products p ON p.id = t.product_id WHERE t.uid = ? FOR UPDATE`, [uid]);
            if (!rows.length) throw new Error(`Thẻ ${uid} chưa gán sản phẩm`);
            if (rows[0].status !== 'ATTACHED') throw new Error(`Thẻ ${uid} (${rows[0].name}) đã thanh toán rồi`);
            items.push({ uid, name: rows[0].name, price: Number(rows[0].price) });
        }
        const total = items.reduce((s, i) => s + i.price, 0);
        const [inv] = await conn.query('INSERT INTO invoices (total) VALUES (?)', [total]);
        for (const i of items) {
            await conn.query(
                'INSERT INTO invoice_items (invoice_id, uid, product_name, price) VALUES (?,?,?,?)',
                [inv.insertId, i.uid, i.name, i.price]);
            await conn.query("UPDATE tags SET status = 'PAID' WHERE uid = ?", [i.uid]);
        }
        await conn.commit();
        console.log(`🧾 Hóa đơn #${inv.insertId}: ${items.length} món, ${total} đ`);
        res.json({ invoiceId: inv.insertId, total, items });
    } catch (e) {
        try { await conn.rollback(); } catch (_) { }
        res.status(400).json({ error: e.message });
    } finally {
        if (typeof conn.release === 'function') conn.release();
    }
});

// Hóa đơn gần đây
app.get('/api/invoices', async (req, res) => {
    try {
        const [inv] = await db.query('SELECT id, total, created_at FROM invoices ORDER BY id DESC LIMIT 10');
        if (!inv.length) return res.json([]);
        const [items] = await db.query(
            'SELECT invoice_id, uid, product_name, price FROM invoice_items WHERE invoice_id IN (?)',
            [inv.map(i => i.id)]);
        res.json(inv.map(i => ({
            id: i.id, total: Number(i.total), created_at: i.created_at,
            items: items.filter(x => x.invoice_id === i.id).map(x => ({ uid: x.uid, name: x.product_name, price: Number(x.price) }))
        })));
    } catch (e) { res.status(500).json({ error: e.message }); }
});

// Khởi động HTTP Server trên cổng 3000
const server = app.listen(PORT, () => {
    console.log(`🚀 Smart Store Server đang chạy tại: http://localhost:${PORT}`);
    if (DASH_PASS === 'admin123') console.warn('⚠️ Đang dùng mật khẩu mặc định, hãy đổi DASH_PASS');
});

// Khởi tạo WebSocket Server gắn chung với HTTP Server
const wss = new WebSocketServer({ server });

function broadcast(obj) {
    const s = JSON.stringify(obj);
    wss.clients.forEach((client) => {
        if (client.readyState === 1) client.send(s);
    });
}

// Chỉ gửi cho ESP32 (kết nối nào đã từng gửi gói cảm biến zone1/zone2)
function sendToEsp(obj) {
    const s = JSON.stringify(obj);
    wss.clients.forEach((client) => {
        if (client.isEsp && client.readyState === 1) client.send(s);
    });
}

// ====== CHỤP ẢNH KHI CÓ SỰ CỐ ======
const sleep = ms => new Promise(r => setTimeout(r, ms));
const lastSnap = {};

async function camControl(variable, val) {
    if (!camIp) throw new Error('Chưa nhập IP camera');
    await fetch(`http://${camIp}/control?var=${variable}&val=${val}`,
        { signal: AbortSignal.timeout(3000) });
}

// extra (không bắt buộc): { uid, product_name } cho báo động gian lận ở cổng
async function captureSnapshot(type, extra = null) {
    const now = Date.now();
    const key = type + ':' + ((extra && extra.uid) || '');
    if (lastSnap[key] && now - lastSnap[key] < 10000) return;
    lastSnap[key] = now;

    let incidentId = null;
    try {
        let r;
        if (extra) {
            try {
                [r] = await db.query(
                    'INSERT INTO incidents (ts, type, snapshot, uid, product_name) VALUES (?, ?, NULL, ?, ?)',
                    [new Date(), type, extra.uid || null, extra.product_name || null]);
            } catch (e) {
                if (e.code !== 'ER_BAD_FIELD_ERROR') throw e;
                console.error('⚠️ Bảng incidents chưa có cột uid/product_name, hãy chạy ALTER TABLE rồi khởi động lại');
                [r] = await db.query('INSERT INTO incidents (ts, type, snapshot) VALUES (?, ?, NULL)', [new Date(), type]);
            }
        } else {
            [r] = await db.query('INSERT INTO incidents (ts, type, snapshot) VALUES (?, ?, NULL)', [new Date(), type]);
        }
        incidentId = r.insertId;
    } catch (e) { console.error('❌ MySQL (incidents):', e.message); }

    try { await camControl('framesize', 9); await sleep(800); } catch (e) { }

    for (let i = 1; i <= 3; i++) {
        try {
            if (!camIp) throw new Error('Chưa nhập IP camera trên web');
            const r = await fetch(`http://${camIp}/capture?_=${Date.now()}`, { signal: AbortSignal.timeout(5000) });
            if (!r.ok) throw new Error('HTTP ' + r.status);
            const buf = Buffer.from(await r.arrayBuffer());
            const name = `${new Date().toISOString().replace(/[:.]/g, '-')}_${type}_${i}.jpg`;
            fs.writeFileSync(path.join(SNAP_DIR, name), buf);
            if (i === 1 && incidentId) {
                db.query('UPDATE incidents SET snapshot = ? WHERE id = ?', [name, incidentId])
                    .catch(e => console.error('❌ MySQL (incidents):', e.message));
            }
            broadcast({ snapshot: { url: '/captures/' + name, type, time: Date.now() } });
        } catch (e) {
            console.error('❌ Chụp ảnh lỗi:', e.message);
        }
        await sleep(1000);
    }
    try { await camControl('framesize', 5); } catch (e) { }
}

// Gian lận ở cổng ra: STM32 đọc được thẻ còn gắn trên hàng -> tra tên sản phẩm, báo dashboard, trả tên cho ESP32
async function handleTheft(rawUid) {
    const uid = String(rawUid || '').toUpperCase().replace(/[^0-9A-F]/g, '').slice(0, 14);
    let name = null, status = null;
    try {
        const [rows] = await db.query(
            `SELECT t.status, p.name FROM tags t
             LEFT JOIN products p ON p.id = t.product_id WHERE t.uid = ?`, [uid]);
        if (rows.length) { name = rows[0].name; status = rows[0].status; }
    } catch (e) { console.error('❌ MySQL (tra thẻ cổng):', e.message); }

    console.log(`🚨 Gian lận ở cổng: ${name || 'thẻ chưa đăng ký'} (${uid}) ${status === 'PAID' ? '[đã thanh toán, chưa tháo thẻ]' : ''}`);
    broadcast({ alert: 'THEFT', uid, product: name, status });
    if (name) sendToEsp({ item: toAscii(name) });          // ESP32 chuyển sang STM32 để đưa vào SMS
    captureSnapshot('THEFT', { uid, product_name: name });
}

wss.on('connection', (ws, req) => {
    // Nhận dữ liệu gửi tới từ ESP32 hoặc Web Dashboard
    ws.on('message', (message) => {
        try {
            const dataStr = message.toString();
            const data = JSON.parse(dataStr);

            if (data.alert === 'THEFT') {
                handleTheft(data.uid);          // tự phát tán sau khi tra tên sản phẩm
                return;
            }

            if (data.alert) {
                console.log(`🚨 Sự cố: ${data.alert}`);
                captureSnapshot(data.alert);
            } else if (data.type === 'tag_scan') {
                // dashboard tự xử lý (gán thẻ / thanh toán)
            } else if (data.cust) {
                logEvent(data.cust === 'in' ? 'in' : 'out');
            } else if (data.zone1 && data.zone2) {
                ws.isEsp = true;
                lastPacket = data;
                logSensors(data);
            }

            // Phát tán (Broadcast) dữ liệu tới tất cả các Client đang mở giao diện Web
            wss.clients.forEach((client) => {
                if (client.readyState === 1) { // 1 = OPEN
                    client.send(dataStr);
                }
            });

        } catch (err) {
            console.error('❌ Lỗi phân tích JSON:', err.message);
        }
    });
});