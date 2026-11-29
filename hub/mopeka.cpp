// mopeka.cpp -- see mopeka.h.
//
// Advertisement (manufacturer data), as decoded by ESPHome's mopeka_pro_check and the mopeka-iot-ble project:
//   [0..1] 59 00 company id (Nordic)   then 10 bytes:
//   [0] model: 3 Pro Check, 6 Lippert, 8 Pro Plus, 9 Pro Plus cellular, 12 Pro Check Universal (bottom-up, propane);
//       4 / 10 / 11 top-down, 5 Pro H2O (listed, not decoded)
//   [1] bits 0-6: battery, / 32 = volts (CR2032)
//   [2] bits 0-6: temperature + 40 C; bit 7: the sync button is pressed
//   [3..4] LE: bits 0-13 the echo time, bits 14-15 the reading quality (0 none .. 3 good)
//   [5..7] the last 3 bytes of the MAC   [8..9] accelerometer X / Y
// Liquid height in mm = echo x (c0 + c1 t + c2 t^2), t = the raw temperature byte: Mopeka's numbers for propane.
#include "mopeka.h"
#include "util.h"
#include <Preferences.h>
#include <VanNet.h>

namespace mopeka {

const int MAX_DEV = 6;                          // saved sensors + others heard nearby (an RV park can be full of them)
const uint32_t DROP_MS = 5UL * 60 * 1000;       // an unsaved sensor not heard for 5 min drops off the list
const int EMPTY_MM = 38;                        // under this the sensor reads the tank floor: 0 %

struct Tank { const char* name; int fullMm; float lb; };   // ESPHome's tank heights (vertical tanks)
static const Tank TANKS[] = {
  {"20 lb vertical", 254, 20}, {"30 lb vertical", 381, 30}, {"40 lb vertical", 508, 40},
  {"6 kg (Europe)", 336, 13.2f}, {"11 kg (Europe)", 366, 24.3f}, {"14 kg (Europe)", 467, 30.9f},
  {"other: height below", 0, 0},
};
const int N_TANKS = sizeof(TANKS) / sizeof(TANKS[0]);
const int CUSTOM = N_TANKS - 1;

struct Dev {
  bool used, saved;
  char mac[18];
  char name[25];                                // set on the setup page ("" = model + MAC)
  uint8_t tank;                                 // index into TANKS
  uint16_t fullMm;                              // custom tank: liquid height when full
  uint8_t model;
  int rssi;
  uint32_t seenMs, dataMs;                      // last advertisement / last reading with an echo (0 = never)
  bool button;                                  // sync button pressed (in the last advertisement)
  uint8_t quality;                              // of the last advertisement, 0..3
  float batV, tempC, mm;                        // mm: liquid height from the last reading with an echo
};
static Dev dev[MAX_DEV];
static portMUX_TYPE mux = portMUX_INITIALIZER_UNLOCKED;   // onAdvert runs in the Bluetooth task
static Preferences prefs;                                  // "mopeka": m<i> mac, n<i> name, t<i> tank, f<i> full mm

static bool bottomUp(uint8_t m) { return m == 3 || m == 6 || m == 8 || m == 9 || m == 12; }
static bool known(uint8_t m) { return bottomUp(m) || m == 4 || m == 5 || m == 10 || m == 11; }

static const char* product(uint8_t m) {
  switch (m) {
    case 3: return "Mopeka Pro Check";          case 4: return "Mopeka Pro-200 (top-down)";
    case 5: return "Mopeka Pro H2O";            case 6: return "Mopeka Pro (Lippert)";
    case 8: return "Mopeka Pro Plus";           case 9: return "Mopeka Pro Plus (cellular)";
    case 10: case 11: return "Mopeka TD40 / TD200 (top-down)";
    case 12: return "Mopeka Pro Check Universal";
  }
  return "Mopeka sensor";
}

static int findMac(const char* mac) {
  for (int i = 0; i < MAX_DEV; i++) if (dev[i].used && !strcasecmp(dev[i].mac, mac)) return i;
  return -1;
}

void begin() {
  prefs.begin("mopeka", false);
  for (int i = 0; i < MAX_DEV; i++) {
    String si(i);
    if (!prefs.isKey(("m" + si).c_str())) continue;
    Dev& d = dev[i];
    d = Dev();
    d.used = d.saved = true;
    d.batV = d.tempC = d.mm = NAN;
    strlcpy(d.mac, prefs.getString(("m" + si).c_str()).c_str(), sizeof(d.mac));
    strlcpy(d.name, prefs.getString(("n" + si).c_str(), "").c_str(), sizeof(d.name));
    d.tank = min((int)prefs.getUChar(("t" + si).c_str(), 0), CUSTOM);
    d.fullMm = prefs.getUShort(("f" + si).c_str(), 0);
  }
}

void onAdvert(const char* mac, const uint8_t* m, size_t len, int rssi) {
  if (len != 12 || m[0] != 0x59 || m[1] != 0x00) return;
  const uint8_t* p = m + 2;
  if (!known(p[0])) return;                      // another Nordic-chip device
  uint32_t now = millis();
  float batV = (p[1] & 0x7F) / 32.0f;
  int rawT = p[2] & 0x7F;
  bool button = p[2] & 0x80;
  uint16_t raw = p[3] | (p[4] << 8);
  uint8_t q = raw >> 14;
  uint16_t echo = raw & 0x3FFF;
  float mm = bottomUp(p[0]) && q > 0 && echo > 0
           ? echo * (0.573045f - 0.002822f * rawT - 0.00000535f * rawT * rawT) : NAN;

  portENTER_CRITICAL(&mux);
  int i = findMac(mac);
  if (i < 0) {                                   // new: a free slot, else the unsaved one heard longest ago
    for (int j = 0; j < MAX_DEV; j++) if (!dev[j].used) { i = j; break; }
    if (i < 0) for (int j = 0; j < MAX_DEV; j++)
      if (!dev[j].saved && (i < 0 || now - dev[j].seenMs > now - dev[i].seenMs)) i = j;
    if (i >= 0) {
      dev[i] = Dev(); dev[i].used = true; dev[i].mm = NAN;
      strlcpy(dev[i].mac, mac, sizeof(dev[i].mac));
    }
  }
  if (i >= 0) {
    Dev& d = dev[i];
    d.rssi = rssi; d.seenMs = now; d.model = p[0];
    d.batV = batV; d.tempC = rawT - 40; d.button = button; d.quality = q;
    if (!isnan(mm)) { d.mm = mm; d.dataMs = now ? now : 1; }   // no echo (quality 0): keep the last level
  }
  portEXIT_CRITICAL(&mux);
}

// ------------------------------------------------------------------ output
static String showName(const Dev& d) {
  if (d.name[0]) return d.name;
  return String(product(d.model)) + " " + String(d.mac).substring(9);
}
static int fullMm(const Dev& d) { return d.tank == CUSTOM ? d.fullMm : TANKS[d.tank].fullMm; }
static float levelPct(const Dev& d) {
  int f = fullMm(d);
  if (isnan(d.mm) || f <= EMPTY_MM) return NAN;
  return constrain(100.0f * (d.mm - EMPTY_MM) / (f - EMPTY_MM), 0.0f, 100.0f);
}
static int batPct(float v) { return isnan(v) ? -1 : constrain((int)lroundf((v - 2.2f) / 0.65f * 100), 0, 100); }
static const char* qualityText(uint8_t q) {
  static const char* t[] = {"no echo", "weak", "fair", "good"};
  return t[q & 3];
}

static void snapshot(Dev* out) {
  uint32_t now = millis();
  portENTER_CRITICAL(&mux);
  for (int i = 0; i < MAX_DEV; i++)
    if (dev[i].used && !dev[i].saved && now - dev[i].seenMs > DROP_MS) dev[i].used = false;
  memcpy(out, dev, sizeof(dev));
  portEXIT_CRITICAL(&mux);
}

String json() {
  Dev d[MAX_DEV];
  snapshot(d);
  uint32_t now = millis();
  String s = "[";
  bool first = true;
  for (int i = 0; i < MAX_DEV; i++) {
    const Dev& x = d[i];
    if (!x.used) continue;
    if (!first) s += ',';
    first = false;
    float pct = levelPct(x);
    float lb = TANKS[x.tank].lb;
    s += "{\"mac\":\"" + String(x.mac) + "\",\"name\":\"" + vannet::jsonEsc(showName(x)) + "\",\"product\":\""
       + product(x.model) + "\",\"saved\":" + (x.saved ? "true" : "false") + ",\"tank\":\"" + TANKS[x.tank].name
       + "\",\"rssi\":" + x.rssi + ",\"seen\":" + (x.seenMs ? String((now - x.seenMs) / 1000) : String("null"))
       + ",\"age\":" + (x.dataMs ? String((now - x.dataMs) / 1000) : String("null"))
       + ",\"pct\":" + jnum(pct, 1) + ",\"lb\":" + jnum(lb > 0 && !isnan(pct) ? lb * pct / 100 : NAN, 1)
       + ",\"mm\":" + jnum(x.mm, 0) + ",\"quality\":" + x.quality + ",\"bat_v\":" + jnum(x.batV, 2)
       + ",\"bat_pct\":" + (x.seenMs ? String(batPct(x.batV)) : String("null"))
       + ",\"temp_c\":" + (x.seenMs ? jnum(x.tempC, 0) : String("null")) + ",\"button\":" + (x.button ? "true" : "false") + "}";
  }
  return s + "]";
}

String setupHtml() {
  Dev d[MAX_DEV];
  snapshot(d);
  uint32_t now = millis();
  String s;
  for (int pass = 0; pass < 2; pass++)            // saved sensors first, then the others heard nearby
    for (int i = 0; i < MAX_DEV; i++) {
      const Dev& x = d[i];
      if (!x.used || x.saved != (pass == 0)) continue;
      String st;
      if (!x.seenMs) st = "<span class=bad>not heard since the hub started</span>";
      else {
        st = String(x.rssi) + " dBm, heard " + agoText(now - x.seenMs) + " &middot; battery " + batPct(x.batV) + " %";
        if (x.button) st += " &middot; <span class=ok>sync button pressed: this one</span>";
        if (!bottomUp(x.model)) st += " &middot; <span class=warn>this model's level isn't decoded</span>";
        else if (isnan(x.mm)) st += " &middot; <span class=warn>no echo yet (is it under a tank?)</span>";
        else st += " &middot; " + String(x.mm, 0) + " mm of liquid, reading " + qualityText(x.quality);
      }
      String opts;
      for (int t = 0; t < N_TANKS; t++)
        opts += "<option value=" + String(t) + (t == x.tank ? " selected" : "") + ">" + TANKS[t].name + "</option>";
      s += "<form method=POST action=/api/mopeka class=dev><b>" + htmlEsc(showName(x)) + "</b> &middot; " + product(x.model)
         + "<br><small>" + x.mac + " &middot; " + st + "</small>"
         + "<input type=hidden name=mac value=\"" + x.mac + "\">"
         + "<input class=w name=name maxlength=24 placeholder=\"name, e.g. Propane\" value=\"" + htmlEsc(x.name) + "\">"
         + "<label>Tank <select name=tank>" + opts + "</select></label>"
         + "<label>Other tank: liquid height when full <input name=full inputmode=numeric value=\""
         + (x.fullMm ? String(x.fullMm) : String()) + "\"> mm</label>"
         + "<div class=two><button>Save</button>" + (x.saved ? "<button name=forget value=1 class=sec>Forget</button>" : "")
         + "</div></form>";
    }
  if (!s.length()) s = "<p class=warn>No Mopeka sensors heard yet. Bluetooth reaches about 10 m; the propane locker's "
                       "metal door cuts that down.</p>";
  return s;
}

String save(const String& mac, const String& name, int tank, int full, bool forget) {
  if (tank < 0 || tank >= N_TANKS) tank = 0;
  if (!forget && tank == CUSTOM && (full <= EMPTY_MM + 10 || full > 3000))
    return "other tank: give the liquid height when full in mm (more than " + String(EMPTY_MM + 10) + ")";
  portENTER_CRITICAL(&mux);
  int i = findMac(mac.c_str());
  portEXIT_CRITICAL(&mux);
  if (i < 0) return "that sensor is no longer in the list";
  String si(i);
  if (forget) {
    prefs.remove(("m" + si).c_str()); prefs.remove(("n" + si).c_str());
    prefs.remove(("t" + si).c_str()); prefs.remove(("f" + si).c_str());
  } else {
    prefs.putString(("m" + si).c_str(), mac);
    prefs.putString(("n" + si).c_str(), name);
    prefs.putUChar(("t" + si).c_str(), tank);
    prefs.putUShort(("f" + si).c_str(), tank == CUSTOM ? full : 0);
  }
  portENTER_CRITICAL(&mux);
  Dev& d = dev[i];
  if (forget) { d.saved = false; d.name[0] = 0; d.tank = 0; d.fullMm = 0; }
  else {
    d.saved = true;
    strlcpy(d.name, name.c_str(), sizeof(d.name));
    d.tank = tank; d.fullMm = tank == CUSTOM ? full : 0;
  }
  portEXIT_CRITICAL(&mux);
  Serial.printf("mopeka %s: %s\n", mac.c_str(), forget ? "forgotten" : "saved");
  return "";
}

void printStatus() {
  Dev d[MAX_DEV];
  snapshot(d);
  uint32_t now = millis();
  for (int i = 0; i < MAX_DEV; i++) {
    const Dev& x = d[i];
    if (!x.used) continue;
    Serial.printf("  mopeka %s %-24s %-28s %4d dBm %s | %.0f mm (%s) = %.0f %% of %s, bat %.2f V, %.0f C%s",
                  x.mac, showName(x).c_str(), product(x.model), x.rssi, x.saved ? "saved" : "     ", x.mm,
                  qualityText(x.quality), levelPct(x), TANKS[x.tank].name, x.batV, x.tempC, x.button ? ", BUTTON" : "");
    if (x.dataMs) Serial.printf(" (%lu s old)", (unsigned long)((now - x.dataMs) / 1000));
    Serial.println();
  }
}

}  // namespace mopeka
