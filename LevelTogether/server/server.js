// LevelTogether relay server. No dependencies: `node server.js` is all it needs.
//
// The server is the single source of truth for ordering. Every room is a map of
// key -> string (objects and level settings alike), plus a numbered event log.
// Whatever reaches the server last wins, and everyone sees the same order.
'use strict';
const http = require('http');
const zlib = require('zlib');
const crypto = require('crypto');

const PORT = Number(process.env.PORT || 8765);
const PROTOCOL = 1;
const POLL_MS = Number(process.env.POLL_MS || 20000);       // how long a poll waits for news
const GONE_MS = Number(process.env.GONE_MS || 45000);       // silent this long => shown as offline
const ROOM_IDLE_MS = Number(process.env.ROOM_IDLE_MS || 6 * 3600e3);
const COALESCE_MS = 50;
const MAX = { rooms: 50, members: 10, keys: 250000, value: 60000, body: 8e6, roomBytes: 96e6, logBytes: 16e6, name: 20 };

const rooms = new Map();
const ALPHABET = 'ABCDEFGHJKLMNPQRSTUVWXYZ23456789';
const newCode = () => Array.from({ length: 8 }, () => ALPHABET[crypto.randomInt(ALPHABET.length)]).join('');

class HttpError extends Error {
  constructor(status, message) { super(message); this.status = status; }
}

class Room {
  constructor(code) {
    this.code = code;
    this.items = new Map();
    this.bytes = 0;
    this.log = [];          // [{ s, from, n, ops, size }]
    this.logBytes = 0;
    this.seq = 0;
    this.nextId = 1;
    this.members = new Map(); // token -> member
    this.presence = 1;
    this.waiters = new Set();
    this.timer = null;
    this.touched = Date.now();
  }
  online() { return [...this.members.values()].filter(m => m.online); }

  join(name) {
    if (this.online().length >= MAX.members) throw new HttpError(403, 'This room is full');
    const token = crypto.randomBytes(16).toString('hex');
    // ids are never reused in a room: clients build object keys out of them
    const m = { id: 'u' + this.nextId++, name, x: 0, y: 0, last: 0, seen: Date.now(), online: true, polls: 0 };
    this.members.set(token, m);
    this.presence++;
    this.wake();
    return { token, id: m.id };
  }

  commit(member, n, ops) {
    if (n <= member.last) return; // a retry of a batch that already landed
    let size = 0;
    for (const op of ops) {
      if (!Array.isArray(op) || typeof op[0] !== 'string' || !op[0] || op[0].length > 40) throw new HttpError(400, 'Bad edit');
      if (op[1] !== null && typeof op[1] !== 'string') throw new HttpError(400, 'Bad edit');
      if (op[1] !== null && op[1].length > MAX.value) throw new HttpError(413, 'One object is too large');
      size += op[0].length + (op[1] ? op[1].length : 0);
    }
    if (this.bytes + size > MAX.roomBytes || this.items.size + ops.length > MAX.keys + 5000) throw new HttpError(413, 'This level is too large');
    for (const [k, v] of ops) {
      const old = this.items.get(k);
      if (old !== undefined) this.bytes -= k.length + old.length;
      if (v === null) this.items.delete(k);
      else { this.items.set(k, v); this.bytes += k.length + v.length; }
    }
    member.last = n;
    this.log.push({ s: ++this.seq, from: member.id, n, ops, size });
    this.logBytes += size;
    while (this.logBytes > MAX.logBytes && this.log.length > 1) this.logBytes -= this.log.shift().size;
    this.wake();
  }

  peers(me) {
    return this.online().filter(m => m !== me).map(m => ({ id: m.id, name: m.name, x: m.x, y: m.y }));
  }

  snapshot(member) {
    return { resync: true, seq: this.seq, ack: member.last, items: [...this.items], pv: this.presence, peers: this.peers(member) };
  }

  // Everything after `since`, or null when there is nothing new.
  news(member, since, pv) {
    if (since > this.seq || (since < this.seq && this.log.length && this.log[0].s > since + 1)) return this.snapshot(member);
    if (since === this.seq && pv === this.presence) return null;
    const events = [];
    let bytes = 0;
    for (let i = Math.max(0, this.log.length - (this.seq - since)); i < this.log.length; i++) {
      const e = this.log[i];
      if (events.length && bytes + e.size > 3e6) break;
      // your own edits come back as just a receipt
      events.push(e.from === member.id ? { from: e.from, n: e.n } : { from: e.from, ops: e.ops });
      if (e.from !== member.id) bytes += e.size;
      since = e.s;
    }
    return { seq: since, events, pv: this.presence, peers: this.peers(member) };
  }

  wake() {
    if (this.timer) return;
    this.timer = setTimeout(() => {
      this.timer = null;
      for (const w of [...this.waiters]) w();
    }, COALESCE_MS);
  }
}

function send(req, res, status, body) {
  if (res.writableEnded || res.destroyed) return;
  let data = Buffer.from(JSON.stringify(body));
  const headers = { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' };
  if (data.length > 4096 && /\bgzip\b/.test(req.headers['accept-encoding'] || '')) {
    data = zlib.gzipSync(data, { level: 3 });
    headers['Content-Encoding'] = 'gzip';
  }
  headers['Content-Length'] = data.length;
  res.writeHead(status, headers);
  res.end(data);
}

function readBody(req) {
  return new Promise((resolve, reject) => {
    const chunks = [];
    let size = 0;
    req.on('data', c => {
      size += c.length;
      if (size > MAX.body) { reject(new HttpError(413, 'Too much data at once')); req.pause(); return; }
      chunks.push(c);
    });
    req.on('end', () => {
      try {
        const v = JSON.parse(Buffer.concat(chunks).toString() || '{}');
        if (!v || typeof v !== 'object') throw 0;
        resolve(v);
      } catch { reject(new HttpError(400, 'Bad request')); }
    });
    req.on('error', reject);
  });
}

function cleanName(v) {
  return String(v || '').replace(/[^\x20-\x7e]/g, '').trim().slice(0, MAX.name) || 'Player';
}
function checkVersion(v) {
  if (v !== PROTOCOL) throw new HttpError(426, 'The mod and server versions do not match');
}
function auth(req) {
  const room = rooms.get(String(req.headers['x-room'] || '').toUpperCase());
  if (!room) throw new HttpError(404, 'Room not found');
  const member = room.members.get(req.headers['x-token']);
  if (!member) throw new HttpError(401, 'You are not in this room');
  room.touched = member.seen = Date.now();
  if (!member.online) { member.online = true; room.presence++; room.wake(); }
  return { room, member };
}

// Slow down anyone guessing room codes.
const misses = new Map();
setInterval(() => misses.clear(), 60000).unref();

async function handle(req, res) {
  const url = new URL(req.url, 'http://x');
  const route = req.method + ' ' + url.pathname;

  if (route === 'GET /' || route === 'GET /health') return send(req, res, 200, { ok: true, service: 'LevelTogether', protocol: PROTOCOL });

  if (route === 'POST /create') {
    const b = await readBody(req);
    checkVersion(b.v);
    if (rooms.size >= MAX.rooms) throw new HttpError(503, 'The server is full');
    let code; do code = newCode(); while (rooms.has(code));
    const room = new Room(code);
    rooms.set(code, room);
    return send(req, res, 200, { code, ...room.join(cleanName(b.name)), seq: 0, pv: 0 });
  }

  if (route === 'POST /join') {
    const b = await readBody(req);
    checkVersion(b.v);
    const ip = req.socket.remoteAddress;
    if ((misses.get(ip) || 0) > 200) throw new HttpError(429, 'Too many tries, wait a minute');
    const room = rooms.get(String(b.code || '').trim().toUpperCase());
    if (!room) { misses.set(ip, (misses.get(ip) || 0) + 1); throw new HttpError(404, 'Room not found'); }
    room.touched = Date.now();
    const me = room.join(cleanName(b.name));
    return send(req, res, 200, { code: room.code, ...me, ...room.snapshot(room.members.get(me.token)) });
  }

  if (route === 'POST /push') {
    const { room, member } = auth(req);
    const b = await readBody(req);
    if (Array.isArray(b.ops) && b.ops.length) {
      if (!Number.isSafeInteger(b.n)) throw new HttpError(400, 'Bad request');
      room.commit(member, b.n, b.ops);
    }
    if (Array.isArray(b.cur) && Number.isFinite(b.cur[0]) && Number.isFinite(b.cur[1]) && (b.cur[0] !== member.x || b.cur[1] !== member.y)) {
      [member.x, member.y] = b.cur;
      room.presence++;
      room.wake();
    }
    return send(req, res, 200, { ok: true });
  }

  if (route === 'POST /leave') {
    const { room, member } = auth(req);
    member.online = false;
    room.presence++;
    room.wake();
    return send(req, res, 200, { ok: true });
  }

  if (route === 'GET /poll') {
    const { room, member } = auth(req);
    const since = Number(url.searchParams.get('since')) || 0;
    const pv = Number(url.searchParams.get('pv')) || 0;
    const first = room.news(member, since, pv);
    if (first) return send(req, res, 200, first);
    let timer;
    const finish = body => {
      clearTimeout(timer);
      room.waiters.delete(check);
      member.polls--;
      member.seen = Date.now();
      if (body) send(req, res, 200, body);
    };
    const check = () => { const n = room.news(member, since, pv); if (n) finish(n); };
    member.polls++;
    room.waiters.add(check);
    timer = setTimeout(() => finish({ seq: since, events: [], pv, peers: room.peers(member) }), POLL_MS);
    res.on('close', () => { if (room.waiters.has(check)) finish(null); });
    return;
  }

  throw new HttpError(404, 'Not found');
}

const server = http.createServer((req, res) => {
  handle(req, res).catch(e => {
    if (!e.status) console.error(e);
    send(req, res, e.status || 500, { error: e.status ? e.message : 'Server error' });
  });
});
server.keepAliveTimeout = 65000;

setInterval(() => {
  const now = Date.now();
  for (const [code, room] of rooms) {
    for (const m of room.members.values()) {
      if (m.online && !m.polls && now - m.seen > GONE_MS) { m.online = false; room.presence++; room.wake(); }
    }
    if (!room.online().length && now - room.touched > ROOM_IDLE_MS) rooms.delete(code);
  }
}, 5000).unref();

server.listen(PORT, () => {
  const nets = Object.values(require('os').networkInterfaces()).flat().filter(n => n.family === 'IPv4' && !n.internal);
  console.log('LevelTogether server is running.');
  console.log(`  On this computer:   http://localhost:${server.address().port}`);
  for (const n of nets) console.log(`  On the same Wi-Fi:  http://${n.address}:${server.address().port}`);
  console.log('Friends in another house need a public address. See README.md.');
});
