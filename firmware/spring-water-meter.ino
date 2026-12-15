/*
 * Spring Water Meter - Particle Boron (cellular), always powered
 * Meter: DAE AS320U-150P (10 gallons per pulse, reed switch)
 *
 * WIRING:  meter wire 1 -> D2,  meter wire 2 -> GND   (either way round)
 *
 * The board keeps its own history (survives reboots/power loss):
 *   - last 7 days, hour by hour     (slot 0 = the current hour so far)
 *   - last 30 days, day by day      (slot 0 = today so far)
 *   - last 8 weeks, week by week    (slot 0 = this week so far, weeks start Monday)
 *
 * Cloud variables read by the dashboard:
 *   data - totals, flow, last 24 hours, 30 days, 8 weeks
 *   hist - all 168 hourly totals (7 days)
 *
 * Optional I2C sensors (each is detected at startup; anything not plugged in is skipped):
 *   Adafruit BME280         (0x77 or 0x76)  temperature, humidity, air pressure
 *   NCD 1-ch 4-20 mA ADS1115 (0x48)          line pressure transmitter (raw counts sent;
 *                                             the dashboard converts to psi)
 *   NCD 1-ch signal relay    (0x20, MCP23008) valve control
 *   Adafruit INA260          (0x41 or 0x40)  5 V supply voltage/current -> power-outage alert
 *                                             (bridge its A0 jumper -> 0x41 when an Si7021 is fitted)
 *   Adafruit Si7021          (0x40)          temperature + humidity. Used for the well-house
 *                                             reading when there is no BME280; with a BME280
 *                                             fitted it is reported as the inside-the-box reading
 *
 * Bleach-bucket float switch (optional): float wire 1 -> D3, wire 2 -> GND.
 *   Turn it on with the "float" function: "closed" = switch closes when the bucket
 *   is low, "open" = switch opens when low, "off" = no float. Saved on the board.
 *
 * Cloud events:
 *   power_out / power_ok - 5 V supply lost / restored (needs the INA260)
 *   spring_daily     - each midnight, yesterday's gallons
 *   spring_no_flow   - no water for NO_FLOW_HOURS
 *   spring_flow_ok   - water flowing again after a no-flow alert
 *   bleach_low / bleach_ok - float says the bleach bucket is low / refilled
 *
 * Cloud functions:
 *   setGPP  "10"   - gallons per pulse
 *   reset   "all"  - wipe all history and totals
 *   float   "closed" / "open" / "off" / "status" - bleach float setup (returns 0 off, 1 closed=low, 2 open=low)
 *   valve   "on" / "off" / "status" - switch the relay (returns 1 = on, 0 = off, -1 = no relay)
 */

#include "Particle.h"
#include <math.h>
#ifndef NAN
#define NAN (0.0 / 0.0)        // older Device OS versions do not define NAN
#endif

// Product firmware version for the McCloud Mountain Water product (raise by 1 for each new upload)
PRODUCT_VERSION(10);

SYSTEM_THREAD(ENABLED);
SerialLogHandler logHandler;

// ---------- Settings ----------
const int    METER_PIN          = D2;
const double GALLONS_PER_PULSE  = 10.0;   // DAE AS320U-150P
const int    TIMEZONE_STD       = -5;     // US Eastern (DST handled automatically)
const int    NO_FLOW_HOURS      = 6;      // alert if no water this long
const unsigned long DEBOUNCE_MS = 50;
// The meter input is sampled every 5 ms. A level only counts as real once it has
// held steady for STABLE_MS, so reed-switch flicker and wire noise are ignored.
// One pulse is counted per steady open -> closed change, whichever way the meter
// rests (some rest open and close briefly, others rest closed and open briefly).
const unsigned long SAMPLE_MS = 5;
const uint8_t STABLE_SAMPLES = 10;          // 10 x 5 ms = 50 ms steady
const unsigned long SAVE_INTERVAL_MS = 10 * 60 * 1000UL;

const int N_HOURS = 168;   // 7 days of hours
const int N_DAYS  = 30;
const int N_WEEKS = 8;

// ---------- Saved data ----------
struct SavedData {
    uint32_t magic;
    double   galPerPulse;
    uint32_t totalPulses;
    int32_t  hourId, dayId, weekId;      // which hour/day/week slot 0 belongs to
    uint32_t hours[N_HOURS];
    uint32_t days[N_DAYS];
    uint32_t weeks[N_WEEKS];
};
const uint32_t MAGIC = 0x53505233;   // "SPR3"
SavedData d;

// Layout used by the previous firmware, so its history can be carried over
struct SavedDataV2 {
    uint32_t magic;
    double   galPerPulse;
    uint32_t totalPulses;
    int32_t  hourId, dayId, weekId;
    uint32_t hours[24];
    uint32_t days[14];
    uint32_t weeks[8];
};
const uint32_t MAGIC_V2 = 0x53505232;   // "SPR2"

// ---------- Live ----------
volatile uint32_t pendingPulses = 0;     // counted by interrupt, moved into buckets in loop()
volatile unsigned long lastPulseMs = 0;
volatile unsigned long pulseIntervalMs = 0;

bool dirty = false;
unsigned long lastSaveMs = 0;
time_t lastFlowTime = 0;
time_t lastPulseUnix = 0;     // clock time of the most recent pulse (0 = none since boot)
bool noFlowAlerted = false;

// ---------- Interrupt ----------
uint8_t lowRun = 0, highRun = 0;
int stableLevel = -1;                      // -1 until the first steady reading
void sampleMeter() {                       // runs on its own timer, every SAMPLE_MS
    bool low = pinReadFast(METER_PIN) == LOW;
    if (low) { highRun = 0; if (lowRun < 255) lowRun++; }
    else     { lowRun = 0;  if (highRun < 255) highRun++; }
    if (low && lowRun == STABLE_SAMPLES && stableLevel != 0) {
        bool count = stableLevel == 1;     // steady open -> steady closed
        stableLevel = 0;
        if (count) {
            unsigned long now = millis();
            if (lastPulseMs != 0) pulseIntervalMs = now - lastPulseMs;
            lastPulseMs = now;
            pendingPulses++;
        }
    } else if (!low && highRun == STABLE_SAMPLES) {
        stableLevel = 1;
    }
}
Timer meterTimer(SAMPLE_MS, sampleMeter);

// ---------- Time helpers ----------
bool isUsDst() {
    int m = Time.month(), day = Time.day(), wd = Time.weekday();  // 1 = Sunday
    if (m < 3 || m > 11) return false;
    if (m > 3 && m < 11) return true;
    int lastSunday = day - (wd - 1);
    if (m == 3) return lastSunday >= 8;
    return lastSunday <= 0;
}

void updateTimezone() {
    if (!Time.isValid()) return;
    if (isUsDst()) Time.beginDST(); else Time.endDST();
}

int32_t curHourId() { return (int32_t)(Time.local() / 3600); }
int32_t curDayId()  { return (int32_t)(Time.local() / 86400); }
int32_t curWeekId() { return (curDayId() + 3) / 7; }   // weeks start Monday

// Move a history array forward by n slots (newest at index 0)
void shift(uint32_t *arr, int len, int32_t n) {
    if (n <= 0) return;
    if (n >= len) { memset(arr, 0, len * sizeof(uint32_t)); return; }
    memmove(arr + n, arr, (len - n) * sizeof(uint32_t));
    memset(arr, 0, n * sizeof(uint32_t));
}

double gal(uint32_t pulses) { return pulses * d.galPerPulse; }

// ---------- Save / load ----------
void saveData() {
    EEPROM.put(0, d);
    dirty = false;
    lastSaveMs = millis();
}

void clearHistory() {
    double gpp = (d.magic == MAGIC) ? d.galPerPulse : GALLONS_PER_PULSE;
    memset(&d, 0, sizeof(d));
    d.magic = MAGIC;
    d.galPerPulse = gpp;
}

void loadData() {
    EEPROM.get(0, d);
    if (d.magic == MAGIC) return;

    SavedDataV2 old;
    EEPROM.get(0, old);
    memset(&d, 0, sizeof(d));
    d.magic = MAGIC;
    if (old.magic == MAGIC_V2) {              // carry over the old history
        d.galPerPulse = old.galPerPulse;
        d.totalPulses = old.totalPulses;
        d.hourId = old.hourId; d.dayId = old.dayId; d.weekId = old.weekId;
        memcpy(d.hours, old.hours, sizeof(old.hours));
        memcpy(d.days,  old.days,  sizeof(old.days));
        memcpy(d.weeks, old.weeks, sizeof(old.weeks));
    } else {
        d.galPerPulse = GALLONS_PER_PULSE;
    }
    saveData();
}

// ---------- Roll hours / days / weeks forward ----------
void rollBuckets() {
    if (!Time.isValid()) return;
    int32_t h = curHourId(), dy = curDayId(), w = curWeekId();

    if (d.hourId == 0) {                 // first run: start the clock
        d.hourId = h; d.dayId = dy; d.weekId = w;
        dirty = true;
        return;
    }

    if (dy > d.dayId) {
        // Publish yesterday's total before it moves down the list
        String date = Time.format(Time.now() - 3600, "%Y-%m-%d");
        Particle.publish("spring_daily",
            String::format("{\"date\":\"%s\",\"gallons\":%.0f}", date.c_str(), gal(d.days[0])));
    }

    if (h > d.hourId)  { shift(d.hours, N_HOURS, h - d.hourId);  d.hourId = h;  dirty = true; saveData(); }
    if (dy > d.dayId)  { shift(d.days,  N_DAYS,  dy - d.dayId);  d.dayId = dy;  dirty = true; }
    if (w > d.weekId)  { shift(d.weeks, N_WEEKS, w - d.weekId);  d.weekId = w;  dirty = true; }
}

// ---------- Flow rate ----------
double flowGPM() {
    unsigned long last = lastPulseMs, interval = pulseIntervalMs;
    if (last == 0 || interval == 0) return 0;
    unsigned long since = millis() - last;
    if (since > 30 * 60 * 1000UL) return 0;           // nothing for 30 min
    unsigned long gap = (since > interval) ? since : interval;
    return d.galPerPulse * 60000.0 / gap;
}

// ---------- Cloud variable: everything the dashboard needs ----------
String joinArr(const uint32_t *arr, int len) {
    String s = "[";
    for (int i = 0; i < len; i++) {
        if (i) s += ",";
        s += String((unsigned long)arr[i]);
    }
    return s + "]";
}

// ---------- I2C sensors ----------
bool i2cPresent(uint8_t a) { Wire.beginTransmission(a); return Wire.endTransmission() == 0; }

bool i2cWrite8(uint8_t a, uint8_t reg, uint8_t v) {
    Wire.beginTransmission(a); Wire.write(reg); Wire.write(v); return Wire.endTransmission() == 0;
}

bool i2cRead(uint8_t a, uint8_t reg, uint8_t *buf, uint8_t n) {
    Wire.beginTransmission(a); Wire.write(reg);
    if (Wire.endTransmission(false) != 0) return false;
    if (Wire.requestFrom(a, n) != n) return false;
    for (uint8_t i = 0; i < n; i++) buf[i] = Wire.read();
    return true;
}

// --- BME280 (small built-in driver, no library needed) ---
uint8_t bmeAddr = 0;
struct { uint16_t T1; int16_t T2, T3; uint16_t P1; int16_t P2, P3, P4, P5, P6, P7, P8, P9;
         uint8_t H1; int16_t H2; uint8_t H3; int16_t H4, H5; int8_t H6; } bc;
double envTempF = NAN, envHum = NAN, envHpa = NAN;

bool bmeBegin() {
    const uint8_t addrs[2] = { 0x77, 0x76 };
    for (uint8_t a : addrs) {
        uint8_t id;
        if (i2cPresent(a) && i2cRead(a, 0xD0, &id, 1) && id == 0x60) { bmeAddr = a; break; }
    }
    if (!bmeAddr) return false;
    uint8_t c[26], e[7];
    if (!i2cRead(bmeAddr, 0x88, c, 26) || !i2cRead(bmeAddr, 0xE1, e, 7)) { bmeAddr = 0; return false; }
    auto u16 = [&](int i) { return (uint16_t)(c[i] | (c[i + 1] << 8)); };
    auto s16 = [&](int i) { return (int16_t)(c[i] | (c[i + 1] << 8)); };
    bc.T1 = u16(0); bc.T2 = s16(2); bc.T3 = s16(4);
    bc.P1 = u16(6); bc.P2 = s16(8); bc.P3 = s16(10); bc.P4 = s16(12); bc.P5 = s16(14);
    bc.P6 = s16(16); bc.P7 = s16(18); bc.P8 = s16(20); bc.P9 = s16(22);
    bc.H1 = c[25];
    bc.H2 = (int16_t)(e[0] | (e[1] << 8)); bc.H3 = e[2];
    bc.H4 = (int16_t)(((int8_t)e[3] << 4) | (e[4] & 0x0F));
    bc.H5 = (int16_t)(((int8_t)e[5] << 4) | (e[4] >> 4));
    bc.H6 = (int8_t)e[6];
    i2cWrite8(bmeAddr, 0xF2, 0x01);   // humidity x1 (must be set before ctrl_meas)
    i2cWrite8(bmeAddr, 0xF5, 0xA0);   // 1 s standby
    i2cWrite8(bmeAddr, 0xF4, 0x27);   // temp x1, pressure x1, normal mode
    return true;
}

void bmeRead() {
    uint8_t b[8];
    if (!bmeAddr || !i2cRead(bmeAddr, 0xF7, b, 8)) { envTempF = envHum = envHpa = NAN; return; }
    int32_t aP = ((int32_t)b[0] << 12) | ((int32_t)b[1] << 4) | (b[2] >> 4);
    int32_t aT = ((int32_t)b[3] << 12) | ((int32_t)b[4] << 4) | (b[5] >> 4);
    int32_t aH = ((int32_t)b[6] << 8) | b[7];
    double v1 = (aT / 16384.0 - bc.T1 / 1024.0) * bc.T2;
    double v2 = (aT / 131072.0 - bc.T1 / 8192.0); v2 = v2 * v2 * bc.T3;
    double tFine = v1 + v2;
    double tC = tFine / 5120.0;
    // pressure (Pa)
    double p1 = tFine / 2.0 - 64000.0;
    double p2 = p1 * p1 * bc.P6 / 32768.0;
    p2 = p2 + p1 * bc.P5 * 2.0;
    p2 = p2 / 4.0 + bc.P4 * 65536.0;
    p1 = (bc.P3 * p1 * p1 / 524288.0 + bc.P2 * p1) / 524288.0;
    p1 = (1.0 + p1 / 32768.0) * bc.P1;
    double pa = NAN;
    if (p1 != 0) {
        pa = 1048576.0 - aP;
        pa = (pa - p2 / 4096.0) * 6250.0 / p1;
        double q1 = bc.P9 * pa * pa / 2147483648.0, q2 = pa * bc.P8 / 32768.0;
        pa = pa + (q1 + q2 + bc.P7) / 16.0;
    }
    // humidity (%)
    double h = tFine - 76800.0;
    h = (aH - (bc.H4 * 64.0 + bc.H5 / 16384.0 * h)) *
        (bc.H2 / 65536.0 * (1.0 + bc.H6 / 67108864.0 * h * (1.0 + bc.H3 / 67108864.0 * h)));
    h = h * (1.0 - bc.H1 * h / 524288.0);
    if (h > 100) h = 100;
    if (h < 0) h = 0;
    envTempF = tC * 9.0 / 5.0 + 32.0;
    envHum = h;
    envHpa = pa / 100.0;
}

// --- NCD 4-20 mA receiver (ADS1115, channel 0) ---
const uint8_t ADS_ADDR = 0x48;
bool adsFound = false;
int32_t loopRaw = -1;     // raw ADC counts, -1 = no reading

void adsRead() {
    if (!adsFound) { loopRaw = -1; return; }
    // single-shot, AIN0 vs GND, +/-6.144 V range, 128 samples/s, comparator off
    Wire.beginTransmission(ADS_ADDR); Wire.write(0x01); Wire.write(0xC1); Wire.write(0x83);
    if (Wire.endTransmission() != 0) { loopRaw = -1; return; }
    delay(10);
    uint8_t b[2];
    if (!i2cRead(ADS_ADDR, 0x00, b, 2)) { loopRaw = -1; return; }
    loopRaw = (int16_t)((b[0] << 8) | b[1]);
}

// --- NCD signal relay (MCP23008, GP0) ---
const uint8_t RELAY_ADDR = 0x20;
bool relayFound = false, relayOn = false;

void relaySet(bool on) {
    if (!relayFound) return;
    if (i2cWrite8(RELAY_ADDR, 0x09, on ? 0x01 : 0x00)) relayOn = on;
}

int valveFn(String arg) {
    if (!relayFound) return -1;
    if (arg == "on") relaySet(true);
    else if (arg == "off") relaySet(false);
    return relayOn ? 1 : 0;
}

// --- Adafruit INA260 on the 5 V supply line (power-outage detection) ---
uint8_t INA_ADDR = 0;          // found at startup: 0x41 (A0 bridged) or 0x40
bool inaFound = false;

// Identify an INA260 by its manufacturer ID register (0xFE = 0x5449, "TI")
bool isIna260(uint8_t a) {
    uint8_t b[2];
    return i2cPresent(a) && i2cRead(a, 0xFE, b, 2) && b[0] == 0x54 && b[1] == 0x49;
}

// --- Adafruit Si7021 (fixed address 0x40) ---
const uint8_t SI_ADDR = 0x40;
bool siFound = false;
double siTempF = NAN, siHum = NAN;

int siUserReg = -1;
bool isSi7021() {
    // Anything answering at 0x40 that isn't an INA260 is treated as an Si7021-family
    // sensor (Si7021 / HTU21D / SHT21 all use the same commands).
    uint8_t r;
    if (!i2cPresent(SI_ADDR)) return false;
    siUserReg = i2cRead(SI_ADDR, 0xE7, &r, 1) ? r : -1;
    return true;
}

// Some boards have the Si7021's SDA wire on the pin labeled MO (D12) instead of
// SDA (D0). If the sensor isn't on the normal I2C bus, we talk to it in software
// on MO (data) + SCL (D1). Lines are open-drain: pull low, or let go and the
// sensor board's own pull-up resistors raise them.
const int SW_SDA = D12, SW_SCL = D1;
bool siSoft = false;
void swLow(int p)  { pinMode(p, OUTPUT); digitalWrite(p, LOW); }
void swRel(int p)  { pinMode(p, INPUT); }
void swDly()       { delayMicroseconds(5); }
void swStart() { swRel(SW_SDA); swRel(SW_SCL); swDly(); swLow(SW_SDA); swDly(); swLow(SW_SCL); swDly(); }
void swStop()  { swLow(SW_SDA); swDly(); swRel(SW_SCL); swDly(); swRel(SW_SDA); swDly(); }
bool swWriteByte(uint8_t b) {
    for (int i = 7; i >= 0; i--) {
        if (b & (1 << i)) swRel(SW_SDA); else swLow(SW_SDA);
        swDly(); swRel(SW_SCL); swDly(); swLow(SW_SCL);
    }
    swRel(SW_SDA); swDly(); swRel(SW_SCL); swDly();
    bool ack = digitalRead(SW_SDA) == LOW;
    swLow(SW_SCL); swDly();
    return ack;
}
uint8_t swReadByte(bool ack) {
    uint8_t b = 0; swRel(SW_SDA);
    for (int i = 0; i < 8; i++) {
        swDly(); swRel(SW_SCL); swDly();
        b = (b << 1) | (digitalRead(SW_SDA) ? 1 : 0);
        swLow(SW_SCL);
    }
    if (ack) swLow(SW_SDA); else swRel(SW_SDA);
    swDly(); swRel(SW_SCL); swDly(); swLow(SW_SCL); swRel(SW_SDA);
    return b;
}
bool swCmd(uint8_t cmd) {
    swStart(); bool ok = swWriteByte(SI_ADDR << 1) && swWriteByte(cmd);
    if (!ok) swStop();
    return ok;
}
bool swRead(uint8_t *buf, uint8_t n) {
    swStart();
    if (!swWriteByte((SI_ADDR << 1) | 1)) { swStop(); return false; }
    for (uint8_t i = 0; i < n; i++) buf[i] = swReadByte(i < n - 1);
    swStop(); return true;
}
bool siSoftDetect() {
    uint8_t r;
    if (!swCmd(0xE7)) return false;               // read user register 1
    swStop();
    return swRead(&r, 1) && (r & 0x7E) == 0x3A;
}

void siStore(uint16_t rhCode, uint16_t tCode) {
    double rh = 125.0 * rhCode / 65536.0 - 6.0;
    if (rh > 100) rh = 100;
    if (rh < 0) rh = 0;
    double tc = 175.72 * tCode / 65536.0 - 46.85;
    siHum = rh;
    siTempF = tc * 9.0 / 5.0 + 32.0;
}

void siRead() {
    if (!siFound) { siTempF = siHum = NAN; return; }
    if (siSoft) {
        uint8_t b[2];
        if (!swCmd(0xF5)) { siTempF = siHum = NAN; return; }
        swStop(); delay(30);
        if (!swRead(b, 2)) { siTempF = siHum = NAN; return; }
        uint16_t rhCode = (b[0] << 8) | b[1];
        if (!swCmd(0xE0)) { siTempF = siHum = NAN; return; }
        swStop();
        if (!swRead(b, 2)) { siTempF = siHum = NAN; return; }
        siStore(rhCode, (b[0] << 8) | b[1]);
        return;
    }
    Wire.beginTransmission(SI_ADDR); Wire.write(0xF5);            // measure humidity, no hold
    if (Wire.endTransmission() != 0) { siTempF = siHum = NAN; return; }
    delay(40);
    if (Wire.requestFrom(SI_ADDR, (uint8_t)2) != 2) { siTempF = siHum = NAN; return; }
    uint16_t rhCode = (Wire.read() << 8) | Wire.read();
    Wire.beginTransmission(SI_ADDR); Wire.write(0xF3);            // measure temperature, no hold
    if (Wire.endTransmission() != 0) { siTempF = siHum = NAN; return; }
    delay(90);
    if (Wire.requestFrom(SI_ADDR, (uint8_t)2) != 2) { siTempF = siHum = NAN; return; }
    uint16_t tCode = (Wire.read() << 8) | Wire.read();
    siStore(rhCode & 0xFFFC, tCode & 0xFFFC);
}
double supplyV = NAN, supplyA = NAN;
bool powerOutAlerted = false;

void inaRead() {
    uint8_t b[2];
    if (!inaFound) { supplyV = supplyA = NAN; return; }
    if (i2cRead(INA_ADDR, 0x02, b, 2)) supplyV = ((uint16_t)((b[0] << 8) | b[1])) * 0.00125;   // 1.25 mV per bit
    else supplyV = NAN;
    if (i2cRead(INA_ADDR, 0x01, b, 2)) supplyA = ((int16_t)((b[0] << 8) | b[1])) * 0.00125;    // 1.25 mA per bit
    else supplyA = NAN;
    // Publish once when the supply drops out, once when it returns
    if (supplyV == supplyV) {
        bool out = supplyV < 4.0;
        if (out && !powerOutAlerted) { Particle.publish("power_out", String::format("{\"v\":%.2f}", supplyV)); powerOutAlerted = true; }
        if (!out && powerOutAlerted) { Particle.publish("power_ok", String::format("{\"v\":%.2f}", supplyV)); powerOutAlerted = false; }
    }
}

unsigned long lastSensorMs = 0;

String i2cDiag = "";   // what the board sees on its I2C wires (for troubleshooting)

void scanDiag() {
    // Line levels with nothing driving them: a powered sensor board's pull-ups read 1
    Wire.end();
    pinMode(D0, INPUT); pinMode(D1, INPUT); pinMode(D12, INPUT); delay(2);
    String lv = String(digitalRead(D0)) + String(digitalRead(D1)) + String(digitalRead(D12));
    Wire.begin();
    String found = "";
    for (uint8_t a = 0x08; a < 0x78; a++) if (i2cPresent(a)) { if (found.length()) found += " "; found += String::format("%02X", a); }
    i2cDiag = "SDA,SCL,MO=" + lv + " bus:" + (found.length() ? found : String("none"));
    uint8_t r; if (i2cPresent(0x40) && i2cRead(0x40, 0xE7, &r, 1)) i2cDiag += String::format(" ur:%02X", r);
}

void sensorsBegin() {
    scanDiag();
    Wire.begin();
    bmeBegin();
    adsFound = i2cPresent(ADS_ADDR);
    relayFound = i2cPresent(RELAY_ADDR);
    if (isIna260(0x41)) INA_ADDR = 0x41;
    else if (isIna260(0x40)) INA_ADDR = 0x40;
    inaFound = INA_ADDR != 0;
    siFound = (INA_ADDR != 0x40) && isSi7021();     // both at 0x40 can't work: INA260 must be moved
    // Nothing else on the normal bus and no Si7021 there: look for it on MO + SCL
    if (!siFound && !bmeAddr && !adsFound && !relayFound && !inaFound) {
        Wire.end();
        siSoft = siFound = siSoftDetect();
        if (!siFound) { swRel(SW_SDA); Wire.begin(); }
    }
    if (relayFound) { i2cWrite8(RELAY_ADDR, 0x00, 0x00); relaySet(false); }   // all outputs, valve off at startup
}

void sensorsLoop() {
    if (millis() - lastSensorMs < 5000) return;
    lastSensorMs = millis();
    bmeRead();
    adsRead();
    inaRead();
    siRead();
    // Sensor plugged in after start-up? look again once a minute
    static unsigned long lastScan = 0;
    if (!siFound && !bmeAddr && !adsFound && !relayFound && !inaFound && millis() - lastScan > 60000) { lastScan = millis(); sensorsBegin(); }
}

// ---------- Bleach-bucket float switch ----------
const int FLOAT_PIN = D3;
const int FLOAT_EE = 3000;               // EEPROM spot for the float setting (clear of the history)
const uint8_t FLOAT_MAGIC = 0xB1;
const unsigned long FLOAT_SETTLE_MS = 30000;   // level must hold 30 s (ignores sloshing)
uint8_t floatMode = 0;                   // 0 = no float, 1 = closed means low, 2 = open means low
int floatLow = -1;                       // -1 unknown, 0 ok, 1 low
int floatRaw = -1;
unsigned long floatChangedMs = 0;

void floatBegin() {
    uint8_t m[2]; EEPROM.get(FLOAT_EE, m);
    floatMode = (m[0] == FLOAT_MAGIC && m[1] <= 2) ? m[1] : 0;
    pinMode(FLOAT_PIN, INPUT_PULLUP);
    floatLow = -1; floatRaw = -1;
}

void floatLoop() {
    if (!floatMode) { floatLow = -1; return; }
    bool closed = digitalRead(FLOAT_PIN) == LOW;
    int low = (floatMode == 1) ? closed : !closed;
    if (low != floatRaw) { floatRaw = low; floatChangedMs = millis(); }
    if (floatLow == -1) { floatLow = low; return; }            // first reading at start-up
    if (low != floatLow && millis() - floatChangedMs >= FLOAT_SETTLE_MS) {
        floatLow = low;
        Particle.publish(low ? "bleach_low" : "bleach_ok", "");
    }
}

int floatFn(String arg) {
    arg.toLowerCase(); arg.trim();
    int m = -1;
    if (arg == "off" || arg == "none") m = 0;
    else if (arg == "closed" || arg == "closed=low") m = 1;
    else if (arg == "open" || arg == "open=low") m = 2;
    if (m >= 0) { uint8_t v[2] = { FLOAT_MAGIC, (uint8_t)m }; EEPROM.put(FLOAT_EE, v); floatMode = m; floatLow = -1; floatRaw = -1; }
    return floatMode;
}

String num(double v, int decimals) {
    if (v != v) return "null";      // NaN = sensor missing
    return String(v, decimals);
}

String dataJson() {
    String s = "{";
    s += String::format("\"gpp\":%g,\"now\":%ld,\"off\":%ld,\"gpm\":%.1f,\"tot\":%lu,\"ok\":%d,\"lp\":%ld,",
        d.galPerPulse, (long)Time.now(), (long)(Time.local() - Time.now()),
        flowGPM(), (unsigned long)d.totalPulses, Time.isValid() ? 1 : 0, (long)lastPulseUnix);
    s += "\"h\":" + joinArr(d.hours, 24) + ",";
    s += "\"d\":" + joinArr(d.days, N_DAYS) + ",";
    s += "\"w\":" + joinArr(d.weeks, N_WEEKS) + ",";
    bool useSi = !bmeAddr && siFound;
    s += "\"tf\":" + num(useSi ? siTempF : envTempF, 1) + ",\"rh\":" + num(useSi ? siHum : envHum, 0) + ",\"hpa\":" + num(envHpa, 1) + ",";
    if (bmeAddr && siFound) s += "\"btf\":" + num(siTempF, 1) + ",\"brh\":" + num(siHum, 0) + ",";
    s += "\"pr\":" + (loopRaw < 0 ? String("null") : String((long)loopRaw)) + ",";
    s += "\"rly\":" + String(relayFound ? (relayOn ? "1" : "0") : "null") + ",";
    s += "\"sv\":" + num(supplyV, 2) + ",\"sa\":" + num(supplyA, 2) + ",";
    float bat = System.batteryCharge();
    s += "\"fl\":" + String(floatMode && floatLow >= 0 ? String(floatLow) : String("null")) + ",\"flm\":" + String(floatMode) + ",";
    s += "\"dg\":\"" + i2cDiag + "\",";
    s += "\"si\":" + String(siFound ? (siSoft ? 2 : 1) : 0) + ",";   // Si7021: 0 none, 1 SDA pin, 2 MO pin
    s += "\"bat\":" + (bat < 0 ? String("null") : String((long)(bat + 0.5))) + "}";
    return s;
}

// ---------- Cloud functions ----------
String histJson() { return joinArr(d.hours, N_HOURS); }

int setGPP(String arg) {
    double v = arg.toFloat();
    if (v <= 0) return -1;
    d.galPerPulse = v;
    saveData();
    return 1;
}

int resetAll(String arg) {
    if (arg != "all") return -1;
    clearHistory();
    rollBuckets();
    saveData();
    return 1;
}

// ---------- No-flow alert ----------
void checkNoFlow() {
    if (!Time.isValid()) return;
    if (lastFlowTime == 0) lastFlowTime = Time.now();   // start timing from boot
    if (!noFlowAlerted && Time.now() - lastFlowTime > NO_FLOW_HOURS * 3600L) {
        Particle.publish("spring_no_flow", String::format("{\"hours\":%d}", NO_FLOW_HOURS));
        noFlowAlerted = true;
    }
}

// ---------- Setup / loop ----------
void setup() {
    pinMode(METER_PIN, INPUT_PULLUP);
    loadData();
    meterTimer.start();

    Time.zone(TIMEZONE_STD);
    Time.setDSTOffset(1);

    Particle.variable("data", dataJson);
    Particle.variable("hist", histJson);
    Particle.function("setGPP", setGPP);
    Particle.function("reset", resetAll);
    Particle.function("valve", valveFn);
    Particle.function("float", floatFn);

    sensorsBegin();
    floatBegin();
}

void loop() {
    updateTimezone();
    rollBuckets();

    // Move new pulses into the current hour/day/week (wait until clock is set)
    if (Time.isValid() && d.hourId != 0 && pendingPulses > 0) {
        noInterrupts();
        uint32_t p = pendingPulses;
        pendingPulses = 0;
        interrupts();

        d.hours[0] += p;
        d.days[0]  += p;
        d.weeks[0] += p;
        d.totalPulses += p;
        dirty = true;

        lastFlowTime = Time.now();
        lastPulseUnix = Time.now();
        if (noFlowAlerted) {
            Particle.publish("spring_flow_ok", "{}");
            noFlowAlerted = false;
        }
    }

    checkNoFlow();
    sensorsLoop();
    floatLoop();

    if (dirty && millis() - lastSaveMs >= SAVE_INTERVAL_MS) saveData();
}
