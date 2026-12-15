# Meter calibration checks

| Meter | When (local) | Meter face | Dashboard pulses (tot) | gal/pulse setting |
|---|---|---|---|---|
| Skyline (pp_003, e00fce6808020114755fb10f) | 2026-12-12 16:10 | 34471665 | 2791 | 10 |
| Skyline | 2026-12-14 10:29 | 3450731 (rolling last digit not read -> ~34507310) | 6991 | 10 |

Result: meter moved ~35,645 gal in 42.3 h (~14.0 gal/min nonstop); dashboard counted 4,200 pulses = 42,000 gal (~18% high, likely reed-switch bounce).

Correction: full Monday reading 2026-12-14 ~10:30 = 34506756 -> meter moved 35,091 gal in 42.3 h (13.8 gal/min). Dashboard 42,000 gal = 19.7% high.

| Skyline | 2026-12-15 10:50 | 34527443 | 7108 | 10 |
Meter moved 20,687 gal in 24.3 h (14.2 gal/min). v9 firmware (1 s re-arm) counted only ~5 pulses/h on Skyline and 0 on Deerhill: these meters rest CLOSED and open briefly per pulse, which v9 rejected. v10 samples every 5 ms and counts each steady (50 ms) open->closed change.
