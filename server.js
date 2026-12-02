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
    res.writeHead(200, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    return res.end(JSON.stringify(sites));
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
