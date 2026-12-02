# Spring Meter

Live water-usage dashboard for a Particle Boron counting pulses from a DAE AS320U-150P meter (10 gal/pulse).

- `server.js` - tiny Node web service (Render). Serves the page and `/api/data`, which reads the Boron's `data` variable from the Particle Cloud.
- `index.html` - the dashboard.
- `firmware/spring-water-meter.ino` - Boron firmware.

Water systems and their meters are listed in `sites.json` (one tab per system; add a meter with its name and Particle device ID).

Render environment variable: `PARTICLE_TOKEN` (Particle access token, kept secret on Render).
