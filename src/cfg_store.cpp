#include "cfg_store.h"
#include "sd_log.h"
#include <Preferences.h>
#include <SD.h>

// ---------- Estado en RAM ----------
static DigInCfg  g_digin[CFG_DIGIN_COUNT + 1];   // 1..CFG_DIGIN_COUNT (indice 0 sin uso)
static AnaCfg    g_ana[CFG_ANA_COUNT];
static ReglaCfg  g_regla[CFG_RULE_COUNT];
static TelCfg    g_tel[CFG_TEL_MAX];
static uint8_t   g_telCount = 0;
static VozCfg    g_voz;

// Archivo de la seccion de voz (local para no tocar config.h: evita recompilar todo)
#ifndef CFG_FILE_VOZ
#define CFG_FILE_VOZ CFG_DIR "/voz.txt"
#endif

static Preferences g_prefs;
static bool        g_nvsOk = false;

// ---------- Utilidades de texto ----------
static String firstToken(const String &s) {
  String t = s; t.trim();
  for (int i = 0; i < (int)t.length(); i++)
    if (t[i] == ' ' || t[i] == '\t') return t.substring(0, i);
  return t;
}

static String cleanText(const String &in, size_t maxB) {
  String t;
  for (size_t i = 0; i < in.length(); i++) {
    unsigned char c = (unsigned char)in[i];
    t += (c < 32 || c == 127) ? ' ' : (char)c;
  }
  t.trim();
  if (t.length() > maxB) {
    size_t cut = maxB;
    while (cut > 0 && ((unsigned char)t[cut] & 0xC0) == 0x80) cut--;   // no cortar un UTF-8 a la mitad
    t = t.substring(0, cut);
  }
  return t;
}

static String anaId(uint8_t i) { return i == 0 ? "vint" : "vext"; }

// Numero del primer token, aceptando coma o punto decimal (ej. "11,5" o "11.5V")
static float toNum(const String &s) {
  String t = firstToken(s); t.replace(',', '.');
  return t.toFloat();
}

// ---------- Defaults ----------
// ---------- medios de notificación (bitmask MEDIO_*) ----------
uint8_t cfgMediosParse(const String &v) {
  String s = v; s.trim(); s.toLowerCase();
  int sp = s.indexOf(' '); if (sp > 0) s.remove(sp);
  if (s == "ninguno" || s == "no"    || s == "nada" || s == "0") return MEDIO_NONE;
  if (s == "sms"     || s == "1")                                return MEDIO_SMS;
  if (s == "audio"   || s == "voz"   || s == "2")                return MEDIO_AUDIO;
  if (s == "ambas"   || s == "ambos" || s == "both" || s == "3") return MEDIO_AMBAS;
  return MEDIO_AMBAS;
}
const char* cfgMediosWord(uint8_t m) {
  switch (m & 3) { case MEDIO_NONE: return "ninguno"; case MEDIO_SMS: return "sms"; case MEDIO_AUDIO: return "audio"; default: return "ambas"; }
}

static void setDefaultsDigIn() {
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) {
    DigInCfg &d = g_digin[n];
    d.label     = "";                               // efectivo "EntN"
    d.msgAlarma = "Ent" + String((unsigned)n) + " en alarma";
    d.msgNormal = "Ent" + String((unsigned)n) + " normal";
    d.modo      = CFG_DIG_ALTA;                      // por defecto: alarma cuando esta alta
    d.clase     = CFG_CLASE_ALARMA;                  // por defecto: Alarma (no Estado)
    d.retardo   = 0;                                 // sin retardo a la deteccion
    d.retUnidad = 0;                                 // segundos
    d.avisoRepo = true;                              // avisa la reposicion (vuelta a normal)
    d.habilitada= true;                              // habilitada
    d.reporta   = true;                              // reporta al servidor (ThingsBoard)
    d.medios    = MEDIO_AMBAS;
    d.audioIn   = "";                                // sin mensaje de voz por defecto
    d.audioOut  = "";
  }
}
static void setDefaultsAna() {
  g_ana[0].label = "Bateria interna";  g_ana[0].baja = BAT_INT_LOW_V; g_ana[0].alta = 4.30f;  g_ana[0].hist = 0.05f; g_ana[0].modo = CFG_ANA_BAJA;
  g_ana[1].label = "Bateria externa";  g_ana[1].baja = BAT_EXT_LOW_V; g_ana[1].alta = 15.0f;  g_ana[1].hist = 0.20f; g_ana[1].modo = CFG_ANA_AMBAS;
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++) { g_ana[i].audioIn = ""; g_ana[i].audioOut = ""; g_ana[i].medios = MEDIO_AMBAS; }
}
static void setDefaultsReglas() {
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++) {
    g_regla[i].expr      = "";
    g_regla[i].msgAlarma = "Regla R" + String((unsigned)(i + 1)) + " activa";
    g_regla[i].msgNormal = "Regla R" + String((unsigned)(i + 1)) + " normal";
    g_regla[i].on        = false;
    g_regla[i].medios    = MEDIO_AMBAS;
    g_regla[i].audioIn   = "";
    g_regla[i].audioOut  = "";
  }
}
static void setDefaultsTel() {
  g_telCount   = 1;
  g_tel[0].numero  = ALERT_DESTINATION;   // admin real (config.h): recibe todas las alarmas por SMS desde el arranque
  g_tel[0].rol     = "admin";
  g_tel[0].alarmas = "*";
  g_tel[0].medios  = "sms";
}
static void setDefaultsVoz() {
  g_voz.ackReq         = false;   // por defecto no se exige confirmacion por tecla
  g_voz.ackTecla       = '1';
  g_voz.reintentos     = 1;       // una repeticion extra si piden confirmacion y no la dan
  g_voz.silDesde       = -1;      // sin horario de silencio
  g_voz.silHasta       = -1;
  g_voz.antirreboteSeg = 60;      // no repetir la misma alarma/sentido por voz antes de 60 s
  g_voz.smsFallback    = true;    // si no atienden/confirman la voz, respaldar por SMS
}

// ---------- Serializacion (structs -> texto key=value) ----------
static String buildEntradas() {
  String s = "# Entradas digitales. alarma: sin | alta | baja\n";
  s += "# medios: 0=ninguno 1=sms 2=audio 3=ambas (a quien se avisa)\n";
  s += "# audio_in/audio_out: archivo de voz en la SD (dir /audio) al entrar/salir de alarma; vacio = sin voz\n\n";
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) {
    DigInCfg &d = g_digin[n];
    s += "[ent" + String((unsigned)n) + "]\n";
    s += "label=" + (d.label.length() ? d.label : ("Entrada " + String((unsigned)n))) + "\n";
    s += "alarma=" + String(d.modo == CFG_DIG_ALTA ? "alta" : d.modo == CFG_DIG_BAJA ? "baja" : "sin") + "\n";
    s += "clase=" + String(d.clase == CFG_CLASE_ESTADO ? "estado" : "alarma") + "\n";
    s += "habilitada=" + String(d.habilitada ? 1 : 0) + "\n";
    s += "reporta=" + String(d.reporta ? 1 : 0) + "\n";
    s += "retardo=" + String((unsigned)d.retardo) + "\n";
    s += "retardo_unidad=" + String(d.retUnidad ? "min" : "seg") + "\n";
    s += "reposicion=" + String(d.avisoRepo ? 1 : 0) + "\n";
    s += "msg_alarma=" + d.msgAlarma + "\n";
    s += "msg_normal=" + d.msgNormal + "\n";
    s += "medios=" + String((unsigned)d.medios) + "\n";
    s += "audio_in=" + d.audioIn + "\n";
    s += "audio_out=" + d.audioOut + "\n\n";
  }
  return s;
}
static String buildAnalog() {
  String s = "# Entradas analogicas. modo: baja | alta | ambas\n\n";
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++) {
    AnaCfg &a = g_ana[i];
    s += "[" + anaId(i) + "]\n";
    s += "label=" + a.label + "\n";
    s += "baja=" + String(a.baja, 2) + "\n";
    s += "alta=" + String(a.alta, 2) + "\n";
    s += "hist=" + String(a.hist, 2) + "\n";
    s += "modo=" + String(a.modo == CFG_ANA_ALTA ? "alta" : a.modo == CFG_ANA_AMBAS ? "ambas" : "baja") + "\n";
    s += "medios=" + String((unsigned)a.medios) + "\n";
    s += "audio_in=" + a.audioIn + "\n";
    s += "audio_out=" + a.audioOut + "\n\n";
  }
  return s;
}
static String buildReglas() {
  String s = "# Reglas combinadas (SOP). Ej: expr=ent1=1 & ent3=0 | vext<11.5\n\n";
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++) {
    ReglaCfg &r = g_regla[i];
    s += "[R" + String((unsigned)(i + 1)) + "]\n";
    s += "expr=" + r.expr + "\n";
    s += "msg_alarma=" + r.msgAlarma + "\n";
    s += "msg_normal=" + r.msgNormal + "\n";
    s += "on=" + String(r.on ? 1 : 0) + "\n";
    s += "medios=" + String((unsigned)r.medios) + "\n";
    s += "audio_in=" + r.audioIn + "\n";
    s += "audio_out=" + r.audioOut + "\n\n";
  }
  return s;
}
static String buildTelefonos() {
  String s = "# Telefonos. alarmas: ids coma-separados o *   medios: sms,audio,mqtt\n\n";
  for (uint8_t i = 0; i < g_telCount; i++) {
    TelCfg &t = g_tel[i];
    s += "[" + t.numero + "]\n";
    s += "rol=" + t.rol + "\n";
    s += "alarmas=" + t.alarmas + "\n";
    s += "medios=" + t.medios + "\n\n";
  }
  return s;
}
static String buildVoz() {
  String s = "# Alarmas por voz (global).\n";
  s += "# ack: exigir confirmacion por tecla (0/1)   tecla: digito de acuse (0..9,*,#)\n";
  s += "# reintentos: repeticiones extra del audio si no confirman (0..3)\n";
  s += "# sil_desde/sil_hasta: horario SIN llamadas (hora 0..23; -1 o iguales = sin silencio)\n";
  s += "# antirrebote: segundos minimos entre llamadas de la misma alarma/sentido (0 = sin limite)\n";
  s += "# sms_fallback: si un telefono con audio no atiende/confirma, mandarle SMS (0/1)\n\n";
  s += "[voz]\n";
  s += "ack=" + String(g_voz.ackReq ? 1 : 0) + "\n";
  s += "tecla=" + String(g_voz.ackTecla) + "\n";
  s += "reintentos=" + String((unsigned)g_voz.reintentos) + "\n";
  s += "sil_desde=" + String((int)g_voz.silDesde) + "\n";
  s += "sil_hasta=" + String((int)g_voz.silHasta) + "\n";
  s += "antirrebote=" + String((unsigned)g_voz.antirreboteSeg) + "\n";
  s += "sms_fallback=" + String(g_voz.smsFallback ? 1 : 0) + "\n\n";
  return s;
}

// ---------- Parsers (texto -> structs) ----------
static void parseEntradas(const String &c) {
  int idx = 0, start = 0;
  while (start < (int)c.length()) {
    int nl = c.indexOf('\n', start);
    String line = (nl < 0) ? c.substring(start) : c.substring(start, nl);
    start = (nl < 0) ? c.length() : nl + 1;
    line.trim();
    if (line.length() == 0 || line[0] == '#') continue;
    if (line[0] == '[') {
      int rb = line.indexOf(']'); String sec = (rb > 1) ? line.substring(1, rb) : ""; sec.trim();
      idx = 0;
      if (sec.startsWith("ent")) { int n = sec.substring(3).toInt(); if (n >= 1 && n <= CFG_DIGIN_COUNT) idx = n; }
      continue;
    }
    if (idx == 0) continue;
    int eq = line.indexOf('='); if (eq < 0) continue;
    String k = line.substring(0, eq); k.trim();
    String v = line.substring(eq + 1);
    DigInCfg &d = g_digin[idx];
    if      (k == "label")      d.label     = cleanText(v, CFG_LABEL_MAX);
    else if (k == "msg_alarma") d.msgAlarma = cleanText(v, CFG_MSG_MAX);
    else if (k == "msg_normal") d.msgNormal = cleanText(v, CFG_MSG_MAX);
    else if (k == "alarma")   { String t = firstToken(v); t.toLowerCase(); d.modo = (t == "alta") ? CFG_DIG_ALTA : (t == "baja") ? CFG_DIG_BAJA : CFG_DIG_SIN; }
    else if (k == "clase")    { String t = firstToken(v); t.toLowerCase(); d.clase = (t == "estado") ? CFG_CLASE_ESTADO : CFG_CLASE_ALARMA; }
    else if (k == "habilitada") d.habilitada = firstToken(v).toInt() != 0;
    else if (k == "reporta")    d.reporta    = firstToken(v).toInt() != 0;
    else if (k == "retardo")    { int r = firstToken(v).toInt(); d.retardo = (r < 0) ? 0 : (r > 9999) ? 9999 : (uint16_t)r; }
    else if (k == "retardo_unidad") { String t = firstToken(v); t.toLowerCase(); d.retUnidad = (t == "min") ? 1 : 0; }
    else if (k == "reposicion") d.avisoRepo = firstToken(v).toInt() != 0;
    else if (k == "medios")     d.medios = cfgMediosParse(v);
    else if (k == "sms")        d.medios = firstToken(v).toInt() ? MEDIO_AMBAS : MEDIO_NONE;   // compat archivos viejos
    else if (k == "audio_in")   d.audioIn  = cleanText(v, CFG_LABEL_MAX);
    else if (k == "audio_out")  d.audioOut = cleanText(v, CFG_LABEL_MAX);
  }
}
static void parseAnalog(const String &c) {
  int idx = -1, start = 0;
  while (start < (int)c.length()) {
    int nl = c.indexOf('\n', start);
    String line = (nl < 0) ? c.substring(start) : c.substring(start, nl);
    start = (nl < 0) ? c.length() : nl + 1;
    line.trim();
    if (line.length() == 0 || line[0] == '#') continue;
    if (line[0] == '[') {
      int rb = line.indexOf(']'); String sec = (rb > 1) ? line.substring(1, rb) : ""; sec.trim();
      idx = (sec == "vint") ? 0 : (sec == "vext") ? 1 : -1;
      continue;
    }
    if (idx < 0) continue;
    int eq = line.indexOf('='); if (eq < 0) continue;
    String k = line.substring(0, eq); k.trim();
    String v = line.substring(eq + 1);
    AnaCfg &a = g_ana[idx];
    if      (k == "label") a.label = cleanText(v, CFG_LABEL_MAX);
    else if (k == "baja")  a.baja  = toNum(v);
    else if (k == "alta")  a.alta  = toNum(v);
    else if (k == "hist")  a.hist  = toNum(v);
    else if (k == "modo") { String t = firstToken(v); t.toLowerCase(); a.modo = (t == "alta") ? CFG_ANA_ALTA : (t == "ambas") ? CFG_ANA_AMBAS : CFG_ANA_BAJA; }
    else if (k == "medios")    a.medios = cfgMediosParse(v);
    else if (k == "audio_in")  a.audioIn  = cleanText(v, CFG_LABEL_MAX);
    else if (k == "audio_out") a.audioOut = cleanText(v, CFG_LABEL_MAX);
  }
}
static void parseReglas(const String &c) {
  int idx = -1, start = 0;
  while (start < (int)c.length()) {
    int nl = c.indexOf('\n', start);
    String line = (nl < 0) ? c.substring(start) : c.substring(start, nl);
    start = (nl < 0) ? c.length() : nl + 1;
    line.trim();
    if (line.length() == 0 || line[0] == '#') continue;
    if (line[0] == '[') {
      int rb = line.indexOf(']'); String sec = (rb > 1) ? line.substring(1, rb) : ""; sec.trim();
      idx = -1;
      if (sec.length() >= 2 && (sec[0] == 'R' || sec[0] == 'r')) { int n = sec.substring(1).toInt(); if (n >= 1 && n <= CFG_RULE_COUNT) idx = n - 1; }
      continue;
    }
    if (idx < 0) continue;
    int eq = line.indexOf('='); if (eq < 0) continue;
    String k = line.substring(0, eq); k.trim();
    String v = line.substring(eq + 1);
    ReglaCfg &r = g_regla[idx];
    if      (k == "expr")       r.expr      = cleanText(v, CFG_EXPR_MAX);
    else if (k == "msg_alarma") r.msgAlarma = cleanText(v, CFG_MSG_MAX);
    else if (k == "msg_normal") r.msgNormal = cleanText(v, CFG_MSG_MAX);
    else if (k == "on")         r.on        = firstToken(v).toInt() != 0;
    else if (k == "medios")     r.medios    = cfgMediosParse(v);
    else if (k == "audio_in")   r.audioIn   = cleanText(v, CFG_LABEL_MAX);
    else if (k == "audio_out")  r.audioOut  = cleanText(v, CFG_LABEL_MAX);
  }
}
static void parseTelefonos(const String &c) {
  g_telCount = 0;
  int idx = -1, start = 0;
  while (start < (int)c.length()) {
    int nl = c.indexOf('\n', start);
    String line = (nl < 0) ? c.substring(start) : c.substring(start, nl);
    start = (nl < 0) ? c.length() : nl + 1;
    line.trim();
    if (line.length() == 0 || line[0] == '#') continue;
    if (line[0] == '[') {
      int rb = line.indexOf(']'); String sec = (rb > 1) ? line.substring(1, rb) : ""; sec.trim();
      idx = -1;
      if (sec.length() && g_telCount < CFG_TEL_MAX) {
        idx = g_telCount++;
        g_tel[idx] = TelCfg();
        g_tel[idx].numero = sec; g_tel[idx].rol = "user"; g_tel[idx].medios = "sms";
      }
      continue;
    }
    if (idx < 0) continue;
    int eq = line.indexOf('='); if (eq < 0) continue;
    String k = line.substring(0, eq); k.trim();
    String v = line.substring(eq + 1); v.trim();
    TelCfg &t = g_tel[idx];
    if      (k == "rol")     t.rol     = cleanText(v, CFG_LABEL_MAX);
    else if (k == "alarmas") t.alarmas = cleanText(v, CFG_EXPR_MAX);
    else if (k == "medios")  { t.medios = cleanText(v, CFG_LABEL_MAX); t.medios.toLowerCase(); }
  }
}
static void parseVoz(const String &c) {
  int start = 0; bool in = false;
  while (start < (int)c.length()) {
    int nl = c.indexOf('\n', start);
    String line = (nl < 0) ? c.substring(start) : c.substring(start, nl);
    start = (nl < 0) ? c.length() : nl + 1;
    line.trim();
    if (line.length() == 0 || line[0] == '#') continue;
    if (line[0] == '[') { int rb = line.indexOf(']'); String sec = (rb > 1) ? line.substring(1, rb) : ""; sec.trim(); sec.toLowerCase(); in = (sec == "voz"); continue; }
    if (!in) continue;
    int eq = line.indexOf('='); if (eq < 0) continue;
    String k = line.substring(0, eq); k.trim(); k.toLowerCase();
    String v = line.substring(eq + 1); v.trim();
    if      (k == "ack")          g_voz.ackReq = firstToken(v).toInt() != 0;
    else if (k == "tecla")       { String t = firstToken(v); if (t.length()) g_voz.ackTecla = t[0]; }
    else if (k == "reintentos")  { int n = firstToken(v).toInt(); g_voz.reintentos = (n < 0) ? 0 : (n > 3) ? 3 : (uint8_t)n; }
    else if (k == "sil_desde")   { int n = firstToken(v).toInt(); g_voz.silDesde = (n >= 0 && n <= 23) ? (int8_t)n : -1; }
    else if (k == "sil_hasta")   { int n = firstToken(v).toInt(); g_voz.silHasta = (n >= 0 && n <= 23) ? (int8_t)n : -1; }
    else if (k == "antirrebote") { long n = firstToken(v).toInt(); g_voz.antirreboteSeg = (n < 0) ? 0 : (n > 65535) ? 65535 : (uint16_t)n; }
    else if (k == "sms_fallback") g_voz.smsFallback = firstToken(v).toInt() != 0;
  }
}

// ---------- Persistencia ----------
static bool writeAtomic(const char *path, const String &content) {
  if (!sdIsReady()) return false;
  String tmp = String(path) + ".tmp";
  if (!sdWriteFile(tmp.c_str(), content)) return false;
  SD.remove(path);
  return SD.rename(tmp.c_str(), path);
}

static void persist(const char *path, const char *nvsKey, const String &canon) {
  if (sdIsReady()) writeAtomic(path, canon);
  if (g_nvsOk)     g_prefs.putString(nvsKey, canon);
}
static void persistEntradas()  { persist(CFG_FILE_ENTRADAS,  "entradas",  buildEntradas());  }
static void persistAnalog()    { persist(CFG_FILE_ANALOG,    "analog",    buildAnalog());    }
static void persistReglas()    { persist(CFG_FILE_REGLAS,    "reglas",    buildReglas());    }
static void persistTelefonos() { persist(CFG_FILE_TELEFONOS, "telefonos", buildTelefonos()); }
static void persistVoz()       { persist(CFG_FILE_VOZ,       "voz",       buildVoz());       }

// Carga un archivo: SD si existe, sino NVS, sino defaults; genera el archivo si falta.
static void loadFile(const char *path, const char *nvsKey,
                     void (*setDefaults)(), void (*parse)(const String &),
                     String (*build)(), const char *reportName) {
  setDefaults();
  String content;
  bool fromSD = false;
  if (sdIsReady() && sdFileExists(path)) { sdReadFile(path, content, CFG_FILE_MAX); fromSD = content.length() > 0; }
  if (!content.length() && g_nvsOk)      content = g_prefs.getString(nvsKey, "");
  if (content.length()) parse(content);
  String canon = build();
  if (sdIsReady() && !fromSD) writeAtomic(path, canon);   // el archivo faltaba: generarlo
  if (g_nvsOk) g_prefs.putString(nvsKey, canon);
  Serial.printf("cfg: %s %s\n", reportName, fromSD ? "(SD)" : (content.length() ? "(NVS)" : "(default)"));
}

void cfgBegin() {
  g_nvsOk = g_prefs.begin("cfg", false);
  if (sdIsReady()) SD.mkdir(CFG_DIR);
  loadFile(CFG_FILE_ENTRADAS,  "entradas",  setDefaultsDigIn,  parseEntradas,  buildEntradas,  "entradas");
  loadFile(CFG_FILE_ANALOG,    "analog",    setDefaultsAna,    parseAnalog,    buildAnalog,    "analog");
  loadFile(CFG_FILE_REGLAS,    "reglas",    setDefaultsReglas, parseReglas,    buildReglas,    "reglas");
  loadFile(CFG_FILE_TELEFONOS, "telefonos", setDefaultsTel,    parseTelefonos, buildTelefonos, "telefonos");
  loadFile(CFG_FILE_VOZ,       "voz",       setDefaultsVoz,    parseVoz,       buildVoz,       "voz");
}

// ---------- Acceso ----------
const DigInCfg& cfgDigIn(uint8_t n) { return (n >= 1 && n <= CFG_DIGIN_COUNT) ? g_digin[n] : g_digin[0]; }
const AnaCfg&   cfgAna(uint8_t i)   { return (i < CFG_ANA_COUNT) ? g_ana[i] : g_ana[0]; }
const ReglaCfg& cfgRegla(uint8_t i) { return (i < CFG_RULE_COUNT) ? g_regla[i] : g_regla[0]; }
uint8_t         cfgTelCount()       { return g_telCount; }
const TelCfg&   cfgTel(uint8_t i)   { return (i < g_telCount) ? g_tel[i] : g_tel[0]; }
const VozCfg&   cfgVoz()            { return g_voz; }

String cfgAdminPhone() {
  for (uint8_t i = 0; i < g_telCount; i++) {       // 1ro: un telefono con rol "admin"
    String r = g_tel[i].rol; r.toLowerCase();
    if (r.indexOf("admin") >= 0 && g_tel[i].numero.length()) return g_tel[i].numero;
  }
  for (uint8_t i = 0; i < g_telCount; i++)          // si no hay admin: el primero con numero
    if (g_tel[i].numero.length()) return g_tel[i].numero;
  return "";                                        // sin telefonos: el llamador mantiene el destino de config.h
}

String cfgDigInId(uint8_t n)    { return "ent" + String((unsigned)n); }
String cfgAnaId(uint8_t i)      { return anaId(i); }
String cfgReglaId(uint8_t i)    { return "R" + String((unsigned)(i + 1)); }
String cfgDigInLabel(uint8_t n) { const DigInCfg &d = cfgDigIn(n); return d.label.length() ? d.label : ("Ent" + String((unsigned)n)); }
String cfgAnaLabel(uint8_t i)   { const AnaCfg &a = cfgAna(i); return a.label.length() ? a.label : anaId(i); }

bool cfgOnSD() { return sdIsReady(); }

void cfgPrintStatus(Print &out) {
  out.printf("Config: %s (espejo NVS %s)\n", cfgOnSD() ? "SD" : "solo NVS", g_nvsOk ? "si" : "no");
  int alarmDig = 0;
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) if (g_digin[n].modo != CFG_DIG_SIN) alarmDig++;
  out.printf("Entradas con alarma: %d/%d\n", alarmDig, CFG_DIGIN_COUNT);
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++)
    out.printf("%s: baja=%.2f alta=%.2f modo=%s\n", cfgAnaId(i).c_str(), g_ana[i].baja, g_ana[i].alta,
               g_ana[i].modo == CFG_ANA_ALTA ? "alta" : g_ana[i].modo == CFG_ANA_AMBAS ? "ambas" : "baja");
  int reglasOn = 0;
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++) if (g_regla[i].on && g_regla[i].expr.length()) reglasOn++;
  out.printf("Reglas activas: %d/%d\n", reglasOn, CFG_RULE_COUNT);
  out.printf("Telefonos: %d\n", (int)g_telCount);
  String sil = (g_voz.silDesde >= 0 && g_voz.silHasta >= 0 && g_voz.silDesde != g_voz.silHasta)
             ? (String((int)g_voz.silDesde) + "-" + String((int)g_voz.silHasta) + "h") : String("no");
  out.printf("Voz: ack=%s tecla=%c reintentos=%u silencio=%s antirrebote=%us smsFallback=%s\n",
             g_voz.ackReq ? "si" : "no", g_voz.ackTecla, (unsigned)g_voz.reintentos,
             sil.c_str(), (unsigned)g_voz.antirreboteSeg, g_voz.smsFallback ? "si" : "no");
}

// ---------- Setters ----------
bool cfgSetDigIn(uint8_t n, const String &key, const String &val, String &msg) {
  if (n < 1 || n > CFG_DIGIN_COUNT) { msg = "Entrada invalida (1.." + String(CFG_DIGIN_COUNT) + ")"; return false; }
  String k = key; k.toLowerCase();
  DigInCfg &d = g_digin[n];
  if      (k == "label")      d.label     = cleanText(val, CFG_LABEL_MAX);
  else if (k == "msg_alarma") d.msgAlarma = cleanText(val, CFG_MSG_MAX);
  else if (k == "msg_normal") d.msgNormal = cleanText(val, CFG_MSG_MAX);
  else if (k == "alarma")   { String t = firstToken(val); t.toLowerCase();
                              if (t == "alta") d.modo = CFG_DIG_ALTA; else if (t == "baja") d.modo = CFG_DIG_BAJA;
                              else if (t == "sin" || t == "no") d.modo = CFG_DIG_SIN; else { msg = "alarma: alta|baja|sin"; return false; } }
  else if (k == "clase") { String t = firstToken(val); t.toLowerCase();
                           uint8_t nueva = (t == "estado") ? CFG_CLASE_ESTADO : (t == "alarma") ? CFG_CLASE_ALARMA : 255;
                           if (nueva == 255) { msg = "clase: alarma|estado"; return false; }
                           if (nueva != d.clase) { d.clase = nueva; d.medios = (nueva == CFG_CLASE_ESTADO) ? MEDIO_NONE : MEDIO_AMBAS; } }  // Estado: avisos apagados por default
  else if (k == "habilitada") { String t = firstToken(val); t.toLowerCase(); d.habilitada = (t == "1" || t == "si" || t == "s\xC3\xAD" || t == "on" || t == "true"); }
  else if (k == "reporta")    { String t = firstToken(val); t.toLowerCase(); d.reporta    = (t == "1" || t == "si" || t == "s\xC3\xAD" || t == "on" || t == "true"); }
  else if (k == "reposicion") { String t = firstToken(val); t.toLowerCase(); d.avisoRepo  = (t == "1" || t == "si" || t == "s\xC3\xAD" || t == "on" || t == "true"); }
  else if (k == "retardo") { int r = firstToken(val).toInt();
                             if (r < 0 || r > 9999) { msg = "retardo: 0..9999 [seg|min]"; return false; }
                             d.retardo = (uint16_t)r; String u = val; u.toLowerCase();
                             d.retUnidad = (u.indexOf("min") >= 0) ? 1 : 0; }
  else if (k == "medios")     d.medios = cfgMediosParse(val);
  else if (k == "sms")        d.medios = firstToken(val).toInt() ? MEDIO_AMBAS : MEDIO_NONE;   // alias compat
  else if (k == "audio_in")   d.audioIn  = cleanText(val, CFG_LABEL_MAX);
  else if (k == "audio_out")  d.audioOut = cleanText(val, CFG_LABEL_MAX);
  else { msg = "clave: label|alarma|clase|habilitada|reporta|retardo|reposicion|msg_alarma|msg_normal|medios|audio_in|audio_out"; return false; }
  persistEntradas();
  msg = cfgDigInId(n) + ": " + k + " actualizado";
  return true;
}

bool cfgSetAna(uint8_t i, const String &key, const String &val, String &msg) {
  if (i >= CFG_ANA_COUNT) { msg = "Analogica invalida (0=vint,1=vext)"; return false; }
  String k = key; k.toLowerCase();
  AnaCfg &a = g_ana[i];
  if      (k == "label") a.label = cleanText(val, CFG_LABEL_MAX);
  else if (k == "baja")  a.baja  = toNum(val);
  else if (k == "alta")  a.alta  = toNum(val);
  else if (k == "hist")  a.hist  = toNum(val);
  else if (k == "modo") { String t = firstToken(val); t.toLowerCase();
                          if (t == "baja") a.modo = CFG_ANA_BAJA; else if (t == "alta") a.modo = CFG_ANA_ALTA;
                          else if (t == "ambas") a.modo = CFG_ANA_AMBAS; else { msg = "modo: baja|alta|ambas"; return false; } }
  else if (k == "audio_in")  a.audioIn  = cleanText(val, CFG_LABEL_MAX);
  else if (k == "audio_out") a.audioOut = cleanText(val, CFG_LABEL_MAX);
  else if (k == "medios")    a.medios = cfgMediosParse(val);
  else { msg = "clave: label|baja|alta|hist|modo|medios|audio_in|audio_out"; return false; }
  persistAnalog();
  msg = cfgAnaId(i) + ": " + k + " actualizado";
  return true;
}

bool cfgSetRegla(uint8_t i, const String &key, const String &val, String &msg) {
  if (i >= CFG_RULE_COUNT) { msg = "Regla invalida (1.." + String(CFG_RULE_COUNT) + ")"; return false; }
  String k = key; k.toLowerCase();
  ReglaCfg &r = g_regla[i];
  if      (k == "expr")       r.expr      = cleanText(val, CFG_EXPR_MAX);
  else if (k == "msg_alarma") r.msgAlarma = cleanText(val, CFG_MSG_MAX);
  else if (k == "msg_normal") r.msgNormal = cleanText(val, CFG_MSG_MAX);
  else if (k == "on")         r.on        = firstToken(val).toInt() != 0;
  else if (k == "audio_in")   r.audioIn   = cleanText(val, CFG_LABEL_MAX);
  else if (k == "audio_out")  r.audioOut  = cleanText(val, CFG_LABEL_MAX);
  else if (k == "medios")     r.medios    = cfgMediosParse(val);
  else { msg = "clave: expr|msg_alarma|msg_normal|on|medios|audio_in|audio_out"; return false; }
  persistReglas();
  msg = cfgReglaId(i) + ": " + k + " actualizado";
  return true;
}

bool cfgSetTel(const String &numero, const String &rol, const String &alarmas, const String &medios, String &msg) {
  String num = numero; num.trim();
  if (num.length() < 3) { msg = "Numero invalido"; return false; }
  int found = -1;
  for (uint8_t i = 0; i < g_telCount; i++) if (g_tel[i].numero == num) { found = i; break; }
  if (found < 0) {
    if (g_telCount >= CFG_TEL_MAX) { msg = "Agenda de alarmas llena (" + String(CFG_TEL_MAX) + ")"; return false; }
    found = g_telCount++;
  }
  TelCfg &t = g_tel[found];
  t.numero  = num;
  t.rol     = cleanText(rol.length() ? rol : "user", CFG_LABEL_MAX);
  t.alarmas = cleanText(alarmas.length() ? alarmas : "*", CFG_EXPR_MAX);
  t.medios  = cleanText(medios.length() ? medios : "sms", CFG_LABEL_MAX); t.medios.toLowerCase();
  persistTelefonos();
  msg = "Telefono " + num + " guardado";
  return true;
}

bool cfgDelTel(const String &numero, String &msg) {
  String num = numero; num.trim();
  int found = -1;
  for (uint8_t i = 0; i < g_telCount; i++) if (g_tel[i].numero == num) { found = i; break; }
  if (found < 0) { msg = "Telefono no encontrado"; return false; }
  for (uint8_t i = found; i + 1 < g_telCount; i++) g_tel[i] = g_tel[i + 1];
  g_telCount--;
  persistTelefonos();
  msg = "Telefono " + num + " borrado";
  return true;
}

bool cfgSetVoz(const String &key, const String &val, String &msg) {
  String k = key; k.toLowerCase();
  if      (k == "ack")          g_voz.ackReq = firstToken(val).toInt() != 0;
  else if (k == "tecla")       { String t = firstToken(val); if (!t.length()) { msg = "tecla vacia"; return false; } g_voz.ackTecla = t[0]; }
  else if (k == "reintentos")  { int n = firstToken(val).toInt(); if (n < 0 || n > 3) { msg = "reintentos: 0..3"; return false; } g_voz.reintentos = (uint8_t)n; }
  else if (k == "sil_desde")   { int n = firstToken(val).toInt(); if (n < -1 || n > 23) { msg = "hora: 0..23 o -1"; return false; } g_voz.silDesde = (int8_t)n; }
  else if (k == "sil_hasta")   { int n = firstToken(val).toInt(); if (n < -1 || n > 23) { msg = "hora: 0..23 o -1"; return false; } g_voz.silHasta = (int8_t)n; }
  else if (k == "antirrebote") { long n = firstToken(val).toInt(); if (n < 0 || n > 65535) { msg = "antirrebote: 0..65535 seg"; return false; } g_voz.antirreboteSeg = (uint16_t)n; }
  else if (k == "sms_fallback") g_voz.smsFallback = firstToken(val).toInt() != 0;
  else { msg = "clave: ack|tecla|reintentos|sil_desde|sil_hasta|antirrebote|sms_fallback"; return false; }
  persistVoz();
  msg = "voz: " + k + " actualizado";
  return true;
}
