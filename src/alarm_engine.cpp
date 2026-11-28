#include "alarm_engine.h"
#include "config.h"
#include "cfg_store.h"
#include "io_expander.h"
#include "battery.h"
#include "alerts.h"
#include "sd_log.h"
#include "voice_engine.h"
#include "device_info.h"

// ---------- Estado de alarma por fuente ----------
static bool g_dig[CFG_DIGIN_COUNT + 1];      // estado de alarma de cada entrada (indice 1..CFG_DIGIN_COUNT)
static uint32_t g_digPend[CFG_DIGIN_COUNT + 1]; // retardo a la deteccion: ms en que empezo a querer entrar en alarma (0 = sin pendiente)
static uint8_t g_digState[CFG_DIGIN_COUNT + 1]; // ultimo estado conocido (0/1) de cada entrada: lo usan las reglas
static bool g_anaHigh[CFG_ANA_COUNT];        // sobretension por analogica (el lado bajo lo lleva battery.cpp)
static bool g_rule[CFG_RULE_COUNT];          // reglas combinadas (SOP) R1..R8

static void evalRules(bool doDispatch);   // definida mas abajo; la usa alarmOnDigitalChange

// ---------- Ruteo por telefono (Fase 4-6) ----------
// Un telefono esta suscripto a la alarma 'id' si su lista 'alarmas' es "*" o contiene 'id'
// (ids: ent1..ent20, vint, vext, R1..R8). Separador coma; no distingue mayusculas.
static bool telSubscribed(const String &alarmas, const String &id) {
  String a = alarmas; a.toLowerCase();
  String needle = id; needle.toLowerCase();
  int start = 0;
  while (start <= (int)a.length()) {
    int c = a.indexOf(',', start);
    String tok = (c < 0) ? a.substring(start) : a.substring(start, c);
    tok.trim();
    if (tok == "*" || tok == needle) return true;
    if (c < 0) break;
    start = c + 1;
  }
  return false;
}
static bool medioHas(const String &medios, const char *m) {
  String s = medios; s.toLowerCase();
  return s.indexOf(m) >= 0;
}

// Rutea a los telefonos suscriptos segun 'medios' de la alarma (bitmask): SMS a los que tienen medio "sms",
// y/o una llamada de voz a los que tienen medio "audio" (solo si hay audioFile para esta transicion).
static void routeToPhones(const String &id, const String &text, uint8_t medios, const String &audioFile, bool entering) {
  if (!devEnabled()) return;   // Telealarma deshabilitado: se registra/evalua, pero no se avisa (SMS ni voz)
  bool wantSms   = (medios & MEDIO_SMS);
  bool wantAudio = (medios & MEDIO_AUDIO) && audioFile.length();
  String audioDests, audioOnly;   // audioOnly = suscriptos "audio" sin "sms" (elegibles para respaldo SMS)
  for (uint8_t i = 0; i < cfgTelCount(); i++) {
    const TelCfg &t = cfgTel(i);
    if (t.numero.length() == 0 || !telSubscribed(t.alarmas, id)) continue;
    if (wantSms && medioHas(t.medios, "sms")) alertNoticeTo(t.numero, text);
    if (wantAudio && medioHas(t.medios, "audio")) {
      if (audioDests.length()) audioDests += ",";
      audioDests += t.numero;
      if (!medioHas(t.medios, "sms")) { if (audioOnly.length()) audioOnly += ","; audioOnly += t.numero; }
    }
    // "mqtt" por telefono no aplica: MQTT publica TODAS las alarmas (ver dispatch)
  }
  if (audioDests.length()) voiceEnqueue(audioFile, audioDests, audioOnly, text, id, entering);
}

// ---------- Anti-rebote por estabilizacion (SMS/voz) ----------
// El log y ThingsBoard salen en CADA transicion (historial). El aviso a las PERSONAS (SMS/voz)
// se estabiliza: avisa ya el primer cambio; si la alarma vuelve a cambiar dentro de la ventana
// 'antirrebote', se espera a que se quede quieta y, si el estado final quedo DISTINTO del avisado,
// se avisa una sola vez el estado correcto (nunca se queda avisando un estado viejo).
struct NotifRec {
  String   id;
  int8_t   lastState;   // -1 = sin avisar aun; 0 = normal; 1 = alarma (ultimo estado AVISADO a la persona)
  uint32_t lastMs;      // cuando se aviso por ultima vez
  bool     dirty;       // hay un cambio pendiente de estabilizar
  int8_t   pendState;   // estado del cambio pendiente (0/1)
  uint32_t pendMs;      // momento del ultimo cambio pendiente
  String   pendText;
  uint8_t  pendMedios;
  String   pendAudio;
};
static NotifRec g_notif[CFG_DIGIN_COUNT + CFG_ANA_COUNT + CFG_RULE_COUNT + 2];
static uint8_t  g_notifN = 0;

static NotifRec* findNotif(const String &id) {
  for (uint8_t i = 0; i < g_notifN; i++) if (g_notif[i].id == id) return &g_notif[i];
  if (g_notifN < (uint8_t)(sizeof(g_notif) / sizeof(g_notif[0]))) {
    NotifRec &r = g_notif[g_notifN++];
    r.id = id; r.lastState = -1; r.lastMs = 0; r.dirty = false;
    r.pendState = 0; r.pendMs = 0; r.pendText = ""; r.pendMedios = MEDIO_AMBAS; r.pendAudio = "";
    return &r;
  }
  return nullptr;
}

// Avisar YA (primer cambio / anti-rebote apagado / paso la ventana desde el ultimo aviso)
// o dejar pendiente para que se estabilice.
static void notifyDebounced(const String &id, const String &text, uint8_t medios, const String &audioFile, bool entering) {
  uint16_t win = cfgVoz().antirreboteSeg;
  int8_t   st  = entering ? 1 : 0;
  uint32_t now = millis();
  NotifRec *r = findNotif(id);
  if (!r) { routeToPhones(id, text, medios, audioFile, entering); return; }   // sin lugar en la tabla: avisa directo
  if (win == 0 || r->lastState < 0 || (uint32_t)(now - r->lastMs) >= (uint32_t)win * 1000UL) {
    routeToPhones(id, text, medios, audioFile, entering);                     // avisar YA
    r->lastState = st; r->lastMs = now; r->dirty = false;
    return;
  }
  r->dirty = true; r->pendState = st; r->pendMs = now;                        // dentro de la ventana: esperar a estabilizar
  r->pendText = text; r->pendMedios = medios; r->pendAudio = audioFile;
  sdLogEvent("VOZ_ANTIREBOTE", id + ": " + text + " (rebote, esperando que se estabilice)");
}

// En loop(): si una alarma pendiente lleva 'antirrebote' seg sin cambiar, avisa el estado FINAL
// solo si quedo distinto del ultimo avisado (si volvio al mismo estado, no repite).
void alarmNotifyPoll() {
  uint16_t win = cfgVoz().antirreboteSeg;
  if (win == 0) return;
  uint32_t now = millis();
  for (uint8_t i = 0; i < g_notifN; i++) {
    NotifRec &r = g_notif[i];
    if (!r.dirty) continue;
    if ((uint32_t)(now - r.pendMs) < (uint32_t)win * 1000UL) continue;        // todavia se esta moviendo
    r.dirty = false;
    if (r.pendState != r.lastState) {                                         // quedo en otro estado: avisar el real
      routeToPhones(r.id, r.pendText, r.pendMedios, r.pendAudio, r.pendState == 1);
      r.lastState = r.pendState; r.lastMs = now;
      sdLogEvent("VOZ_ESTABILIZADO", r.id + ": " + r.pendText + " (aviso del estado final)");
    } else {                                                                  // volvio al estado ya avisado
      sdLogEvent("VOZ_ANTIREBOTE", r.id + ": estabilizo en el estado ya avisado (no se repite)");
    }
    r.pendText = ""; r.pendAudio = "";
  }
}

// Despacho comun de una alarma:
//   - SIEMPRE: log en SD. Al servidor (ThingsBoard) solo si reportServer (la fuente reporta al servidor).
//   - El aviso a personas (SMS/voz) pasa por el anti-rebote por estabilizacion (notifyDebounced).
static void dispatch(const String &id, const String &text, uint8_t medios, const String &audioFile = "", bool entering = true, bool esEstado = false, bool reportServer = true) {
  sdLogEvent(esEstado ? "ESTADO" : "ALARMA", text + " [" + id + "]", reportServer);
  notifyDebounced(id, text, medios, audioFile, entering);
}

// ---------- Digitales ----------
static bool digInAlarm(uint8_t n, bool high) {
  if (!cfgDigIn(n).habilitada) return false;   // entrada deshabilitada: nunca en alarma
  switch (cfgDigIn(n).modo) {
    case CFG_DIG_ALTA: return high;
    case CFG_DIG_BAJA: return !high;
    default:           return false;   // CFG_DIG_SIN
  }
}

static uint32_t retardoMs(uint8_t n) {
  const DigInCfg &d = cfgDigIn(n);
  return (uint32_t)d.retardo * (d.retUnidad ? 60000UL : 1000UL);
}

// Aplica el cambio de alarma de una entrada: fija g_dig y despacha (log + aviso).
// Reposicion con "aviso de reposicion" apagado: se loguea pero no avisa (medios = ninguno).
static void setDigAlarm(uint8_t n, bool on) {
  g_dig[n] = on;
  const DigInCfg &d = cfgDigIn(n);
  bool esEstado = (d.clase == CFG_CLASE_ESTADO);
  String label = cfgDigInLabel(n);
  String text = on
    ? (d.msgAlarma.length() ? d.msgAlarma : label + (esEstado ? " activa" : " en alarma"))
    : (d.msgNormal.length() ? d.msgNormal : label + " normal");
  uint8_t medios = on ? d.medios : (d.avisoRepo ? d.medios : MEDIO_NONE);
  dispatch(cfgDigInId(n), text, medios, on ? d.audioIn : d.audioOut, on, esEstado, d.reporta);
}

void alarmOnDigitalChange(uint8_t n, bool state) {
  if (n < 1 || n > CFG_DIGIN_COUNT) return;
  g_digState[n] = state ? 1 : 0;       // guardar el estado conocido ANTES de evaluar (lo leen las reglas)
  bool now = digInAlarm(n, state);
  if (now) {
    if (!g_dig[n]) {                    // quiere entrar en alarma
      if (retardoMs(n) == 0) setDigAlarm(n, true);                 // sin retardo: dispara ya
      else if (g_digPend[n] == 0) { g_digPend[n] = millis(); if (g_digPend[n] == 0) g_digPend[n] = 1; }  // arranca el retardo a la deteccion
    }
  } else {
    g_digPend[n] = 0;                   // dejo el estado de alarma: cancela el retardo pendiente
    if (g_dig[n]) setDigAlarm(n, false);   // volvio a normal
  }
  evalRules(true);                     // SIEMPRE: una regla puede depender de esta entrada aunque ella no tenga alarma
}

// En loop(): confirma las alarmas cuyo retardo a la deteccion ya se cumplio (la entrada siguio activa).
void alarmDetectPoll() {
  uint32_t now = millis();
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) {
    if (g_digPend[n] == 0) continue;
    if ((uint32_t)(now - g_digPend[n]) >= retardoMs(n)) { g_digPend[n] = 0; setDigAlarm(n, true); }
  }
}

// ---------- Reglas combinadas (SOP) ----------
// Expresion "suma de productos": grupos OR ('|') de factores AND ('&'), AND con mas prioridad.
// Factor: <ident><op><numero>  o  <ident> suelto (true si la entrada esta alta).  '!' antepuesto niega.
//   ident: ent1..ent20 (digital, 0/1) | vint (18650) | vext (12V).  Alias: v18650, v12, vbat.
//   op: < > <= >= = == !=     Ejemplos: ent1=1 & ent3=0 | vext<11.5
//   pres(<fuente>): true si la fuente esta presente (ej. pres(vext) & vext<11.5 evita disparar sin la externa).
// Tolera "AND"/"OR", mayusculas, coma decimal y una unidad final (ej. 11.5V).

static String normalizeExpr(const String &in) {
  String s = in;
  s.replace(" AND ", "&"); s.replace(" and ", "&"); s.replace(" And ", "&");
  s.replace(" OR ", "|");  s.replace(" or ", "|");  s.replace(" Or ", "|");
  s.replace("&&", "&");    s.replace("||", "|");
  s.replace(" ", "");      s.replace("\t", "");
  s.toLowerCase();
  return s;
}

// Numero al principio de s (admite signo, coma o punto decimal; corta en la primera letra/unidad)
static float parseNum(const String &s) {
  String t;
  for (int i = 0; i < (int)s.length(); i++) {
    char c = s[i];
    if (c == ',') c = '.';
    if ((c >= '0' && c <= '9') || c == '.' || ((c == '-' || c == '+') && i == 0)) t += c;
    else break;
  }
  return t.toFloat();
}

// Valor del operando izquierdo. Devuelve false si el identificador no existe.
static bool leftValue(const String &id, float &out, bool &isDig) {
  if (id.startsWith("ent")) {
    int n = id.substring(3).toInt();
    if (n < 1 || n > CFG_DIGIN_COUNT) return false;
    isDig = true;
    out = g_digState[n] ? 1.0f : 0.0f;   // estado conocido por el motor (coherente con PROBAR y sin depender del pin)
    return true;
  }
  isDig = false;
  if (id == "vint" || id == "v18650" || id == "vbatint") { out = batInternalV(); return true; }
  if (id == "vext" || id == "v12" || id == "vbat" || id == "vbatext") { out = batExternalV(); return true; }
  return false;
}

// pres(<fuente>): true si la fuente esta "presente"/da una lectura real.
//   pres(vext) = la bateria externa 12V esta conectada;  pres(vint) = siempre;  pres(entN) = n valido.
// Util para que una regla sobre vext no dispare cuando la externa esta desconectada (lee ~0V):
//   ej.  pres(vext) & vext<11.5
static bool evalPres(const String &id) {
  if (id == "vext" || id == "v12" || id == "vbat" || id == "vbatext") return batExternalPresent();
  if (id == "vint" || id == "v18650" || id == "vbatint") return true;
  if (id.startsWith("ent")) { int n = id.substring(3).toInt(); return n >= 1 && n <= CFG_DIGIN_COUNT; }
  return false;
}

static bool evalFactor(String f) {
  if (f.length() == 0) return false;
  bool neg = false;
  if (f[0] == '!') { neg = true; f = f.substring(1); }

  if (f.startsWith("pres(") && f.endsWith(")")) {        // funcion pres(<fuente>)
    bool r = evalPres(f.substring(5, f.length() - 1));
    return neg ? !r : r;
  }

  int p; String op;
  if      ((p = f.indexOf("<=")) >= 0) op = "<=";
  else if ((p = f.indexOf(">=")) >= 0) op = ">=";
  else if ((p = f.indexOf("==")) >= 0) op = "==";
  else if ((p = f.indexOf("!=")) >= 0) op = "!=";
  else if ((p = f.indexOf("<"))  >= 0) op = "<";
  else if ((p = f.indexOf(">"))  >= 0) op = ">";
  else if ((p = f.indexOf("="))  >= 0) op = "=";
  else p = -1;

  float lv; bool isDig;
  bool r;
  if (p < 0) {                                   // identificador suelto: true si esta "alto"
    if (!leftValue(f, lv, isDig)) return false;
    r = lv > 0.5f;
  } else {
    String left  = f.substring(0, p);
    String right = f.substring(p + op.length());
    if (!leftValue(left, lv, isDig)) return false;
    float rv = parseNum(right);
    float d = lv - rv;
    if      (op == "<")  r = lv <  rv;
    else if (op == ">")  r = lv >  rv;
    else if (op == "<=") r = lv <= rv;
    else if (op == ">=") r = lv >= rv;
    else if (op == "!=") r = (d > 0.0001f || d < -0.0001f);
    else                 r = isDig ? ((int)(lv + 0.5f) == (int)(rv + 0.5f))   // = / ==
                                   : (d < 0.05f && d > -0.05f);               // analogico: con tolerancia
  }
  return neg ? !r : r;
}

static bool evalGroup(const String &g) {         // AND de factores separados por '&'
  int start = 0; bool any = false;
  while (start <= (int)g.length()) {
    int amp = g.indexOf('&', start);
    String f = (amp < 0) ? g.substring(start) : g.substring(start, amp);
    if (f.length()) { any = true; if (!evalFactor(f)) return false; }
    if (amp < 0) break;
    start = amp + 1;
  }
  return any;                                    // true solo si hubo al menos un factor y todos dieron true
}

static bool ruleEval(const String &expr) {       // OR de grupos separados por '|'
  String e = normalizeExpr(expr);
  int start = 0;
  while (start <= (int)e.length()) {
    int bar = e.indexOf('|', start);
    String g = (bar < 0) ? e.substring(start) : e.substring(start, bar);
    if (g.length() && evalGroup(g)) return true;
    if (bar < 0) break;
    start = bar + 1;
  }
  return false;
}

static void evalRules(bool doDispatch) {
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++) {
    const ReglaCfg &r = cfgRegla(i);
    if (!r.on || r.expr.length() == 0) { g_rule[i] = false; continue; }
    bool now = ruleEval(r.expr);
    if (now == g_rule[i]) continue;
    g_rule[i] = now;
    if (!doDispatch) continue;
    String text = now ? (r.msgAlarma.length() ? r.msgAlarma : cfgReglaId(i) + " activa")
                      : (r.msgNormal.length() ? r.msgNormal : cfgReglaId(i) + " normal");
    dispatch(cfgReglaId(i), text, r.medios, now ? r.audioIn : r.audioOut, now);
  }
}

// ---------- Analogicas (solo lado alto / sobretension) ----------
static float anaVoltage(uint8_t i, bool &valid) {
  if (i == 0) { valid = true; return batInternalV(); }
  valid = batExternalPresent();         // externa: solo se evalua si esta conectada
  return batExternalV();
}

static void evalAnalogHigh(bool doDispatch) {
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++) {
    const AnaCfg &a = cfgAna(i);
    if (a.modo == CFG_ANA_BAJA) { g_anaHigh[i] = false; continue; }   // solo baja -> lo cubre battery
    bool valid; float v = anaVoltage(i, valid);
    if (!valid) { g_anaHigh[i] = false; continue; }
    bool now = g_anaHigh[i] ? (v > a.alta - a.hist)   // histeresis para salir
                            : (v > a.alta);           // umbral para entrar
    if (now == g_anaHigh[i]) continue;
    g_anaHigh[i] = now;
    if (!doDispatch) continue;
    String label = cfgAnaLabel(i);
    String text = now ? label + ": tension ALTA ("   + String(v, 2) + "V)"
                      : label + ": tension normal ("+ String(v, 2) + "V)";
    dispatch(cfgAnaId(i), text, a.medios, now ? a.audioIn : a.audioOut, now);
  }
}

void alarmPoll() {
  static uint32_t last = 0;
  if (last != 0 && (uint32_t)(millis() - last) < 2000UL) return;
  last = millis();
  evalAnalogHigh(true);
  evalRules(true);          // las reglas pueden depender de analogicas: se reevaluan con el mismo ritmo
}

void alarmBegin() {
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) {
    bool high = (n <= ioInputCount()) ? ioReadInput(n) : false;   // estado inicial desde el pin (si el chip responde)
    g_digState[n] = high ? 1 : 0;
    g_dig[n] = digInAlarm(n, high);
    g_digPend[n] = 0;
  }
  evalAnalogHigh(false);    // sincroniza el estado alto sin despachar (evita un aviso al arrancar)
  evalRules(false);         // sincroniza las reglas sin despachar
}

// ---------- Consulta ----------
static bool anaLow(uint8_t i) {        // el lado bajo lo mantiene battery.cpp
  return (i == 0) ? batInternalLow() : (i == 1) ? batExternalLow() : false;
}
static bool anaActive(uint8_t i) { return anaLow(i) || g_anaHigh[i]; }

bool alarmAnyActive() {
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) if (g_dig[n] && cfgDigIn(n).clase == CFG_CLASE_ALARMA) return true;
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++)   if (anaActive(i)) return true;
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++)  if (g_rule[i]) return true;
  return false;
}

// true si hay alguna entrada "Estado" (informativa) activa -> amarillo del panel
bool estadoAnyActive() {
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) if (g_dig[n] && cfgDigIn(n).clase == CFG_CLASE_ESTADO) return true;
  return false;
}

int alarmActiveList(String &labels) {
  labels = ""; int n = 0;
  for (uint8_t i = 1; i <= CFG_DIGIN_COUNT; i++)
    if (g_dig[i] && cfgDigIn(i).clase == CFG_CLASE_ALARMA) { if (n++) labels += ", "; labels += cfgDigInLabel(i); }
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++)
    if (anaActive(i)) { if (n++) labels += ", "; labels += cfgAnaLabel(i) + (g_anaHigh[i] ? " (alta)" : " (baja)"); }
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++)
    if (g_rule[i]) { if (n++) labels += ", "; labels += cfgReglaId(i); }
  return n;
}

// ---------- Resumen de alarmas activas al arrancar ----------
// Si al encender ya hay alarmas activas (alarmBegin sincroniza sin avisar), avisa UNA sola vez:
//   - SMS: a cada telefono con medio "sms", con las alarmas activas a las que ESE telefono esta suscripto.
//   - Voz: UNA llamada con el audio generico BOOT_ALARM_AUDIO a los telefonos con medio "audio" suscriptos
//     a alguna activa. El silencio horario y la existencia del archivo los maneja el motor de voz.
void alarmBootSummary() {
#if ALARM_BOOT_SUMMARY
  if (!devEnabled()) return;                            // Telealarma deshabilitado: no se avisa al arrancar
  String labelsAll;
  if (alarmActiveList(labelsAll) == 0) return;          // arranque limpio: nada que avisar

  String audioDests, audioOnly;
  for (uint8_t i = 0; i < cfgTelCount(); i++) {
    const TelCfg &t = cfgTel(i);
    if (t.numero.length() == 0) continue;
    bool hasSms = medioHas(t.medios, "sms");
    bool hasAud = medioHas(t.medios, "audio");
    if (!hasSms && !hasAud) continue;

    String mine; int nMine = 0;                         // alarmas activas suscriptas a ESTE telefono
    for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++)
      if (g_dig[n] && cfgDigIn(n).clase == CFG_CLASE_ALARMA && telSubscribed(t.alarmas, cfgDigInId(n)))
        { if (nMine++) mine += ", "; mine += cfgDigInLabel(n); }
    for (uint8_t a = 0; a < CFG_ANA_COUNT; a++)
      if (anaActive(a) && telSubscribed(t.alarmas, cfgAnaId(a)))
        { if (nMine++) mine += ", "; mine += cfgAnaLabel(a) + (g_anaHigh[a] ? " (alta)" : " (baja)"); }
    for (uint8_t r = 0; r < CFG_RULE_COUNT; r++)
      if (g_rule[r] && telSubscribed(t.alarmas, cfgReglaId(r)))
        { if (nMine++) mine += ", "; mine += cfgReglaId(r); }
    if (nMine == 0) continue;                            // no suscripto a ninguna activa

    if (hasSms) alertNoticeTo(t.numero, "Equipo iniciado. Alarmas activas: " + mine);
    if (hasAud) {
      if (audioDests.length()) audioDests += ",";
      audioDests += t.numero;
      if (!hasSms) { if (audioOnly.length()) audioOnly += ","; audioOnly += t.numero; }
    }
  }

  if (audioDests.length())
    voiceEnqueue(BOOT_ALARM_AUDIO, audioDests, audioOnly,
                 "Equipo iniciado con alarmas activas: " + labelsAll, "boot", true);

  sdLogEvent("ALARMA_ARRANQUE", "alarmas activas al encender: " + labelsAll);
#endif
}

void alarmPrintStatus(Print &out) {
  int n = 0;
  for (uint8_t i = 1; i <= CFG_DIGIN_COUNT; i++)
    if (g_dig[i] && cfgDigIn(i).clase == CFG_CLASE_ALARMA) out.printf("%s%s", n++ ? ", " : "En alarma: ", cfgDigInLabel(i).c_str());
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++)
    if (anaActive(i)) out.printf("%s%s%s", n++ ? ", " : "En alarma: ",
                                 cfgAnaLabel(i).c_str(), g_anaHigh[i] ? " (alta)" : " (baja)");
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++)
    if (g_rule[i]) out.printf("%s%s", n++ ? ", " : "En alarma: ", cfgReglaId(i).c_str());
  out.print(n ? "\n" : "Sin alarmas activas\n");
  int e = 0;
  for (uint8_t i = 1; i <= CFG_DIGIN_COUNT; i++)
    if (g_dig[i] && cfgDigIn(i).clase == CFG_CLASE_ESTADO) out.printf("%s%s", e++ ? ", " : "En estado: ", cfgDigInLabel(i).c_str());
  if (e) out.print("\n");
}
