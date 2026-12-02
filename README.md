# Spring Meter

Live water-usage dashboard for a Particle Boron counting pulses from a DAE AS320U-150P meter (10 gal/pulse).

- `index.html` - dashboard (hosted on Render as a static site). Reads the Boron's `data` variable from the Particle Cloud. Device ID and access token are entered on the page and stored only in that browser.
- `firmware/spring-water-meter.ino` - Boron firmware.
