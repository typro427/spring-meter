// Spring Meter web app for Render.
// Serves the dashboard and a read-only /api/data endpoint that fetches the
// Boron's "data" variable using a token kept in Render's environment settings,
// so the browser never needs (or sees) the Particle token.

const http = require('http');
const fs = require('fs');
const path = require('path');

const PORT = process.env.PORT || 10000;
const TOKEN = process.env.PARTICLE_TOKEN || '';
const CACHE_MS = 8000; // reuse a reading for 8 s so many viewers = few API calls

const page = fs.readFileSync(path.join(__dirname, 'index.html'));
// Water systems and their meters (Particle device IDs) live in sites.json
const sites = JSON.parse(fs.readFileSync(path.join(__dirname, 'sites.json'), 'utf8'));
const knownIds = new Set(sites.systems.flatMap(s => s.meters.map(m => m.id)));
const caches = new Map();   // device id -> { at, status, body }

// Display names edited on the dashboard are saved in each device's Particle
// "notes" (as a line "Dashboard name: ..."), so they survive Render restarts.
const NAME_RE = /^Dashboard name: (.*)$/m;
const names = new Map();     // device id -> custom name
let namesAt = 0;

async function particle(id, opts = {}) {
  const r = await fetch(`https://api.particle.io/v1/devices/${encodeURIComponent(id)}`, {
    ...opts,
    headers: { Authorization: 'Bearer ' + TOKEN, 'Content-Type': 'application/json' },
    signal: AbortSignal.timeout(15000),
  });
  if (!r.ok) { const e = new Error('http ' + r.status); e.status = r.status; throw e; }
  return r.json();
}

const HIDE_RE = /^Dashboard hidden: yes$/m;
const hidden = new Set();    // device ids switched off in Settings

async function loadNames() {
  if (!TOKEN || Date.now() - namesAt < 60000) return;
  namesAt = Date.now();
  await Promise.all([...knownIds].map(async id => {
    try { const d = await particle(id); const notes = d.notes || ''; const m = notes.match(NAME_RE);
      if (m && m[1].trim()) names.set(id, m[1].trim()); else names.delete(id);
      if (HIDE_RE.test(notes)) hidden.add(id); else hidden.delete(id); } catch (e) {}
  }));
}

// Replace (or remove, when line is empty) one "Dashboard ...:" line in the notes
async function setNoteLine(id, re, line) {
  const d = await particle(id);
  const rest = (d.notes || '').replace(re, '').replace(/\n{2,}/g, '\n').trim();
  const notes = [line, rest].filter(Boolean).join('\n');
  await particle(id, { method: 'PUT', body: JSON.stringify({ notes }) });
}

async function saveName(id, name) {
  await setNoteLine(id, NAME_RE, name ? 'Dashboard name: ' + name : '');
  if (name) names.set(id, name); else names.delete(id);
}

async function saveActive(id, active) {
  await setNoteLine(id, HIDE_RE, active ? '' : 'Dashboard hidden: yes');
  if (active) hidden.delete(id); else hidden.add(id);
}

function sitesWithNames() {
  return { systems: sites.systems.map(s => ({ ...s, meters: s.meters.map(m => ({
    ...m, defaultName: m.name, name: names.get(m.id) || m.name, active: !hidden.has(m.id) })) })) };
}

function readBody(req) {
  return new Promise((ok, bad) => { let b = '';
    req.on('data', c => { b += c; if (b.length > 2000) { bad(new Error('too big')); req.destroy(); } });
    req.on('end', () => ok(b)); req.on('error', bad); });
}

async function readVar(id, name) {
  const r = await fetch(`https://api.particle.io/v1/devices/${encodeURIComponent(id)}/${name}`, {
    headers: { Authorization: 'Bearer ' + TOKEN },
    signal: AbortSignal.timeout(20000),
  });
  if (!r.ok) { const e = new Error('http ' + r.status); e.status = r.status; throw e; }
  return JSON.parse((await r.json()).result);
}

async function readDevice(id) {
  if (!TOKEN) {
    return { status: 503, body: JSON.stringify({ error: 'Server not set up yet: add PARTICLE_TOKEN in Render > Environment.' }) };
  }
  try {
    const [data, hist] = await Promise.all([
      readVar(id, 'data'),
      readVar(id, 'hist').catch(() => null),   // older firmware has no "hist"
    ]);
    if (hist) data.hist = hist;
    return { status: 200, body: JSON.stringify(data) };
  } catch (e) {
    if (e.status === 401) return { status: 502, body: JSON.stringify({ error: 'Particle token was rejected (expired?). Update PARTICLE_TOKEN in Render.' }) };
    if (e.status === 404) return { status: 502, body: JSON.stringify({ error: 'Device or "data" variable not found.' }) };
    return { status: 504, body: JSON.stringify({ error: 'Boron is offline or not responding' }) };
  }
}

http.createServer(async (req, res) => {
  const url = req.url.split('?')[0];
  if (url === '/api/sites') {
    await loadNames();
    res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    return res.end(JSON.stringify(sitesWithNames()));
  }
  if (url === '/api/float' && req.method === 'POST') {
    const send = (st, o) => { res.writeHead(st, { 'Content-Type': 'application/json' }); res.end(JSON.stringify(o)); };
    try {
      const { id, mode } = JSON.parse(await readBody(req));
      if (!knownIds.has(id)) return send(404, { error: 'Unknown meter' });
      if (!['off', 'closed', 'open'].includes(mode)) return send(400, { error: 'Bad setting' });
      const r = await fetch(`https://api.particle.io/v1/devices/${encodeURIComponent(id)}/float`, {
        method: 'POST', headers: { Authorization: 'Bearer ' + TOKEN, 'Content-Type': 'application/json' },
        body: JSON.stringify({ arg: mode }), signal: AbortSignal.timeout(20000) });
      const j = await r.json().catch(() => ({}));
      if (!r.ok) return send(502, { error: r.status === 404 ? 'This board needs the newest firmware first' : 'Board did not answer, try again' });
      caches.delete(id);
      return send(200, { ok: true, mode: j.return_value });
    } catch (e) { return send(502, { error: 'Board did not answer, try again' }); }
  }
  if (url === '/api/active' && req.method === 'POST') {
    const send = (st, o) => { res.writeHead(st, { 'Content-Type': 'application/json' }); res.end(JSON.stringify(o)); };
    try {
      const { id, active } = JSON.parse(await readBody(req));
      if (!knownIds.has(id)) return send(404, { error: 'Unknown meter' });
      await saveActive(id, !!active);
      return send(200, { ok: true, active: !!active });
    } catch (e) { return send(502, { error: 'Could not save, try again' }); }
  }
  if (url === '/api/name' && req.method === 'POST') {
    const send = (st, o) => { res.writeHead(st, { 'Content-Type': 'application/json' }); res.end(JSON.stringify(o)); };
    try {
      const { id, name } = JSON.parse(await readBody(req));
      if (!knownIds.has(id)) return send(404, { error: 'Unknown meter' });
      const clean = String(name || '').replace(/[\r\n\t]/g, ' ').replace(/\s+/g, ' ').trim().slice(0, 40);
      await saveName(id, clean);
      return send(200, { ok: true, name: clean || sites.systems.flatMap(s => s.meters).find(m => m.id === id).name });
    } catch (e) {
      return send(502, { error: e.status === 401 ? 'Particle token was rejected' : 'Could not save the name, try again' });
    }
  }
  if (url === '/api/data') {
    const id = new URL(req.url, 'http://x').searchParams.get('m') || '';
    if (!knownIds.has(id)) {
      res.writeHead(404, { 'Content-Type': 'application/json' });
      return res.end(JSON.stringify({ error: 'Unknown meter' }));
    }
    let c = caches.get(id);
    if (!c || Date.now() - c.at > CACHE_MS || c.status !== 200) {
      const r = await readDevice(id);
      c = { at: Date.now(), ...r };
      caches.set(id, c);
    }
    res.writeHead(c.status, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    return res.end(c.body);
  }
  if (url === '/' || url === '/index.html') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-cache' });
    return res.end(page);
  }
  if (url === '/healthz') { res.writeHead(200); return res.end('ok'); }
  res.writeHead(404); res.end('Not found');
}).listen(PORT, () => console.log('Spring meter listening on ' + PORT));
