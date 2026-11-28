#include "input_cfg.h"
#include "config.h"
#include "io_expander.h"
#include "alerts.h"
#include "sd_log.h"
#include "sms_pdu.h"
#include <Preferences.h>

#ifndef INPUT_LED_DEFAULT_MAX
#define INPUT_LED_DEFAULT_MAX 20       // entradas 1..20 tienen por defecto su LED en la salida del mismo numero
#endif

static Preferences prefs;
static bool        opened = false;

struct InputCfg {
  String  label;       // "" = por defecto
  String  msgHigh;     // "" = sin mensaje propio
  String  msgLow;
  bool    sms;
  uint8_t led;         // 0 = sin LED
};
static InputCfg cfg[IO_MAX_CH + 1];
static String   outLabel[IO_MAX_CH + 1];     // etiqueta de cada salida ("" = por defecto "Sal<n>")

static bool validIn(uint8_t n)  { return n >= 1 && n <= ioInputCount(); }
static uint8_t defaultLed(uint8_t n) {
  return (n <= INPUT_LED_DEFAULT_MAX && n <= ioOutputCount()) ? n : 0;
}

static String key(const char *p, uint8_t n) { return String(p) + String((unsigned)n); }

// Texto de una sola linea, sin controles y con largo acotado (sin cortar un caracter UTF-8)
static String cleanTxt(const String &in, size_t maxBytes) {
  String t;
  for (size_t i = 0; i < in.length(); i++) {
    unsigned char c = (unsigned char)in[i];
    t += (c < 32 || c == 127) ? ' ' : (char)c;
  }
  t.trim();
  return t.length() > maxBytes ? smsUtf8Truncate(t, maxBytes) : t;
}

static void loadOne(uint8_t n) {
  InputCfg &c = cfg[n];
  c.label   = prefs.getString(key("l", n).c_str(), "");
  c.msgHigh = prefs.getString(key("h", n).c_str(), "");
  c.msgLow  = prefs.getString(key("o", n).c_str(), "");
  c.sms     = prefs.getUChar(key("s", n).c_str(), 0) != 0;
  c.led     = prefs.getUChar(key("d", n).c_str(), defaultLed(n));   // sin clave = LED por defecto
}

// ---------- LED ----------
static void mirror(uint8_t n) {
  uint8_t led = cfg[n].led;
  if (led >= 1 && led <= ioOutputCount()) ioWriteOutput(led, ioReadInput(n));
}

bool inputsBegin() {
  opened = prefs.begin("inputs", false);
  for (uint8_t n = 1; n <= ioInputCount() && n <= IO_MAX_CH; n++) {
    cfg[n] = InputCfg();
    cfg[n].led = defaultLed(n);
    if (opened) loadOne(n);
    mirror(n);
  }
  for (uint8_t o = 1; o <= ioOutputCount() && o <= IO_MAX_CH; o++) {
    outLabel[o] = opened ? prefs.getString(key("q", o).c_str(), "") : String("");
  }
  return opened;
}

void inputsUpdate() {
  static uint32_t lastMs = 0;
  if ((uint32_t)(millis() - lastMs) < 2000UL) return;
  lastMs = millis();
  for (uint8_t n = 1; n <= ioInputCount() && n <= IO_MAX_CH; n++) {
    uint8_t led = cfg[n].led;
    if (led >= 1 && led <= ioOutputCount() && ioReadOutput(led) != ioReadInput(n)) ioWriteOutput(led, ioReadInput(n));
  }
}

// ---------- Consulta ----------
String inputLabel(uint8_t n) {
  if (!validIn(n)) return "Ent" + String((unsigned)n);
  return cfg[n].label.length() ? cfg[n].label : "Ent" + String((unsigned)n);
}
String inputMessage(uint8_t n, bool state) {
  if (!validIn(n)) return "";
  return state ? cfg[n].msgHigh : cfg[n].msgLow;
}
String inputStateWord(bool state) { return state ? "Alta" : "Baja"; }
String inputStateText(uint8_t n, bool state) {
  String m = inputMessage(n, state);
  return m.length() ? m : inputStateWord(state);
}
bool inputSmsEnabled(uint8_t n) { return validIn(n) && cfg[n].sms; }
uint8_t inputLed(uint8_t n) { return validIn(n) ? cfg[n].led : 0; }

uint8_t outputOwner(uint8_t out) {
  if (out == 0) return 0;                    // 0 = "sin LED": no es una salida
  for (uint8_t n = 1; n <= ioInputCount() && n <= IO_MAX_CH; n++) if (cfg[n].led == out) return n;
  return 0;
}

String outputLabel(uint8_t out) {
  if (out < 1 || out > ioOutputCount() || out > IO_MAX_CH) return "Sal" + String((unsigned)out);
  if (outLabel[out].length()) return outLabel[out];
#if TELEALARMA_LED_OUT
  if (out == TELEALARMA_LED_OUT) return "Telealarma habilitado";   // LED de estado del Telealarma (manejado por firmware)
#endif
  return "Sal" + String((unsigned)out);
}

// ---------- Cambio de una entrada ----------
void inputsOnChange(uint8_t n, bool state) {
  if (!validIn(n)) return;
  mirror(n);                 // LED asociado (sigue vigente)
  String text = inputLabel(n) + ": " + inputStateText(n, state);
  sdLogEvent("ENTRADA", text + " (IN" + String((unsigned)n) + "=" + (state ? "1" : "0") + ")");
  // El aviso por SMS al cambiar una entrada lo maneja AHORA el motor de alarmas (alarmOnDigitalChange),
  // segun la config de "Alarmas - Entradas digitales". Aca no se manda SMS para no duplicar el aviso.
}

// ---------- Programacion ----------
static bool needValid(uint8_t n, String &msg) {
  if (validIn(n)) return true;
  msg = String("Entrada inválida (1..") + String((unsigned)ioInputCount()) + ")";
  return false;
}
static void saveStr(const String &k, const String &v) {
  if (!opened) return;
  if (v.length()) prefs.putString(k.c_str(), v); else prefs.remove(k.c_str());
}

bool inputSetLabel(uint8_t n, const String &txt, String &msg) {
  if (!needValid(n, msg)) return false;
  cfg[n].label = cleanTxt(txt, INPUT_LABEL_MAX);
  saveStr(key("l", n), cfg[n].label);
  msg = "Ent" + String((unsigned)n) + ": etiqueta = " + inputLabel(n);
  return true;
}
bool inputSetLed(uint8_t n, uint8_t out, String &msg) {
  if (!needValid(n, msg)) return false;
  if (out > ioOutputCount()) { msg = String("Salida inválida (0..") + String((unsigned)ioOutputCount()) + ")"; return false; }
  if (out > 0) {
    uint8_t owner = outputOwner(out);
    if (owner && owner != n) { msg = "La salida " + String((unsigned)out) + " ya es el LED de " + inputLabel(owner) + " (Entrada " + String((unsigned)owner) + " Led 0 la libera)"; return false; }
  }
  uint8_t old = cfg[n].led;
  cfg[n].led = out;
  if (opened) prefs.putUChar(key("d", n).c_str(), out);
  if (old && old != out) ioWriteOutput(old, false);        // la salida que deja de ser LED queda apagada
  if (out) mirror(n);
  msg = inputLabel(n) + ": LED = " + (out ? "salida " + String((unsigned)out) : String("ninguno"));
  return true;
}
bool outputSetLabel(uint8_t out, const String &txt, String &msg) {
  if (out < 1 || out > ioOutputCount() || out > IO_MAX_CH) { msg = String("Salida inválida (1..") + String((unsigned)ioOutputCount()) + ")"; return false; }
  outLabel[out] = cleanTxt(txt, INPUT_LABEL_MAX);
  saveStr(key("q", out), outLabel[out]);
  msg = "Sal" + String((unsigned)out) + ": etiqueta = " + outputLabel(out);
  return true;
}
bool inputReset(uint8_t n, String &msg) {
  if (!needValid(n, msg)) return false;
  uint8_t old = cfg[n].led;
  cfg[n] = InputCfg();
  cfg[n].led = 0;
  if (opened) {
    prefs.remove(key("l", n).c_str());
    prefs.remove(key("h", n).c_str());
    prefs.remove(key("o", n).c_str());
    prefs.remove(key("s", n).c_str());
    prefs.remove(key("d", n).c_str());
    prefs.remove(key("a", n).c_str());   // clave vieja de alarma (ya no se usa): se limpia por las dudas
  }
  // LED por defecto, salvo que esa salida ya sea el LED de otra entrada (dos entradas no comparten LED)
  uint8_t def = defaultLed(n);
  if (def && outputOwner(def) != 0) {
    def = 0;
    if (opened) prefs.putUChar(key("d", n).c_str(), 0);
  }
  cfg[n].led = def;
  if (old && old != cfg[n].led && outputOwner(old) == 0) ioWriteOutput(old, false);
  mirror(n);
  msg = "Ent" + String((unsigned)n) + ": valores por defecto";
  return true;
}

// ---------- Reportes ----------
void inputsPrintReport(Print &out) {
  for (uint8_t n = 1; n <= ioInputCount(); n++) {
    out.printf("%s: %s\n", inputLabel(n).c_str(), inputStateText(n, ioReadInput(n)).c_str());
  }
}

void inputPrintConfig(uint8_t n, Print &out) {
  if (!validIn(n)) { out.printf("Entrada inválida (1..%u)\n", (unsigned)ioInputCount()); return; }
  out.printf("Entrada %u: %s (ahora %s)\n", (unsigned)n, inputLabel(n).c_str(), inputStateWord(ioReadInput(n)).c_str());
  out.printf("Mensaje alto: %s\n", cfg[n].msgHigh.length() ? cfg[n].msgHigh.c_str() : "(ninguno)");
  out.printf("Mensaje bajo: %s\n", cfg[n].msgLow.length() ? cfg[n].msgLow.c_str() : "(ninguno)");
  out.printf("Aviso por SMS: %s\n", cfg[n].sms ? "Sí" : "No");
  if (cfg[n].led) out.printf("LED: salida %u\n", (unsigned)cfg[n].led);
  else            out.print("LED: ninguno\n");
}

void outputsPrintFree(Print &out) {
  bool any = false;
  for (uint8_t o = 1; o <= ioOutputCount(); o++) {
    if (outputOwner(o)) continue;                       // es el LED de una entrada
    out.printf("%s: %s\n", outputLabel(o).c_str(), inputStateWord(ioReadOutput(o)).c_str());
    any = true;
  }
  if (!any) out.print("No hay salidas libres (todas son LED de entradas)\n");
}
