# Spring Meter

Live water-usage dashboard for a Particle Boron counting pulses from a DAE AS320U-150P meter (10 gal/pulse).

- `server.js` - tiny Node web service (Render). Serves the page and `/api/data`, which reads the Boron's `data` variable from the Particle Cloud.
- `index.html` - the dashboard.
- `firmware/spring-water-meter.ino` - Boron firmware: pulse water meter plus optional I2C sensors
  (BME280 temp/humidity/air pressure, NCD 4-20 mA receiver for a line-pressure transmitter, NCD relay for a valve, INA260 on the 5 V supply for power-outage alerts, Si7021 temperature/humidity).
  Sensors that aren't plugged in are skipped, so the same firmware runs on every site.

Per-meter options in `sites.json` (all optional): `psiRange` (transmitter full scale, default 2000),
`maPerCount` (4-20 mA calibration, default 0.000628), `lowPsi` (low-pressure alarm, default 30),
`freezeF` (freeze alarm, default 38), `nightLeakGpm` (overnight leak alarm, default 2).

Water systems and their meters are listed in `sites.json` (one tab per system; add a meter with its name and Particle device ID).

Render environment variable: `PARTICLE_TOKEN` (Particle access token, kept secret on Render).
