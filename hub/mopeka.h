// mopeka.h -- Mopeka Pro propane tank sensors (the ones the "Tank Check" app reads): a puck stuck under the tank that
// measures the liquid height by ultrasound and puts it in its Bluetooth advertisements, unencrypted. Nothing to pair,
// no key, no wiring. The hub lists the sensors it hears; on the setup page you pick yours, name it and say which tank
// it is under (that sets the empty / full heights).
#pragma once
#include <Arduino.h>

namespace mopeka {

void begin();                               // saved sensors from flash
// from the Bluetooth scan (NimBLE task): mfr = manufacturer data including the company id (59 00)
void onAdvert(const char* mac, const uint8_t* mfr, size_t len, int rssi);

String json();                              // [ {...}, ... ] for /api/status
String setupHtml();                         // the sensor list with name and tank fields, for /setup
String save(const String& mac, const String& name, int tank, int fullMm, bool forget);   // "" or an error
void printStatus();                         // serial '?'

}  // namespace mopeka
