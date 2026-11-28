#include "commands.h"
#include "config.h"
#include "modem.h"
#include "gps.h"
#include "time_sync.h"
#include "internet_check.h"
#include "sd_log.h"
#include "alerts.h"
#include "io_expander.h"
#include "ethernet_w5500.h"
#include "input_cfg.h"
#include "alarm_engine.h"
#include "voice_engine.h"
#include "cfg_store.h"
#include "wifi_sta.h"
#include "mqtt_tb.h"
#include "ap_config.h"
#include "device_info.h"
#include "battery.h"
#include "sms_pdu.h"          // smsUtf8Truncate
#include <vector>

// =====================================================================
//  Utilidades
// =====================================================================
static bool restartRequested = false;

bool cmdRestartPending() {
  bool r = restartRequested;
  restartRequested = false;
  return r;
}

static bool factoryRequested = false;
bool cmdFactoryPending() { return factoryRequested; }

void cmdRequestFactory() { factoryRequested = true; restartRequested = true; }   // usado por el pulsador de "a fabrica"

static bool isSms(const CmdContext &c) { return c.source == CMD_FROM_SMS; }
static String who(const CmdContext &c) { return c.source == CMD_FROM_CONSOLE ? String("consola") : c.sender; }

// Primera palabra de s; el resto (sin espacios de los extremos) queda en rest
static String firstToken(const String &s, String &rest) {
  String t = s;
  t.trim();
  int sp = -1;
  for (size_t i = 0; i < t.length(); i++) {
    if (t[i] == ' ' || t[i] == '\t') { sp = (int)i; break; }
  }
  if (sp < 0) { rest = ""; return t; }
  rest = t.substring(sp + 1);
  rest.trim();
  return t.substring(0, sp);
}

static String upper(String s) { s.toUpperCase(); return s; }

// Bits de una mascara como texto, en grupos de 5 ("00010 00000 1"): el primer caracter es la 1
static String bitsText(uint64_t mask, int n) {
  String s;
  for (int i = 0; i < n; i++) {
    if (i > 0 && i % 5 == 0) s += ' ';
    s += ((mask >> i) & 1) ? '1' : '0';
  }
  return s;
}

static int popcount64(uint64_t v) { return __builtin_popcountll(v); }

static const char *ethStateText(W5500State s) {
  switch (s) {
    case W5500_NO_HARDWARE: return "chip no detectado";
    case W5500_LINK_DOWN:   return "sin cable";
    case W5500_NO_IP:       return "sin IP";
    case W5500_READY:       return "listo";
  }
  return "?";
}

// ---------- Permisos ----------
static bool consoleOnly(const CmdContext &ctx, Print &out) {
  if (ctx.source == CMD_FROM_CONSOLE) return true;
  out.print("Solo por consola\n");
  return false;
}

// Exige administrador y, por SMS, el PIN (la consola siempre puede)
static bool needAdmin(const CmdContext &ctx, Print &out) {
  if (ctx.source == CMD_FROM_CONSOLE) return true;
  if (ctx.role != PHONE_ADMIN) { out.print("Solo administradores\n"); return false; }
  if (!ctx.pinOk) {
    out.print(ctx.pinLocked ? "Administración bloqueada temporalmente\n" : "Requiere PIN al inicio: <PIN> <comando>\n");
    return false;
  }
  return true;
}

typedef void (*CmdFn)(const String &args, Print &out, const CmdContext &ctx);
enum CmdLevel { CMD_ANY, CMD_ADMIN, CMD_CONSOLE };

// =====================================================================
//  Comandos de consulta (CMD_ANY)
// =====================================================================
static void cmdAyuda(const String &, Print &out, const CmdContext &ctx) {
  if (isSms(ctx)) {
    // Un comando por línea (el salto de línea viaja en el SMS). Se pueden escribir en mayúsculas o minúsculas.
    out.print("Estado\nEntradas\nSalidas\nGps\nHora\nLog [n]\nSd\nEth\nWifi\nMqtt\nAp\nEquipo\nTelealarma\nAvisos\nInternet\nEntrada n\nCfg\n\n"
              "** Administrador (PIN antes del comando) **\nSalida n Etiqueta\nEntrada n Etiqueta|Led|Borrar\n"
              "Equipo Serie|Modelo|Ubicacion|Sim t\nTelealarma On|Off\nAvisos On|Off\nEthernet On|Off\nDatos On|Off\n"
              "LogDel\nReiniciar\nHora Sync\nNum Lista\nNum Agregar n [Admin]\nNum Borrar n\n"
              "Wifi Red Clave|Borrar\nMqtt Token t|Host h|Intervalo min\nAp On|Off\nFabrica\n\n"
              "** Alarmas (programacion) **\nEnt n Alarma alta|baja|no\nEnt n Msgalarma|Msgnormal|Etiqueta t\nEnt n Medios sms|audio|ambas|ninguno\n"
              "Ana vint|vext Baja|Alta|Hist v | Modo baja|alta|ambas\n"
              "Regla n Expr txt | On | Off | Msgalarma t\nTel Lista|Agregar num [alarmas] [medios]|Borrar num\n");
    return;
  }
  out.print("Comandos (consola y SMS; mayúsculas o minúsculas):\n"
            "  Estado | Entradas | Salidas | Gps | Hora | Log [n] | Sd | Eth | Wifi | Mqtt | Ap | Equipo | Telealarma | Avisos | Internet | Entrada n\n"
            "\n** Administración (por SMS: administrador + PIN al inicio, ej. \"1234 LogDel\") **\n"
            "  Salida <n> Etiqueta <texto> | Salida <n> On|Off (prueba HW, solo no-espejo) | Entrada <n> Etiqueta|Led|Borrar <valor>\n"
            "  Equipo Serie|Modelo|Ubicacion|Sim <texto> | Telealarma On|Off (avisos de alarma) | Avisos On|Off (avisos del sistema)\n"
            "  Ethernet On|Off (red cableada) | Datos On|Off (datos móviles para ThingsBoard)\n"
            "  LogDel | Reiniciar | Hora Sync | Num Lista|Agregar|Borrar\n"
            "  Wifi <red> <clave> | Wifi \"red con espacios\" <clave> | Wifi Borrar\n"
            "  Mqtt Token <token> | Mqtt Host <servidor> [puerto] | Mqtt Intervalo <min> (reporte periódico, 0=off)\n"
            "  Ap On | Ap Off (modo AP con página de configuración) | Fabrica (valores de fábrica)\n"
            "\n** Motor de alarmas (programación en vivo; se guarda en la SD) **\n"
            "  Cfg (resumen) | Ent <n> [Alarma alta|baja|no | Etiqueta|Msgalarma|Msgnormal <t> | Sms 0|1]\n"
            "  Ana vint|vext [Baja|Alta|Hist <v> | Modo baja|alta|ambas]\n"
            "  Regla <n> [Expr <texto> | On | Off | Msgalarma|Msgnormal <t>] | Regla (lista)\n"
            "  Tel [Lista | Agregar <número> [alarmas] [medios] | Borrar <número>]\n"
            "Solo consola:\n"
            "  Io | Evento <txt> | Error <txt> | Eth Test <host> [puerto] | Sms <texto> | Probar <n> <0|1> | AT...\n");
}

static String fmtSize(uint64_t b);
static String sdUsedText();

static void cmdEstado(const String &, Print &out, const CmdContext &ctx) {
  // Alarma primero, con un indicador al frente para que salte a la vista (del motor de alarmas: lo que realmente avisa)
  String alist;
  int nAlarm = alarmActiveList(alist);
  if (isSms(ctx)) out.printf("%s\n", nAlarm ? ("** ALARMA (" + String(nAlarm) + "): " + alist + " **").c_str() : "Sin alarmas");
  else            out.printf("%s\n", nAlarm ? ("\xE2\x9A\xA0 ALARMA (" + String(nAlarm) + "): " + alist).c_str() : "\xE2\x9C\x94 Sin alarmas");
  if (!devEnabled()) out.print(isSms(ctx) ? "** TELEALARMA DESHABILITADO: no se envian avisos **\n"
                                          : "\xE2\x9A\xA0 TELEALARMA DESHABILITADO: no se envían avisos de alarma\n");
  if (!devSysNotices()) out.print(isSms(ctx) ? "** AVISOS DEL SISTEMA DESHABILITADOS **\n"
                                             : "\xE2\x9A\xA0 AVISOS DEL SISTEMA DESHABILITADOS\n");
  out.printf("Equipo: %s\n", devInfoOneLine().c_str());
  out.printf("Hora: %s%s\n", sdLogNow().c_str(), timeSyncIsValid() ? "" : " (sin sincronizar)");
  int sq = modemSignalQuality();
  if (sq >= 0 && sq <= 31) out.printf("Señal módem: %d/31 (%d dBm)\n", sq, csqToDbm(sq));
  else                     out.print("Señal módem: ? (desconocida)\n");
  GpsPosition pos;
  GpsTime t;
  out.print(gpsGetFix(pos, t) ? "GPS: con fix\n" : "GPS: sin fix\n");
  out.printf("Ethernet: %s", ethStateText(w5500State()));
  if (w5500IsReady()) out.printf(" %s", w5500LocalIP().toString().c_str());
  out.print("\n");
  if (wifiConfigured()) out.printf("WiFi: %s\n", wifiConnected() ? "conectado" : "sin conexión");
  out.printf("ThingsBoard: %s | datos por: %s\n", tbConnected() ? "conectado" : "sin conexión", tbChannelName());
  out.print(internetStatusText() + "\n");
  if (sdIsReady()) out.printf("SD: %s\n", sdUsedText().c_str());
  else             out.print("SD: NO DISPONIBLE\n");
  { String bat; batteryStatusLine(bat); out.print(bat); }
  out.printf("Entradas activas: %d/%u | Salidas activas: %d/%u\n",
             popcount64(ioReadInputs()), (unsigned)ioInputCount(),
             popcount64(ioReadOutputs()), (unsigned)ioOutputCount());
}

static void cmdEntradas(const String &, Print &out, const CmdContext &ctx) {
  if (!isSms(ctx)) out.printf("Entradas (1..%u): %s\n", (unsigned)ioInputCount(), bitsText(ioReadInputs(), ioInputCount()).c_str());
  inputsPrintReport(out);      // "etiqueta: mensaje" si la entrada tiene mensaje propio, si no "etiqueta: ALTO/BAJO"
}

static void cmdSalidas(const String &, Print &out, const CmdContext &ctx) {
  if (!isSms(ctx)) out.printf("Salidas (1..%u): %s\n", (unsigned)ioOutputCount(), bitsText(ioReadOutputs(), ioOutputCount()).c_str());
  outputsPrintFree(out);       // por SMS solo las que no son LED de una entrada
}

static void cmdGps(const String &, Print &out, const CmdContext &ctx) {
  if (!modemIsIdle()) { out.print("Módem ocupado, reintentar\n"); return; }
  GpsPosition pos;
  GpsTime t;
  if (!gpsGetFix(pos, t)) { out.print("Sin fix GPS todavía\n"); return; }
  if (isSms(ctx)) {
    out.printf("GPS %.6f,%.6f | %.0fm | %.0fkm/h | %u satélites\n", pos.latitude, pos.longitude,
               pos.altitude, pos.speedKmh, (unsigned)pos.satellites);
    out.printf("https://maps.google.com/?q=%.6f,%.6f\n", pos.latitude, pos.longitude);
    out.printf("Hora %s\n", gpsTimeToString(t, TZ_OFFSET_SEC).c_str());
    return;
  }
  out.printf("Lat: %.6f  Lon: %.6f  Alt: %.1f m\n", pos.latitude, pos.longitude, pos.altitude);
  out.printf("Velocidad: %.1f km/h  Satélites: %u  HDOP: %.1f\n", pos.speedKmh, (unsigned)pos.satellites, pos.hdop);
  out.printf("UTC: %s | Argentina: %s\n", gpsTimeToString(t).c_str(), gpsTimeToString(t, TZ_OFFSET_SEC).c_str());
}

static void cmdHora(const String &args, Print &out, const CmdContext &ctx) {
  if (upper(args) == "SYNC") {
    if (!needAdmin(ctx, out)) return;
    if (!isSms(ctx)) out.print("Sincronizando hora (puede tardar unos segundos)...\n");
    String summary;
    timeSyncRunNow(summary);
    out.print(summary + "\n");
    return;
  }
  timeSyncPrintStatus(out);
}

// Tamano legible: bytes, KB, MB o GB segun corresponda (nunca "0 MB" para algo que ocupa unos KB)
static String fmtSize(uint64_t b) {
  char buf[24];
  if (b < 1024ULL) snprintf(buf, sizeof(buf), "%lu B", (unsigned long)b);
  else if (b < 1024ULL * 1024ULL) snprintf(buf, sizeof(buf), "%.1f KB", b / 1024.0);
  else if (b < 1024ULL * 1024ULL * 1024ULL) snprintf(buf, sizeof(buf), "%.1f MB", b / (1024.0 * 1024.0));
  else snprintf(buf, sizeof(buf), "%.2f GB", b / (1024.0 * 1024.0 * 1024.0));
  String r(buf);
  r.replace('.', ',');
  return r;
}

// "usada 0,02% (345 KB de 29,12 GB)": con decimales y tamaños en la unidad que corresponda
static String sdUsedText() {
  uint64_t total, used;
  sdInfoBytes(total, used);
  double pct = total ? (used * 100.0 / (double)total) : 0.0;
  char pbuf[16];
  snprintf(pbuf, sizeof(pbuf), "%.2f", pct);
  String pcts(pbuf);
  pcts.replace('.', ',');
  if (used > 0 && pct < 0.01) pcts = "<0,01";
  return "usada " + pcts + "% (" + fmtSize(used) + " de " + fmtSize(total) + ")";
}

// ---------- Formato del log por SMS ----------
// Una linea por evento: "<hora> <que paso>: <detalle>", sin el telefono repetido y sin nombres internos.
struct LogEntry { String when, evt, det; };

// Nombre legible de los eventos conocidos; los demas se muestran en minusculas y sin guion bajo
static String logLabel(const String &evt) {
  struct L { const char *k, *v; };
  static const L T[] = {
    {"ARRANQUE", "Arranque"}, {"ERROR", "Error"}, {"ERROR_FATAL", "Error fatal"}, {"ENTRADA", "Entrada"},
    {"ENTRADA_CONFIG", "Entrada configurada"}, {"SALIDA", "Salida"}, {"SALIDA_CONFIG", "Salida configurada"}, {"MODEM_LISTO", "Módem listo"},
    {"SIM_LISTA", "SIM lista"}, {"RED_REGISTRADA", "Red registrada"}, {"GPS_ENCENDIDO", "GPS encendido"},
    {"HORA_SINCRONIZADA", "Hora sincronizada"}, {"HORA_RESINCRONIZADA", "Hora resincronizada"},
    {"INTERNET_OK", "Internet"}, {"INTERNET_FALLO", "Internet"}, {"SD_PERDIDA", "SD perdida"},
    {"SD_RECUPERADA", "SD recuperada"}, {"SD_RECORTADO", "Log recortado"}, {"LOG_BORRADO", "Log borrado"},
    {"REINICIO_REMOTO", "Reinicio pedido"}, {"MODEM_REINICIO", "Reinicio por módem"}, {"NUMEROS", "Agenda"},
    {"MANUAL", "Manual"},
  };
  for (size_t i = 0; i < sizeof(T) / sizeof(T[0]); i++) if (evt == T[i].k) return T[i].v;
  String r = evt;
  r.toLowerCase();
  r.replace('_', ' ');
  if (r.length()) r.setCharAt(0, toupper((unsigned char)r[0]));
  return r;
}

// Saca el teléfono del principio ("+5491162752157: texto" -> "texto")
static String stripPhone(const String &det) {
  int colon = det.indexOf(':');
  if (colon < 8) return det;
  for (int k = 0; k < colon; k++) {
    char c = det[k];
    if (!(isdigit((unsigned char)c) || (k == 0 && c == '+'))) return det;
  }
  String r = det.substring((size_t)colon + 1);
  r.trim();
  return r;
}

// "[2026-11-13 10:05:12] texto" -> "texto" (la hora del aviso ya esta en la linea del log)
static String stripStamps(const String &in) {
  String r = in;
  int a;
  while ((a = r.indexOf('[')) >= 0) {
    int b = r.indexOf(']', (size_t)a);
    if (b < 0) break;
    String left = r.substring(0, (size_t)a);
    String right = r.substring((size_t)b + 1);
    right.trim();
    r = left + right;
  }
  r.trim();
  return r;
}

static void cmdLog(const String &args, Print &out, const CmdContext &ctx) {
  if (!sdIsReady()) { out.print("SD no disponible\n"); return; }
  String tail;
  if (!isSms(ctx)) {
    if (sdLogReadTail(tail, 3000)) {
      out.print("----- últimos eventos -----\n");
      out.print(tail);
      out.print("\n---------------------------\n");
    } else {
      out.print("El log está vacío o no se pudo leer. Probar el comando Sd\n");
    }
    return;
  }

  // Por SMS: los últimos n eventos (3 por defecto, máximo 10), de más viejo a más nuevo. Si no entran en el largo
  // de la respuesta se descartan los más VIEJOS.
  int n = args.toInt();
  if (n < 1) n = 3;
  if (n > 10) n = 10;
  if (!sdLogReadTail(tail, 4000)) { out.print("Log vacío\n"); return; }

  std::vector<LogEntry> all;
  size_t p = 0;
  while (p < tail.length()) {
    int e = tail.indexOf('\n', p);
    if (e < 0) e = (int)tail.length();
    String l = tail.substring(p, (size_t)e);
    p = (size_t)e + 1;
    l.trim();
    if (l.length() == 0 || l.startsWith("fecha_hora;")) continue;
    int a = l.indexOf(';');
    int b = a >= 0 ? l.indexOf(';', (size_t)a + 1) : -1;
    if (a < 0) continue;
    LogEntry le;
    le.when = l.substring(0, (size_t)a);
    le.evt  = (b > a) ? l.substring((size_t)a + 1, (size_t)b) : l.substring((size_t)a + 1);
    le.det  = (b > a) ? l.substring((size_t)b + 1) : String("");
    all.push_back(le);
  }

  // Cada comando por SMS deja "recibido" y "comando" con el mismo texto: se muestra una sola vez (como "Comando").
  std::vector<LogEntry> v;
  for (size_t i = 0; i < all.size(); i++) {
    if (all[i].evt == "SMS_RECIBIDO" && i + 1 < all.size() && all[i + 1].evt == "SMS_COMANDO" &&
        stripPhone(all[i].det) == stripPhone(all[i + 1].det)) continue;
    v.push_back(all[i]);
  }
  if (v.empty()) { out.print("Log vacío\n"); return; }

  size_t from = v.size() > (size_t)n ? v.size() - (size_t)n : 0;
  size_t cnt = v.size() - from;
  String today = sdLogNow().substring(0, 10);
  const size_t budget = SMSCMD_REPLY_MAX_CHARS - 20;     // margen para el encabezado
  size_t each = budget / cnt;                            // largo máximo de cada línea
  if (each < 28) each = 28;
  if (each > 120) each = 120;

  std::vector<String> shown;
  size_t total = 0;
  for (size_t i = v.size(); i > from; i--) {              // de la más nueva hacia atrás
    const LogEntry &le = v[i - 1];
    String when = le.when;
    if (when.length() >= 19 && when[4] == '-') {          // hoy: solo la hora; otro día: "12/11 23:59"
      if (when.startsWith(today)) when = when.substring(11);
      else when = when.substring(8, 10) + "/" + when.substring(5, 7) + " " + when.substring(11, 16);
    }
    String label, det = stripPhone(le.det);
    if (le.evt == "SMS_COMANDO")        { label = "Comando"; }
    else if (le.evt == "SMS_RECIBIDO")  { label = "SMS de " + le.det.substring(0, le.det.indexOf(':') > 0 ? (size_t)le.det.indexOf(':') : 0); }
    else if (le.evt == "SMS_ENVIADO") {
      if (det.startsWith("ALERTA:"))     { label = "Alerta enviada"; det = stripStamps(det.substring(7)); }
      else if (det.startsWith("AVISO:")) { label = "Aviso enviado";  det = stripStamps(det.substring(6)); }
      else                               { label = "Respuesta"; }
    }
    else if (le.evt == "ENTRADA") {                       // quitar el "(IN3=1)" técnico del final
      label = "Entrada";
      int pr = det.lastIndexOf('(');
      if (pr > 0) { det = det.substring(0, (size_t)pr); det.trim(); }
    }
    else { label = logLabel(le.evt); det = stripStamps(det); }
    det.replace('\n', ' ');
    String line = when + " " + label + (det.length() ? ": " + det : String(""));
    if (line.length() > each) line = smsUtf8Truncate(line, each - 2) + "..";
    if (total + line.length() + 1 > budget && !shown.empty()) break;
    total += line.length() + 1;
    shown.push_back(line);
  }
  out.printf("Log (%u eventos):\n", (unsigned)shown.size());
  for (size_t i = shown.size(); i > 0; i--) out.printf("%s\n", shown[i - 1].c_str());
}

static void cmdSd(const String &, Print &out, const CmdContext &ctx) {
  if (!sdIsReady()) { out.print("SD no disponible\n"); return; }
  uint64_t logB = sdLogSize();
  if (isSms(ctx)) {
    out.printf("SD: %s\nLog: %s (tope %s)\n", sdUsedText().c_str(), fmtSize(logB).c_str(), fmtSize((uint64_t)SDLOG_MAX_BYTES).c_str());
    return;
  }
  out.printf("SD OK: %s\n", sdUsedText().c_str());
  out.printf("Log: %s de un tope de %s\n", fmtSize(logB).c_str(), fmtSize((uint64_t)SDLOG_MAX_BYTES).c_str());
  sdLogPrintStatus(out);

  // Prueba real: escribir y leer un archivo
  bool w = sdWriteFile("/test.txt", "prueba SD " + String(millis()));
  String back;
  bool r = sdReadFile("/test.txt", back, 100);
  back.trim();
  out.printf("Escritura: %s | Lectura: %s (\"%s\")\n", w ? "OK" : "FALLÓ", r ? "OK" : "FALLÓ", back.c_str());
  sdDeleteFile("/test.txt");
}

static void cmdInternet(const String &, Print &out, const CmdContext &ctx) {
  if (!modemIsIdle()) { out.print("Módem ocupado, reintentar\n"); return; }
  if (!isSms(ctx)) out.print("Verificando internet (puede tardar unos segundos)...\n");   // por SMS solo va el resultado
  InternetResult r = internetCheckRun();
  out.print(r.lines);
  out.print("\n");
}

static void cmdEth(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = upper(firstToken(args, rest));
  if (sub == "TEST") {
    if (!consoleOnly(ctx, out)) return;
    char host[64] = "";
    int port = 80;
    // 'rest' conserva mayusculas/minusculas; sin argumentos no hay nada que leer
    int n = sscanf(rest.c_str(), "%63s %d", host, &port);
    if (n >= 1 && port > 0 && port < 65536) {
      out.printf("Probando TCP a %s:%d ...\n", host, port);
      bool ok = w5500TestTcp(host, (uint16_t)port);
      out.print(ok ? "Conexión OK\n" : "Falló la conexión (o la red no está lista)\n");
    } else {
      out.print("Uso: ETH TEST <host> [puerto]\n");
    }
    return;
  }
  // Por SMS y por consola se muestra lo mismo: estado, MAC, IP, máscara, gateway y DNS
  w5500PrintStatus(out);
}

// Wifi                     estado (cualquiera)
// Wifi <red> <clave>        conectar (administrador). Si el nombre tiene espacios: Wifi "Mi Red" clave
// Wifi Borrar               olvidar la red y apagar el WiFi
static void cmdWifi(const String &args, Print &out, const CmdContext &ctx) {
  String a = args;
  a.trim();
  if (a.length() == 0) { wifiPrintStatus(out); return; }
  if (!needAdmin(ctx, out)) return;
  String msg;
  if (upper(a) == "BORRAR" || upper(a) == "OFF") {
    if (wifiClear(msg)) sdLogEvent("WIFI_CONFIG", "red borrada por " + who(ctx));
    out.printf("%s\n", msg.c_str());
    return;
  }
  String ssid, pass;
  if (a[0] == '"') {
    int q = a.indexOf('"', 1);
    if (q < 0) { out.print("Falta la comilla de cierre: Wifi \"Mi Red\" clave\n"); return; }
    ssid = a.substring(1, q);
    pass = a.substring(q + 1);
  } else {
    ssid = firstToken(a, pass);
  }
  pass.trim();
  bool ok = wifiSet(ssid, pass, msg);
  out.printf("%s\n", msg.c_str());
  if (ok) sdLogEvent("WIFI_CONFIG", "red \"" + ssid + "\" por " + who(ctx));      // la clave no va al log
}

// Mqtt                         estado (cualquiera)
// Mqtt Token <token>           token del dispositivo en ThingsBoard (administrador)
// Mqtt Host <servidor> [puerto]
static void cmdMqtt(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = upper(firstToken(args, rest));
  if (sub == "") { tbPrintStatus(out); return; }
  if (!needAdmin(ctx, out)) return;
  String msg;
  if (sub == "TOKEN") {
    bool ok = tbSetToken(rest, msg);
    out.printf("%s\n", msg.c_str());
    if (ok) sdLogEvent("MQTT_CONFIG", "token cambiado por " + who(ctx));          // el token no va al log
    return;
  }
  if (sub == "HOST" || sub == "SERVIDOR") {
    String portTxt;
    String host = firstToken(rest, portTxt);
    long port = portTxt.length() ? portTxt.toInt() : 0;
    if (port < 0 || port > 65535) { out.print("Puerto inválido\n"); return; }
    bool ok = tbSetHost(host, (uint16_t)port, msg);
    out.printf("%s\n", msg.c_str());
    if (ok) sdLogEvent("MQTT_CONFIG", msg + " (por " + who(ctx) + ")");
    return;
  }
  if (sub == "INTERVALO" || sub == "PERIODO" || sub == "PERÍODO") {
    rest.trim();
    if (rest.length() == 0) { out.printf("Intervalo de reporte: %u min\n", (unsigned)tbPeriodMin()); return; }
    long m = rest.toInt();
    if (m < 0 || m > 9999) { out.print("Intervalo inválido (0-9999 min)\n"); return; }
    bool ok = tbSetPeriodMin((uint16_t)m, msg);
    out.printf("%s\n", msg.c_str());
    if (ok) sdLogEvent("MQTT_CONFIG", msg + " (por " + who(ctx) + ")");
    return;
  }
  out.print("Uso: Mqtt | Mqtt Token <token> | Mqtt Host <servidor> [puerto] | Mqtt Intervalo <min>\n");
}

// Ap            estado (cualquiera)
// Ap On | Off   activa / apaga el modo AP con la pagina de configuracion (administrador)
static void cmdAp(const String &args, Print &out, const CmdContext &ctx) {
  String a = upper(args);
  a.trim();
  if (a.length() == 0) { apPrintStatus(out); return; }
  if (!needAdmin(ctx, out)) return;
  if (a == "ON" || a == "SI" || a == "1") {
    String msg;
    apStart(who(ctx), msg);
    out.printf("%s\n", msg.c_str());
  } else if (a == "OFF" || a == "NO" || a == "0") {
    if (!apActive()) { out.print("El modo AP ya estaba apagado\n"); return; }
    apRequestStop("pedido por " + who(ctx));
    out.print("Modo AP: se apaga\n");
  } else {
    out.print("Uso: Ap | Ap On | Ap Off\n");
  }
}

// Fabrica             pide confirmacion
// Fabrica Confirmar   (dentro de 2 min, desde el mismo origen) borra toda la configuracion y reinicia
static uint32_t factoryAskMs = 0;
static String   factoryAskWho;
static void cmdFabrica(const String &args, Print &out, const CmdContext &ctx) {
  String a = upper(args);
  a.trim();
  if (a == "CONFIRMAR" || a == "CONFIRMO") {
    if (factoryAskWho.length() == 0 || factoryAskWho != who(ctx) || millis() - factoryAskMs > 120000UL) {
      out.print("Primero enviar: Fabrica\n");
      return;
    }
    factoryAskWho = "";
    sdLogEvent("FABRICA", "valores de fábrica pedidos por " + who(ctx));
    alertsSetRestartReason(("valores de fábrica, pedido por " + who(ctx)).c_str());
    factoryRequested = true;
    restartRequested = true;
    out.print("Se borra la configuración y se reinicia. Queda como administrador el número de config.h. El log de la SD se conserva.\n");
    return;
  }
  factoryAskMs = millis();
  factoryAskWho = who(ctx);
  out.print("Borra WiFi, ThingsBoard, números autorizados, entradas y salidas, y reinicia (el log de la SD se conserva).\n"
            "Para confirmar enviar dentro de 2 min: Fabrica Confirmar\n");
}

// Equipo                         muestra modelo, numero de serie y ubicacion (cualquiera)
// Equipo Serie|Modelo|Ubicacion <texto>   los cambia (administrador)
static void cmdEquipo(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = firstToken(args, rest);
  if (sub.length() == 0) { devInfoPrint(out); return; }
  if (!needAdmin(ctx, out)) return;
  String msg;
  bool ok = devInfoSet(sub, rest == "-" ? String("") : rest, msg);
  out.printf("%s\n", msg.c_str());
  if (ok) sdLogEvent("EQUIPO_CONFIG", msg + " (por " + who(ctx) + ")");
}

// Telealarma                     muestra si el Telealarma esta habilitado (cualquiera)
// Telealarma On|Off              lo habilita/deshabilita (administrador). Deshabilitado: no manda SMS ni llamadas de alarma.
static void cmdTelealarma(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = firstToken(args, rest);
  if (sub.length() == 0) { out.printf("Telealarma: %s\n", devEnabled() ? "HABILITADO" : "DESHABILITADO"); return; }
  if (!needAdmin(ctx, out)) return;
  sub.toLowerCase();
  bool on;
  if      (sub == "on"  || sub == "1" || sub == "habilitar"   || sub == "si") on = true;
  else if (sub == "off" || sub == "0" || sub == "deshabilitar" || sub == "no") on = false;
  else { out.print("Uso: Telealarma On|Off\n"); return; }
  devSetEnabled(on);
#if TELEALARMA_LED_OUT
  ioWriteOutput(TELEALARMA_LED_OUT, on);   // LED de estado del Telealarma (0x23 GPA4)
#endif
  out.printf("Telealarma: %s\n", on ? "HABILITADO" : "DESHABILITADO");
  sdLogEvent("TELEALARMA", String(on ? "habilitado" : "deshabilitado") + " (por " + who(ctx) + ")");
}

// Avisos                         muestra si los avisos del sistema estan habilitados (cualquiera)
// Avisos On|Off                  habilita/deshabilita los avisos del sistema (administrador):
//                                equipo iniciado, internet, cambio de canal, IO_CHIP_FALLO, etc. No afecta a las alarmas.
static void cmdAvisos(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = firstToken(args, rest);
  if (sub.length() == 0) { out.printf("Avisos del sistema: %s\n", devSysNotices() ? "HABILITADO" : "DESHABILITADO"); return; }
  if (!needAdmin(ctx, out)) return;
  sub.toLowerCase();
  bool on;
  if      (sub == "on"  || sub == "1" || sub == "habilitar"   || sub == "si") on = true;
  else if (sub == "off" || sub == "0" || sub == "deshabilitar" || sub == "no") on = false;
  else { out.print("Uso: Avisos On|Off\n"); return; }
  devSetSysNotices(on);
  out.printf("Avisos del sistema: %s\n", on ? "HABILITADO" : "DESHABILITADO");
  sdLogEvent("AVISOS_SISTEMA", String(on ? "habilitado" : "deshabilitado") + " (por " + who(ctx) + ")");
}

// Ethernet                       muestra si la Ethernet (W5500) esta habilitada (cualquiera)
// Ethernet On|Off                habilita/deshabilita la Ethernet (administrador). Se aplica en vivo: al deshabilitar
//                                baja la interfaz y el equipo queda por WiFi o datos moviles.
static void cmdEthernet(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = firstToken(args, rest);
  if (sub.length() == 0) { out.printf("Ethernet: %s\n", devEth() ? "HABILITADA" : "DESHABILITADA"); return; }
  if (!needAdmin(ctx, out)) return;
  sub.toLowerCase();
  bool on;
  if      (sub == "on"  || sub == "1" || sub == "habilitar"   || sub == "si") on = true;
  else if (sub == "off" || sub == "0" || sub == "deshabilitar" || sub == "no") on = false;
  else { out.print("Uso: Ethernet On|Off\n"); return; }
  devSetEth(on);
  w5500SetEnabled(on);   // en vivo: levanta o baja la interfaz
  out.printf("Ethernet: %s\n", on ? "HABILITADA" : "DESHABILITADA");
  sdLogEvent("ETHERNET_CFG", String(on ? "habilitada" : "deshabilitada") + " (por " + who(ctx) + ")");
}

// Datos                          muestra si los datos moviles (ThingsBoard por celular) estan habilitados (cualquiera)
// Datos On|Off                   habilita/deshabilita los datos moviles para ThingsBoard (administrador). Se aplica en vivo.
//                                El modem sigue andando para SMS, voz y GPS; solo se corta el MQTT por celular.
static void cmdDatos(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = firstToken(args, rest);
  if (sub.length() == 0) { out.printf("Datos móviles (ThingsBoard): %s\n", devCell() ? "HABILITADO" : "DESHABILITADO"); return; }
  if (!needAdmin(ctx, out)) return;
  sub.toLowerCase();
  bool on;
  if      (sub == "on"  || sub == "1" || sub == "habilitar"   || sub == "si") on = true;
  else if (sub == "off" || sub == "0" || sub == "deshabilitar" || sub == "no") on = false;
  else { out.print("Uso: Datos On|Off\n"); return; }
  devSetCell(on);
  out.printf("Datos móviles (ThingsBoard): %s\n", on ? "HABILITADO" : "DESHABILITADO");
  sdLogEvent("DATOS_MOVILES_CFG", String(on ? "habilitado" : "deshabilitado") + " (por " + who(ctx) + ")");
}

// =====================================================================
//  Comandos de administracion (CMD_ADMIN)
// =====================================================================
// Salida <n> Etiqueta <texto>   (solo salidas que NO son LED de una entrada; "-" vuelve a la etiqueta por defecto)
static void cmdSalida(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String nTxt = firstToken(args, rest);
  int n = atoi(nTxt.c_str());
  String val;
  String sub = upper(firstToken(rest, val));

  if (n > 255) n = 0;                        // fuera de rango: no debe "dar la vuelta" al pasarlo a 8 bits (257 -> 1)
  if (n >= 1 && (sub == "ETIQUETA" || sub == "LABEL")) {
    uint8_t owner = outputOwner((uint8_t)n);
    if (owner) {                              // es el LED de una entrada: la etiqueta la toma de la entrada
      out.printf("Error: %s es el LED de %s; su etiqueta la toma de la entrada\n", outputLabel((uint8_t)n).c_str(), inputLabel(owner).c_str());
      return;
    }
    String msg;
    bool ok = outputSetLabel((uint8_t)n, val == "-" ? String("") : val, msg);
    out.printf("%s%s\n", ok ? "" : "Error: ", msg.c_str());
    if (ok) sdLogEvent("SALIDA_CONFIG", msg + " (por " + who(ctx) + ")");
    return;
  }
  // Prueba de hardware: On/Off manual de una salida de STATUS (no-espejo). Las salidas espejo (LED de una
  // entrada) las maneja la entrada, no se fuerzan a mano. El valor queda hasta cambiarlo o reiniciar.
  if (n >= 1 && (sub == "ON" || sub == "OFF" || sub == "1" || sub == "0" || sub == "ENCENDER" || sub == "APAGAR")) {
    if (n > (int)ioOutputCount()) {
      out.printf("Error: salida %d fuera de rango (1..%u)\n", n, (unsigned)ioOutputCount());
      return;
    }
#if TELEALARMA_LED_OUT
    if (n == TELEALARMA_LED_OUT) {
      out.printf("Error: %s es el LED de estado del Telealarma; lo maneja el firmware. Usá \"Telealarma On|Off\"\n",
                 outputLabel((uint8_t)n).c_str());
      return;
    }
#endif
    uint8_t owner = outputOwner((uint8_t)n);
    if (owner) {
      out.printf("Error: %s es el LED de %s; la maneja la entrada, no se fuerza a mano\n",
                 outputLabel((uint8_t)n).c_str(), inputLabel(owner).c_str());
      return;
    }
    bool on = (sub == "ON" || sub == "1" || sub == "ENCENDER");
    if (!ioWriteOutput((uint8_t)n, on)) {
      out.printf("Error: no se pudo escribir la salida %d (el expansor no responde)\n", n);
      return;
    }
    out.printf("%s = %s (prueba de hardware)\n", outputLabel((uint8_t)n).c_str(), on ? "ON" : "OFF");
    sdLogEvent("SALIDA_PRUEBA", outputLabel((uint8_t)n) + " = " + (on ? "ON" : "OFF") + " (por " + who(ctx) + ")");
    return;
  }
  out.printf("Uso: Salida <n> Etiqueta <texto> (solo no-espejo) | Salida <n> On|Off (prueba HW, solo no-espejo; n = 1..%u)\n", (unsigned)ioOutputCount());
}

// Entrada <n> [Etiqueta|Led|Borrar <valor>]
static void cmdEntrada(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String nTxt = firstToken(args, rest);
  int n = atoi(nTxt.c_str());
  if (nTxt.length() == 0 || n < 1 || n > 255) {     // > 255 daria la vuelta al pasarlo a 8 bits (257 -> 1)
    out.printf("Uso: Entrada <n> [Etiqueta|Led|Borrar <valor>]   (n = 1..%u)\n", (unsigned)ioInputCount());
    return;
  }
  String val;
  String sub = upper(firstToken(rest, val));
  if (sub == "") { inputPrintConfig((uint8_t)n, out); return; }      // consultar: cualquier número autorizado

  if (!needAdmin(ctx, out)) return;                                  // programar: administrador (+ PIN por SMS)
  String msg;
  bool ok;
  if (sub == "ETIQUETA" || sub == "LABEL")      ok = inputSetLabel((uint8_t)n, val == "-" ? String("") : val, msg);
  else if (sub == "ALARMA" || sub == "ALARM") {
    out.print("La alarma por entrada ahora se configura con \"Ent <n> Alarma alta|baja|no\" (motor de alarmas)\n");
    return;
  }
  else if (sub == "LED") {
    bool num = val.length() > 0 && val.length() <= 3;
    for (size_t i = 0; i < val.length() && num; i++) if (val[i] < '0' || val[i] > '9') num = false;
    int led = num ? atoi(val.c_str()) : -1;
    if (led < 0 || led > 255) { out.print("Uso: Entrada <n> Led <salida>|0\n"); return; }   // texto o fuera de rango: no se toca nada
    ok = inputSetLed((uint8_t)n, (uint8_t)led, msg);
  }
  else if (sub == "BORRAR" || sub == "RESET")   ok = inputReset((uint8_t)n, msg);
  else { out.print("Uso: Entrada <n> Etiqueta|Led|Borrar <valor>   (\"-\" borra el texto; la alarma va por \"Ent <n> ...\")\n"); return; }

  out.printf("%s%s\n", ok ? "" : "Error: ", msg.c_str());
  if (ok) sdLogEvent("ENTRADA_CONFIG", msg + " (por " + who(ctx) + ")");
}

static void cmdLogDel(const String &, Print &out, const CmdContext &ctx) {
  bool ok = sdLogClear();
  out.print(ok ? "Log borrado\n" : "No se pudo borrar todo el log\n");
  if (ok) sdLogEvent("LOG_BORRADO", "por " + who(ctx));      // queda constancia de quien lo borro
}

static void cmdReiniciar(const String &, Print &out, const CmdContext &ctx) {
  sdLogEvent("REINICIO_REMOTO", "pedido por " + who(ctx));
  alertsSetRestartReason(("reinicio pedido por " + who(ctx)).c_str());   // se informa al volver a arrancar
  restartRequested = true;
  out.print("Reiniciando...\n");
}

static void cmdNum(const String &args, Print &out, const CmdContext &ctx) {
  String rest;
  String sub = upper(firstToken(args, rest));
  bool protect = ctx.source != CMD_FROM_CONSOLE;   // salvo por consola, no se permite dejar la agenda sin administradores

  if (sub == "" || sub == "LISTA" || sub == "LIST") { phoneList(out); return; }

  if (sub == "AGREGAR" || sub == "ADD") {
    String roleTxt;
    String num = firstToken(rest, roleTxt);
    roleTxt = upper(roleTxt);
    PhoneRole role = PHONE_USER;
    if (roleTxt == "ADMIN") role = PHONE_ADMIN;
    else if (roleTxt != "" && roleTxt != "USUARIO" && roleTxt != "USER") { out.print("Rol: ADMIN o USUARIO\n"); return; }
    String msg;
    bool ok = phoneAdd(num, role, msg, protect);
    out.printf("%s\n", msg.c_str());
    if (ok) sdLogEvent("NUMEROS", msg + " (por " + who(ctx) + ")");
    return;
  }

  if (sub == "BORRAR" || sub == "DEL" || sub == "ELIMINAR") {
    String msg;
    bool ok = phoneRemove(rest, msg, protect);
    out.printf("%s\n", msg.c_str());
    if (ok) sdLogEvent("NUMEROS", msg + " (por " + who(ctx) + ")");
    return;
  }

  out.print("Uso: NUM LISTA | NUM AGREGAR <número> [ADMIN|USUARIO] | NUM BORRAR <número|posición>\n");
}

// =====================================================================
//  Comandos solo de consola (CMD_CONSOLE)
// =====================================================================
static void cmdIo(const String &, Print &out, const CmdContext &) { ioPrintStatus(out); }

static void cmdEvento(const String &args, Print &out, const CmdContext &) {
  if (args.length() == 0) { out.print("Uso: EVENTO <texto>\n"); return; }
  sdLogEvent("MANUAL", args);
}

static void cmdError(const String &args, Print &out, const CmdContext &) {
  if (args.length() == 0) { out.print("Uso: ERROR <texto>\n"); return; }
  alertError(args);
}

// Prueba de banco: inyecta por software un cambio de entrada digital para probar el motor de alarmas
// SIN los MCP conectados. El motor evalua la entrada 'n' en el estado dado y, si cambia su estado de
// alarma, despacha igual que con hardware real (log + ThingsBoard + SMS a los telefonos suscriptos).
static void cmdProbar(const String &args, Print &out, const CmdContext &) {
  String a = args; a.trim(); a.toUpperCase();
  if (a.startsWith("ENT")) { a = a.substring(3); a.trim(); }     // admite "PROBAR ENT 3 1" o "PROBAR 3 1"
  int sp = a.indexOf(' ');
  if (sp < 0) { out.printf("Uso: PROBAR <entrada 1..%d> <0|1>\n", CFG_DIGIN_COUNT); return; }
  int n  = a.substring(0, sp).toInt();
  int st = a.substring(sp + 1).toInt();
  if (n < 1 || n > CFG_DIGIN_COUNT) { out.printf("Entrada fuera de rango (1..%d)\n", CFG_DIGIN_COUNT); return; }
  bool state = (st != 0);
  out.printf("Simulando entrada %d = %s\n", n, state ? "ALTA (1)" : "BAJA (0)");
  alarmOnDigitalChange((uint8_t)n, state);   // el motor evalua y, si cambia el estado de alarma, despacha
  out.print("Hecho. Si cambio el estado de alarma: log + ThingsBoard + SMS a los suscriptos.\n");
}

// =====================================================================
//  Programacion en vivo del motor de alarmas (cfg_store: SD + NVS)
// =====================================================================
// Parte 'args' en: primer token (destino/numero), subcomando y valor (el resto)
static void split3(const String &args, String &a0, String &sub, String &val) {
  String s = args; s.trim();
  int p = s.indexOf(' ');
  a0  = (p < 0) ? s : s.substring(0, p);
  String rest = (p < 0) ? String("") : s.substring(p + 1); rest.trim();
  int q = rest.indexOf(' ');
  sub = (q < 0) ? rest : rest.substring(0, q);
  val = (q < 0) ? String("") : rest.substring(q + 1); val.trim();
}

// ENT <1-20> [ALARMA alta|baja|no | CLASE alarma|estado | HABILITADA 0|1 | REPORTA 0|1 | RETARDO <0-9999> [seg|min] | REPOSICION 0|1 | ETIQUETA t | MSGALARMA t | MSGNORMAL t | MEDIOS sms|audio|ambas|ninguno | AUDIOIN f | AUDIOOUT f]
static void cmdEnt(const String &args, Print &out, const CmdContext &) {
  String a0, sub, val; split3(args, a0, sub, val);
  int n = a0.toInt();
  if (a0.length() == 0 || n < 1 || n > CFG_DIGIN_COUNT) {
    out.printf("Uso: ENT <1-%d> [ALARMA alta|baja|no | CLASE alarma|estado | HABILITADA 0|1 | REPORTA 0|1 | RETARDO <0-9999> [seg|min] | REPOSICION 0|1 | ETIQUETA t | MSGALARMA t | MSGNORMAL t | MEDIOS sms|audio|ambas|ninguno | AUDIOIN f | AUDIOOUT f]\n", CFG_DIGIN_COUNT);
    return;
  }
  if (sub.length() == 0) {
    const DigInCfg &d = cfgDigIn(n);
    out.printf("%s (%s): alarma=%s clase=%s medios=%s\n", cfgDigInId(n).c_str(), cfgDigInLabel(n).c_str(),
               d.modo == CFG_DIG_ALTA ? "alta" : d.modo == CFG_DIG_BAJA ? "baja" : "no",
               d.clase == CFG_CLASE_ESTADO ? "estado" : "alarma", cfgMediosWord(d.medios));
    out.printf(" habilitada=%s reporta=%s retardo=%u%s reposicion=%s\n", d.habilitada ? "si" : "no",
               d.reporta ? "si" : "no", (unsigned)d.retardo, d.retUnidad ? "min" : "seg", d.avisoRepo ? "si" : "no");
    out.printf(" msg_alarma=%s\n msg_normal=%s\n", d.msgAlarma.c_str(), d.msgNormal.c_str());
    out.printf(" audio_in=%s audio_out=%s\n", d.audioIn.length() ? d.audioIn.c_str() : "(sin voz)", d.audioOut.length() ? d.audioOut.c_str() : "(sin voz)");
    return;
  }
  sub.toUpperCase();
  String key, msg;
  if      (sub == "ALARMA")    key = "alarma";
  else if (sub == "CLASE")     key = "clase";
  else if (sub == "HABILITADA") key = "habilitada";
  else if (sub == "REPORTA")   key = "reporta";
  else if (sub == "RETARDO")   key = "retardo";
  else if (sub == "REPOSICION") key = "reposicion";
  else if (sub == "ETIQUETA")  key = "label";
  else if (sub == "MSGALARMA") key = "msg_alarma";
  else if (sub == "MSGNORMAL") key = "msg_normal";
  else if (sub == "MEDIOS")    key = "medios";
  else if (sub == "SMS")       key = "sms";   // alias compat (0/1 -> ninguno/ambas)
  else if (sub == "AUDIOIN")   key = "audio_in";
  else if (sub == "AUDIOOUT")  key = "audio_out";
  else { out.print("Sub: ALARMA|CLASE|HABILITADA|REPORTA|RETARDO|REPOSICION|ETIQUETA|MSGALARMA|MSGNORMAL|MEDIOS|AUDIOIN|AUDIOOUT\n"); return; }
  out.print((cfgSetDigIn((uint8_t)n, key, val, msg) ? msg : "Error: " + msg) + "\n");
}

// ANA vint|vext [BAJA|ALTA|HIST valor | MODO baja|alta|ambas | ETIQUETA t]   (sin sub: muestra)
static void cmdAna(const String &args, Print &out, const CmdContext &) {
  String a0, sub, val; split3(args, a0, sub, val);
  a0.toLowerCase();
  int i = (a0 == "vint") ? 0 : (a0 == "vext") ? 1 : -1;
  if (i < 0) { out.print("Uso: ANA vint|vext [BAJA|ALTA|HIST valor | MODO baja|alta|ambas | ETIQUETA t | MEDIOS sms|audio|ambas|ninguno | AUDIOIN f | AUDIOOUT f]\n"); return; }
  if (sub.length() == 0) {
    const AnaCfg &an = cfgAna(i);
    out.printf("%s (%s): modo=%s baja=%.2f alta=%.2f hist=%.2f\n", cfgAnaId(i).c_str(), cfgAnaLabel(i).c_str(),
               an.modo == CFG_ANA_ALTA ? "alta" : an.modo == CFG_ANA_AMBAS ? "ambas" : "baja", an.baja, an.alta, an.hist);
    out.printf(" medios=%s audio_in=%s audio_out=%s\n", cfgMediosWord(an.medios), an.audioIn.length() ? an.audioIn.c_str() : "(sin voz)", an.audioOut.length() ? an.audioOut.c_str() : "(sin voz)");
    return;
  }
  sub.toUpperCase();
  String key, msg;
  if      (sub == "BAJA")     key = "baja";
  else if (sub == "ALTA")     key = "alta";
  else if (sub == "HIST")     key = "hist";
  else if (sub == "MODO")     key = "modo";
  else if (sub == "ETIQUETA") key = "label";
  else if (sub == "AUDIOIN")  key = "audio_in";
  else if (sub == "AUDIOOUT") key = "audio_out";
  else if (sub == "MEDIOS")   key = "medios";
  else { out.print("Sub: BAJA|ALTA|HIST|MODO|ETIQUETA|MEDIOS|AUDIOIN|AUDIOOUT\n"); return; }
  out.print((cfgSetAna((uint8_t)i, key, val, msg) ? msg : "Error: " + msg) + "\n");
}

// REGLA <1-8> [EXPR txt | ON | OFF | MSGALARMA t | MSGNORMAL t]   (sin n: lista todas; sin sub: muestra)
static void cmdRegla(const String &args, Print &out, const CmdContext &) {
  String a = args; a.trim();
  if (a.length() == 0) {
    for (uint8_t k = 0; k < CFG_RULE_COUNT; k++) {
      const ReglaCfg &r = cfgRegla(k);
      out.printf("R%u [%s] %s\n", (unsigned)(k + 1), r.on ? "ON" : "off", r.expr.length() ? r.expr.c_str() : "(vacia)");
    }
    out.printf("Uso: REGLA <1-%d> [EXPR txt | ON | OFF | MSGALARMA t | MSGNORMAL t | MEDIOS sms|audio|ambas|ninguno | AUDIOIN f | AUDIOOUT f]\n", CFG_RULE_COUNT);
    return;
  }
  String a0, sub, val; split3(args, a0, sub, val);
  int n = a0.toInt();
  if (n < 1 || n > CFG_RULE_COUNT) { out.printf("Regla 1..%d\n", CFG_RULE_COUNT); return; }
  uint8_t i = (uint8_t)(n - 1);
  if (sub.length() == 0) {
    const ReglaCfg &r = cfgRegla(i);
    out.printf("R%d [%s]\n expr=%s\n msg_alarma=%s\n msg_normal=%s\n", n, r.on ? "ON" : "off",
               r.expr.c_str(), r.msgAlarma.c_str(), r.msgNormal.c_str());
    out.printf(" medios=%s audio_in=%s audio_out=%s\n", cfgMediosWord(r.medios), r.audioIn.length() ? r.audioIn.c_str() : "(sin voz)", r.audioOut.length() ? r.audioOut.c_str() : "(sin voz)");
    return;
  }
  String keyword = sub; keyword.toUpperCase();
  String key, msg;
  if      (keyword == "EXPR")      key = "expr";
  else if (keyword == "ON")      { key = "on"; val = "1"; }
  else if (keyword == "OFF")     { key = "on"; val = "0"; }
  else if (keyword == "MSGALARMA") key = "msg_alarma";
  else if (keyword == "MSGNORMAL") key = "msg_normal";
  else if (keyword == "AUDIOIN")   key = "audio_in";
  else if (keyword == "AUDIOOUT")  key = "audio_out";
  else if (keyword == "MEDIOS")    key = "medios";
  else { out.print("Sub: EXPR|ON|OFF|MSGALARMA|MSGNORMAL|MEDIOS|AUDIOIN|AUDIOOUT\n"); return; }
  out.print((cfgSetRegla(i, key, val, msg) ? msg : "Error: " + msg) + "\n");
}

// TEL [LISTA | AGREGAR <num> [alarmas] [medios] | BORRAR <num>]
static void cmdTel(const String &args, Print &out, const CmdContext &) {
  String a = args; a.trim();
  String verb, rest;
  int p = a.indexOf(' ');
  verb = (p < 0) ? a : a.substring(0, p); verb.toUpperCase();
  rest = (p < 0) ? String("") : a.substring(p + 1); rest.trim();
  if (a.length() == 0 || verb == "LISTA" || verb == "LIST") {
    if (cfgTelCount() == 0) { out.print("Sin teléfonos\n"); return; }
    for (uint8_t i = 0; i < cfgTelCount(); i++) {
      const TelCfg &t = cfgTel(i);
      out.printf("%s rol=%s alarmas=%s medios=%s\n", t.numero.c_str(), t.rol.c_str(), t.alarmas.c_str(), t.medios.c_str());
    }
    return;
  }
  String msg;
  if (verb == "AGREGAR" || verb == "ADD") {
    String num = rest, alarmas = "*", medios = "sms";
    int s1 = rest.indexOf(' ');
    if (s1 >= 0) {
      num = rest.substring(0, s1);
      String r2 = rest.substring(s1 + 1); r2.trim();
      int s2 = r2.indexOf(' ');
      alarmas = (s2 < 0) ? r2 : r2.substring(0, s2);
      if (s2 >= 0) { medios = r2.substring(s2 + 1); medios.trim(); }
    }
    out.print((cfgSetTel(num, "", alarmas, medios, msg) ? msg : "Error: " + msg) + "\n");
  } else if (verb == "BORRAR" || verb == "DEL" || verb == "QUITAR") {
    out.print((cfgDelTel(rest, msg) ? msg : "Error: " + msg) + "\n");
  } else {
    out.print("Uso: TEL [LISTA | AGREGAR <num> [alarmas] [medios] | BORRAR <num>]\n");
  }
}

// CFG: resumen de la config del motor + alarmas activas
static void cmdCfg(const String &, Print &out, const CmdContext &) {
  cfgPrintStatus(out);
  out.printf("Datos a ThingsBoard por: %s\n", tbChannelName());
  alarmPrintStatus(out);
  voicePrintStatus(out);
}

// Prueba de banco de audio en llamada: sube /audio/test.wav al FS del modem y lo reproduce en una llamada.
// BLOQUEANTE (hasta ~45 s). Sirve para confirmar que el modem reproduce audio al que atiende.
// VOZ [ACK 0|1 | TECLA d | REINTENTOS 0-3 | SILDESDE h|-1 | SILHASTA h|-1 | ANTIRREBOTE seg | SMSFALLBACK 0|1]
static void cmdVoz(const String &args, Print &out, const CmdContext &) {
  String a = args; a.trim();
  if (a.length() == 0) {
    const VozCfg &v = cfgVoz();
    out.printf("Voz: ack=%d tecla=%c reintentos=%u sil_desde=%d sil_hasta=%d antirrebote=%us sms_fallback=%d\n",
               v.ackReq ? 1 : 0, v.ackTecla, (unsigned)v.reintentos, (int)v.silDesde, (int)v.silHasta,
               (unsigned)v.antirreboteSeg, v.smsFallback ? 1 : 0);
    out.print("Uso: VOZ [ACK 0|1 | TECLA d | REINTENTOS 0-3 | SILDESDE h|-1 | SILHASTA h|-1 | ANTIRREBOTE seg | SMSFALLBACK 0|1]\n");
    return;
  }
  int sp = a.indexOf(' ');
  String kw = (sp < 0) ? a : a.substring(0, sp); kw.toUpperCase();
  String vv = (sp < 0) ? String("") : a.substring(sp + 1); vv.trim();
  String key, msg;
  if      (kw == "ACK")         key = "ack";
  else if (kw == "TECLA")       key = "tecla";
  else if (kw == "REINTENTOS")  key = "reintentos";
  else if (kw == "SILDESDE")    key = "sil_desde";
  else if (kw == "SILHASTA")    key = "sil_hasta";
  else if (kw == "ANTIRREBOTE") key = "antirrebote";
  else if (kw == "SMSFALLBACK") key = "sms_fallback";
  else { out.print("Sub: ACK|TECLA|REINTENTOS|SILDESDE|SILHASTA|ANTIRREBOTE|SMSFALLBACK\n"); return; }
  out.print((cfgSetVoz(key, vv, msg) ? msg : "Error: " + msg) + "\n");
}

static void cmdVozTest(const String &args, Print &out, const CmdContext &) {
  String num = args; num.trim();
  if (num.length() < 3) { out.print("Uso: VozTest <numero>   (sube /audio/test.wav al modem y lo reproduce en una llamada)\n"); return; }
  if (!sdIsReady()) { out.print("SD no disponible\n"); return; }
  const char *path = "/audio/test.wav";
  if (!sdFileExists(path)) { out.print("Falta /audio/test.wav en la SD\n"); return; }
  size_t sz = sdFileSize(path);
  if (sz == 0 || sz > 200000) { out.printf("Tamano invalido (%u bytes)\n", (unsigned)sz); return; }
  uint8_t *buf = (uint8_t *)malloc(sz);
  if (!buf) { out.print("Sin memoria para el audio\n"); return; }
  size_t n = sdReadBytes(path, buf, sz);
  if (n != sz) { free(buf); out.printf("No se pudo leer el audio (%u/%u)\n", (unsigned)n, (unsigned)sz); return; }
  out.printf("Subiendo %u bytes al modem (C:/test.wav)...\n", (unsigned)sz);
  bool up = modemUploadFile("C:/test.wav", buf, sz);
  free(buf);
  if (!up) { out.print("Fallo la subida al modem (CFTRANRX)\n"); return; }
  out.printf("OK. Llamando a %s y reproduciendo al remoto...\n", num.c_str());
  bool ok = modemCallPlayFile(num, "C:/test.wav", 30000, 15000);
  out.print(ok ? "Listo: atendio y se reprodujo. Escuchaste la sirena?\n" : "No se completo (no atendio o fallo la reproduccion)\n");
}

static void cmdSmsSend(const String &args, Print &out, const CmdContext &) {
  if (args.length() == 0) { out.print("Uso: SMS <texto>\n"); return; }
  if (!modemIsIdle()) { out.print("Módem ocupado, reintentar\n"); return; }
  out.printf("Enviando SMS a %s: %s\n", SMS_DESTINATION, args.c_str());
  bool ok = modemSendSms(SMS_DESTINATION, args);
  out.print(ok ? "SMS enviado OK\n" : "Falló el envío del SMS\n");
}

// =====================================================================
//  Tabla de comandos y despacho
// =====================================================================
struct CmdDef { const char *name; CmdLevel level; CmdFn fn; };

static const CmdDef CMDS[] = {
  { "AYUDA",     CMD_ANY,     cmdAyuda },
  { "HELP",      CMD_ANY,     cmdAyuda },
  { "?",         CMD_ANY,     cmdAyuda },
  { "ESTADO",    CMD_ANY,     cmdEstado },
  { "STATUS",    CMD_ANY,     cmdEstado },
  { "ENTRADAS",  CMD_ANY,     cmdEntradas },
  { "SALIDAS",   CMD_ANY,     cmdSalidas },
  { "ENTRADA",   CMD_ANY,     cmdEntrada },
  { "GPS",       CMD_ANY,     cmdGps },
  { "HORA",      CMD_ANY,     cmdHora },
  { "LOG",       CMD_ANY,     cmdLog },
  { "SD",        CMD_ANY,     cmdSd },
  { "ETH",       CMD_ANY,     cmdEth },
  { "INTERNET",  CMD_ANY,     cmdInternet },
  { "RED",       CMD_ANY,     cmdEth },
  { "WIFI",      CMD_ANY,     cmdWifi },
  { "MQTT",      CMD_ANY,     cmdMqtt },
  { "AP",        CMD_ANY,     cmdAp },
  { "EQUIPO",    CMD_ANY,     cmdEquipo },
  { "INFO",      CMD_ANY,     cmdEquipo },
  { "TELEALARMA",CMD_ANY,     cmdTelealarma },
  { "AVISOS",    CMD_ANY,     cmdAvisos },
  { "ETHERNET",  CMD_ANY,     cmdEthernet },
  { "DATOS",     CMD_ANY,     cmdDatos },
  { "FABRICA",   CMD_ADMIN,   cmdFabrica },
  { "FáBRICA",   CMD_ADMIN,   cmdFabrica },     // "Fábrica": toUpperCase no cambia la á
  { "SALIDA",    CMD_ADMIN,   cmdSalida },
  { "OUT",       CMD_ADMIN,   cmdSalida },
  { "LOGDEL",    CMD_ADMIN,   cmdLogDel },
  { "REINICIAR", CMD_ADMIN,   cmdReiniciar },
  { "RESTART",   CMD_ADMIN,   cmdReiniciar },
  { "NUM",       CMD_ADMIN,   cmdNum },
  { "ENT",       CMD_ADMIN,   cmdEnt },
  { "ANA",       CMD_ADMIN,   cmdAna },
  { "REGLA",     CMD_ADMIN,   cmdRegla },
  { "REGLAS",    CMD_ADMIN,   cmdRegla },
  { "TEL",       CMD_ADMIN,   cmdTel },
  { "VOZ",       CMD_ADMIN,   cmdVoz },
  { "CFG",       CMD_ANY,     cmdCfg },
  { "IO",        CMD_CONSOLE, cmdIo },
  { "EVENTO",    CMD_CONSOLE, cmdEvento },
  { "ERROR",     CMD_CONSOLE, cmdError },
  { "SMS",       CMD_CONSOLE, cmdSmsSend },
  { "PROBAR",    CMD_CONSOLE, cmdProbar },
  { "TEST",      CMD_CONSOLE, cmdProbar },
  { "VOZTEST",   CMD_CONSOLE, cmdVozTest },
};

static bool levelOk(CmdLevel level, const CmdContext &ctx, Print &out) {
  if (ctx.source == CMD_FROM_CONSOLE) return true;
  switch (level) {
    case CMD_ANY:     return ctx.source == CMD_FROM_MQTT || ctx.source == CMD_FROM_WEB || ctx.role != PHONE_NONE;
    case CMD_ADMIN:   return needAdmin(ctx, out);
    case CMD_CONSOLE: return consoleOnly(ctx, out);
  }
  return false;
}

bool cmdExecute(const String &lineIn, Print &out, const CmdContext &ctx) {
  String line = lineIn;
  line.trim();
  if (line.length() == 0) return true;

  // Comando AT crudo al modem: solo por consola (por SMS o MQTT podria reconfigurar el modem)
  if (upper(line).startsWith("AT")) {
    if (consoleOnly(ctx, out)) modemSendRawAT(line);
    return true;
  }

  String args;
  String name = upper(firstToken(line, args));
  for (size_t i = 0; i < sizeof(CMDS) / sizeof(CMDS[0]); i++) {
    if (name == CMDS[i].name) {
      if (!levelOk(CMDS[i].level, ctx, out)) return true;      // ya explico el motivo
      CMDS[i].fn(args, out, ctx);
      return true;
    }
  }
  out.printf("Comando desconocido: %s\nEnviar Ayuda para ver la lista\n", name.substring(0, 20).c_str());
  return false;
}
