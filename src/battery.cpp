#include "battery.h"
#include "config.h"

static BatEventFn _evFn = nullptr;
void batterySetEventHandler(BatEventFn fn) { _evFn = fn; }
static void emit(const String &e, const String &d, bool err) { if (_evFn) _evFn(e, d, err); }

static float vInt = 0.0f, vExt = 0.0f;
static bool  intLow = false, extLow = false;
static bool  intInit = false, extInit = false;

#if BAT_ENABLED
// Promedia BAT_SAMPLES lecturas calibradas (mV) y aplica el factor del divisor -> Volt
static float readV(uint8_t pin, float ratio) {
  uint32_t acc = 0;
  for (uint8_t i = 0; i < BAT_SAMPLES; i++) acc += analogReadMilliVolts(pin);
  float mv = (float)acc / (float)BAT_SAMPLES;
  return (mv / 1000.0f) * ratio;
}
static float ema(float prev, float nuevo) {
  return (prev * (BAT_EMA_DEN - BAT_EMA_NUM) + nuevo * BAT_EMA_NUM) / (float)BAT_EMA_DEN;
}
#endif

void batteryBegin() {
#if BAT_ENABLED
  analogReadResolution(12);
 #if BAT_INT_ENABLED
  analogSetPinAttenuation(BAT_INT_ADC_PIN, ADC_11db);
 #endif
 #if BAT_EXT_ENABLED
  analogSetPinAttenuation(BAT_EXT_ADC_PIN, ADC_11db);
 #endif
#endif
}

void batteryUpdate() {
#if BAT_ENABLED
  static uint32_t last = 0;
  uint32_t now = millis();
  if (last != 0 && now - last < BAT_READ_MS) return;
  last = now;

 #if BAT_INT_ENABLED
  {
    float v = readV(BAT_INT_ADC_PIN, BAT_INT_RATIO);
    vInt = intInit ? ema(vInt, v) : v;
    intInit = true;
    if (!intLow && vInt <= BAT_INT_LOW_V) {
      intLow = true;
      emit("BATERIA_INTERNA_BAJA", "batería interna baja: " + String(vInt, 2) + " V", true);
    } else if (intLow && vInt >= BAT_INT_OK_V) {
      intLow = false;
      emit("BATERIA_INTERNA_RECUPERADA", "batería interna normal: " + String(vInt, 2) + " V", false);
    }
  }
 #endif

 #if BAT_EXT_ENABLED
  {
    float v = readV(BAT_EXT_ADC_PIN, BAT_EXT_RATIO);
    vExt = extInit ? ema(vExt, v) : v;
    extInit = true;
    if (vExt >= BAT_EXT_PRESENT_V) {                 // conectada: se vigila
      if (!extLow && vExt <= BAT_EXT_LOW_V) {
        extLow = true;
        emit("BATERIA_EXTERNA_BAJA", "batería externa 12V baja: " + String(vExt, 1) + " V", true);
      } else if (extLow && vExt >= BAT_EXT_OK_V) {
        extLow = false;
        emit("BATERIA_EXTERNA_RECUPERADA", "batería externa 12V normal: " + String(vExt, 1) + " V", false);
      }
    } else {
      extLow = false;                                // no conectada: sin alarma
    }
  }
 #endif
#endif
}

float batInternalV() { return vInt; }
float batExternalV() { return vExt; }

bool batExternalPresent() {
#if BAT_ENABLED && BAT_EXT_ENABLED
  return vExt >= BAT_EXT_PRESENT_V;
#else
  return false;
#endif
}
bool batInternalLow() { return intLow; }
bool batExternalLow() { return extLow; }

void batteryStatusLine(String &out) {
#if BAT_ENABLED
 #if BAT_INT_ENABLED
  out += "Batería interna: " + String(vInt, 2) + " V" + (intLow ? " (BAJA)" : "") + "\n";
 #endif
 #if BAT_EXT_ENABLED
  if (batExternalPresent()) out += "Batería externa: " + String(vExt, 1) + " V" + (extLow ? " (BAJA)" : "") + "\n";
  else                      out += "Batería externa: no conectada\n";
 #endif
#endif
}
