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
 * Cloud events:
 *   spring_daily     - each midnight, yesterday's gallons
 *   spring_no_flow   - no water for NO_FLOW_HOURS
 *   spring_flow_ok   - water flowing again after a no-flow alert
 *
 * Cloud functions:
 *   setGPP  "10"   - gallons per pulse
 *   reset   "all"  - wipe all history and totals
 */

#include "Particle.h"

// Product firmware version for the McCloud Mountain Water product (raise by 1 for each new upload)
PRODUCT_VERSION(1);

SYSTEM_THREAD(ENABLED);
SerialLogHandler logHandler;

// ---------- Settings ----------
const int    METER_PIN          = D2;
const double GALLONS_PER_PULSE  = 10.0;   // DAE AS320U-150P
const int    TIMEZONE_STD       = -5;     // US Eastern (DST handled automatically)
const int    NO_FLOW_HOURS      = 6;      // alert if no water this long
const unsigned long DEBOUNCE_MS = 50;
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
void onPulse() {
    unsigned long now = millis();
    if (now - lastPulseMs >= DEBOUNCE_MS) {
        if (lastPulseMs != 0) pulseIntervalMs = now - lastPulseMs;
        lastPulseMs = now;
        pendingPulses++;
    }
}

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

String dataJson() {
    String s = "{";
    s += String::format("\"gpp\":%g,\"now\":%ld,\"off\":%ld,\"gpm\":%.1f,\"tot\":%lu,\"ok\":%d,\"lp\":%ld,",
        d.galPerPulse, (long)Time.now(), (long)(Time.local() - Time.now()),
        flowGPM(), (unsigned long)d.totalPulses, Time.isValid() ? 1 : 0, (long)lastPulseUnix);
    s += "\"h\":" + joinArr(d.hours, 24) + ",";
    s += "\"d\":" + joinArr(d.days, N_DAYS) + ",";
    s += "\"w\":" + joinArr(d.weeks, N_WEEKS) + "}";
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
    attachInterrupt(METER_PIN, onPulse, FALLING);

    Time.zone(TIMEZONE_STD);
    Time.setDSTOffset(1);

    Particle.variable("data", dataJson);
    Particle.variable("hist", histJson);
    Particle.function("setGPP", setGPP);
    Particle.function("reset", resetAll);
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

    if (dirty && millis() - lastSaveMs >= SAVE_INTERVAL_MS) saveData();
}
