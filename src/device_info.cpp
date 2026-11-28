#include "device_info.h"
#include "config.h"
#include "sms_pdu.h"
#include <Preferences.h>

#ifndef DEVICE_MODEL_DEFAULT
#define DEVICE_MODEL_DEFAULT "Telemetría A7670"
#endif

static String serie_, modelo_, ubic_, sim_;
static bool   enabled_   = true;   // Telealarma habilitado (por defecto)
static bool   sysNotices_ = true;  // avisos del sistema habilitados (por defecto)
static bool   eth_       = true;   // Ethernet (W5500) habilitada (por defecto)
static bool   cell_      = true;   // datos moviles para ThingsBoard habilitados (por defecto)

static String cleanTxt(const String &in, size_t maxBytes) {
  String t;
  for (size_t i = 0; i < in.length(); i++) {
    unsigned char c = (unsigned char)in[i];
    t += (c < 32 || c == 127) ? ' ' : (char)c;
  }
  t.trim();
  return t.length() > maxBytes ? smsUtf8Truncate(t, maxBytes) : t;
}

static String defaultSerial() {
  uint64_t mac = ESP.getEfuseMac();
  char b[20];
  snprintf(b, sizeof(b), "%04X%08lX", (unsigned)((mac >> 32) & 0xFFFF), (unsigned long)(mac & 0xFFFFFFFFUL));
  return String(b);
}

void devInfoBegin() {
  Preferences p;
  serie_ = defaultSerial();
  modelo_ = DEVICE_MODEL_DEFAULT;
  ubic_ = "";
  sim_ = "";
  if (p.begin("dev", true)) {
    if (p.isKey("s"))   serie_  = p.getString("s", serie_);
    if (p.isKey("m"))   modelo_ = p.getString("m", modelo_);
    if (p.isKey("u"))   ubic_   = p.getString("u", ubic_);
    if (p.isKey("sim")) sim_    = p.getString("sim", sim_);
    if (p.isKey("en"))  enabled_    = p.getBool("en", true);
    if (p.isKey("sy"))  sysNotices_ = p.getBool("sy", true);
    if (p.isKey("eth")) eth_        = p.getBool("eth", true);
    if (p.isKey("cel")) cell_       = p.getBool("cel", true);
    p.end();
  }
}

String devSerial()   { return serie_; }
String devModel()    { return modelo_; }
String devLocation() { return ubic_; }
String devSim()      { return sim_; }
bool   devEnabled()    { return enabled_; }
bool   devSysNotices() { return sysNotices_; }
bool   devEth()        { return eth_; }
bool   devCell()       { return cell_; }

void devSetSim(const String &num) {
  sim_ = cleanTxt(num, DEV_SIM_MAX);
  Preferences p;
  if (p.begin("dev", false)) { if (sim_.length()) p.putString("sim", sim_); else p.remove("sim"); p.end(); }
}

void devSetEnabled(bool on) {
  enabled_ = on;
  Preferences p;
  if (p.begin("dev", false)) { p.putBool("en", on); p.end(); }
}

void devSetSysNotices(bool on) {
  sysNotices_ = on;
  Preferences p;
  if (p.begin("dev", false)) { p.putBool("sy", on); p.end(); }
}

void devSetEth(bool on) {
  eth_ = on;
  Preferences p;
  if (p.begin("dev", false)) { p.putBool("eth", on); p.end(); }
}

void devSetCell(bool on) {
  cell_ = on;
  Preferences p;
  if (p.begin("dev", false)) { p.putBool("cel", on); p.end(); }
}

bool devInfoSet(const String &field, const String &value, String &msg) {
  String f = field;
  f.toLowerCase();
  Preferences p;
  bool opened = p.begin("dev", false);
  if (f == "serie" || f == "serial" || f == "sn") {
    serie_ = value.length() ? cleanTxt(value, DEV_SERIE_MAX) : defaultSerial();
    if (opened) { if (value.length()) p.putString("s", serie_); else p.remove("s"); }
    msg = "Equipo: número de serie = " + serie_;
  } else if (f == "modelo" || f == "model") {
    modelo_ = value.length() ? cleanTxt(value, DEV_MODELO_MAX) : String(DEVICE_MODEL_DEFAULT);
    if (opened) { if (value.length()) p.putString("m", modelo_); else p.remove("m"); }
    msg = "Equipo: modelo = " + modelo_;
  } else if (f == "ubicacion" || f == "ubicación" || f == "lugar" || f == "location") {
    ubic_ = cleanTxt(value, DEV_UBIC_MAX);
    if (opened) { if (ubic_.length()) p.putString("u", ubic_); else p.remove("u"); }
    msg = "Equipo: ubicación = " + (ubic_.length() ? ubic_ : String("(sin definir)"));
  } else if (f == "sim" || f == "numero" || f == "número" || f == "tel") {
    sim_ = cleanTxt(value, DEV_SIM_MAX);
    if (opened) { if (sim_.length()) p.putString("sim", sim_); else p.remove("sim"); }
    msg = "Equipo: número de SIM = " + (sim_.length() ? sim_ : String("(sin definir)"));
  } else {
    if (opened) p.end();
    msg = "Uso: Equipo Serie|Modelo|Ubicacion|Sim <texto>";
    return false;
  }
  if (opened) p.end();
  return true;
}

void devInfoPrint(Print &out) {
  out.printf("Telealarma: %s\n", enabled_ ? "HABILITADO" : "DESHABILITADO");
  out.printf("Avisos del sistema: %s\n", sysNotices_ ? "HABILITADO" : "DESHABILITADO");
  out.printf("Modelo: %s\n", modelo_.c_str());
  out.printf("Número de serie: %s\n", serie_.c_str());
  out.printf("Ubicación: %s\n", ubic_.length() ? ubic_.c_str() : "(sin definir)");
  out.printf("Número de SIM: %s\n", sim_.length() ? sim_.c_str() : "(sin definir)");
  out.printf("Ethernet: %s\n", eth_ ? "HABILITADA" : "DESHABILITADA");
  out.printf("Datos móviles (ThingsBoard): %s\n", cell_ ? "HABILITADO" : "DESHABILITADO");
}

String devInfoOneLine() {
  String s = modelo_;
  if (ubic_.length()) s += " @ " + ubic_;
  s += " (S/N " + serie_ + ")";
  return s;
}
