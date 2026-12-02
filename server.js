// Spring Meter web app for Render.
// Serves the dashboard and a read-only /api/data endpoint that fetches the
// Boron's "data" variable using a token kept in Render's environment settings,
// so the browser never needs (or sees) the Particle token.

const http = require('http');
const fs = require('fs');
const path = require('path');

const PORT = process.env.PORT || 10000;
const DEVICE_ID = process.env.DEVICE_ID || '';
const TOKEN = process.env.PARTICLE_TOKEN || '';
const CACHE_MS = 15000; // reuse a reading for 15 s so many viewers = few API calls

const page = fs.readFileSync(path.join(__dirname, 'index.html'));
let cache = { at: 0, status: 0, body: '' };

async function readDevice() {
  if (!TOKEN || !DEVICE_ID) {
    return { status: 503, body: JSON.stringify({ error: 'Server not set up yet: add PARTICLE_TOKEN and DEVICE_ID in Render > Environment.' }) };
  }
  try {
    const r = await fetch(`https://api.particle.io/v1/devices/${encodeURIComponent(DEVICE_ID)}/data`, {
      headers: { Authorization: 'Bearer ' + TOKEN },
      signal: AbortSignal.timeout(20000),
    });
    if (r.status === 401) return { status: 502, body: JSON.stringify({ error: 'Particle token was rejected (expired?). Update PARTICLE_TOKEN in Render.' }) };
    if (r.status === 404) return { status: 502, body: JSON.stringify({ error: 'Device or "data" variable not found.' }) };
    if (!r.ok) return { status: 504, body: JSON.stringify({ error: 'Boron is offline or not responding' }) };
    const j = await r.json();
    JSON.parse(j.result); // make sure it is valid before passing it on
    return { status: 200, body: j.result };
  } catch (e) {
    return { status: 504, body: JSON.stringify({ error: 'Boron is offline or not responding' }) };
  }
}

http.createServer(async (req, res) => {
  const url = req.url.split('?')[0];
  if (url === '/api/data') {
    if (Date.now() - cache.at > CACHE_MS || cache.status !== 200) {
      const r = await readDevice();
      cache = { at: Date.now(), ...r };
    }
    res.writeHead(cache.status, { 'Content-Type': 'application/json', 'Cache-Control': 'no-store' });
    return res.end(cache.body);
  }
  if (url === '/' || url === '/index.html') {
    res.writeHead(200, { 'Content-Type': 'text/html; charset=utf-8', 'Cache-Control': 'no-cache' });
    return res.end(page);
  }
  if (url === '/healthz') { res.writeHead(200); return res.end('ok'); }
  res.writeHead(404); res.end('Not found');
}).listen(PORT, () => console.log('Spring meter listening on ' + PORT));
