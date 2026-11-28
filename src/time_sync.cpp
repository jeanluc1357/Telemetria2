#include "time_sync.h"
#include "config.h"
#include "gps.h"
#include "modem.h"
#include "ethernet_w5500.h"
#include <sys/time.h>
#include <Network.h>

#define MIN_VALID_EPOCH 1704067200LL      // 2024-01-01: cualquier hora anterior se considera invalida
#define MAX_VALID_EPOCH 4102444800LL      // 2100-01-01

static TimeSyncEventFn _evFn = nullptr;
void timeSyncSetEventHandler(TimeSyncEventFn fn) { _evFn = fn; }

static void emit(const String &event, const String &detail, bool isError) {
  if (_evFn) _evFn(event, detail, isError);
}

// ---------- Estado ----------
static TimeSource lastSource = TIME_SRC_NONE;
static bool       everSynced = false;        // hubo al menos una sincronizacion desde el arranque
static uint32_t   lastSyncMs = 0;
static bool       started = false;           // ya se hizo la primera ronda
static bool       forceNow = false;
static uint32_t   nextTryMs = 0;
static uint32_t   retryMs = TIMESYNC_RETRY_MIN_MS;
static bool       failReported = false;

const char *timeSourceName(TimeSource s) {
  switch (s) {
    case TIME_SRC_GPS:  return "GPS";
    case TIME_SRC_NTP:  return "NTP";
    case TIME_SRC_CELL: return "red celular";
    case TIME_SRC_MODEM_NTP: return "NTP (módem)";
    default:            return "ninguna";
  }
}

static bool validEpoch(int64_t e) { return e >= MIN_VALID_EPOCH && e < MAX_VALID_EPOCH; }

bool timeSyncFirstRoundDone() { return started; }

bool timeSyncIsValid() { return validEpoch((int64_t)time(nullptr)); }

void timeSyncBegin(const char *posixTz) {
  setenv("TZ", posixTz, 1);
  tzset();
}

// ---------- Metodos ----------
// Cada uno devuelve true y completa sec/usec (UTC) si obtuvo una hora valida; si no, 'why' dice el motivo.

static bool tryGps(int64_t &sec, uint32_t &usec, String &why) {
  GpsTime t;
  if (!gpsGetTime(t)) { why = "sin fix"; return false; }
  int64_t e = (int64_t)gpsTimeToEpoch(t, 0);
  if (!validEpoch(e)) { why = "hora no válida"; return false; }
  sec = e;
  usec = 0;                                  // el GPS entrega segundos enteros
  return true;
}

static bool tryNtp(int64_t &sec, uint32_t &usec, String &why) {
  if (!Network.isOnline()) { why = "sin red IP (Ethernet / WiFi)"; return false; }
  static const char *const servers[] = TIMESYNC_NTP_SERVERS;
  static size_t start = 0;                         // servidor por el que arranca la ronda (rota si fallan)
  const size_t n = sizeof(servers) / sizeof(servers[0]);
  const size_t tries = n < (size_t)TIMESYNC_NTP_MAX_TRIES ? n : (size_t)TIMESYNC_NTP_MAX_TRIES;
  for (size_t k = 0; k < tries; k++) {
    size_t idx = (start + k) % n;
    time_t s;
    uint32_t u;
    if (w5500NtpGetTime(servers[idx], s, u) && validEpoch((int64_t)s)) {
      sec = (int64_t)s;
      usec = u;
      start = idx;                                 // el que funciona se mantiene primero
      return true;
    }
  }
  start = (start + tries) % n;                     // la proxima ronda prueba otros servidores
  why = "ningún servidor NTP respondió (firewall?)";
  return false;
}

// "aa/mm/dd,hh:mm:ss+zz" (zz en cuartos de hora, es la hora LOCAL de la red) -> epoch UTC.
// assumeUtc: el reloj del modem esta en UTC (lo dejo AT+CNTP con zona 0): se ignora el sufijo de zona.
static bool parseCclk(const String &raw, int64_t &utc, bool assumeUtc) {
  int yy, mo, dd, hh, mi, ss, tzq = 0;
  char sign = '+';
  int n = sscanf(raw.c_str(), "%d/%d/%d,%d:%d:%d%c%d", &yy, &mo, &dd, &hh, &mi, &ss, &sign, &tzq);
  if (n < 6) return false;
  if (n < 8) { sign = '+'; tzq = 0; }
  if (yy < 0 || yy > 99 || mo < 1 || mo > 12 || dd < 1 || dd > 31 ||
      hh < 0 || hh > 23 || mi < 0 || mi > 59 || ss < 0 || ss > 60) return false;
  if (yy >= 70) return false;        // 70..99 se lee como 1970..1999: el modem arranca en "70/01/01" si no tiene hora

  GpsTime g;
  g.year = 2000 + yy; g.month = mo; g.day = dd; g.hour = hh; g.minute = mi; g.second = ss;
  int64_t local = (int64_t)gpsTimeToEpoch(g, 0);                 // la hora local, leida como si fuera UTC
  int64_t offset = assumeUtc ? 0 : (sign == '-' ? -1 : 1) * (int64_t)tzq * 900;  // desfase de la red respecto de UTC
  utc = local - offset;
  return validEpoch(utc);
}

static bool tryCell(int64_t &sec, uint32_t &usec, String &why) {
  if (!modemIsReady()) { why = "módem no listo"; return false; }
  String raw;
  if (!modemGetNetworkTime(raw)) { why = "el módem no entregó la hora"; return false; }
  int64_t utc;
  if (!parseCclk(raw, utc, false)) { why = "la red no informó una hora válida (" + raw + ")"; return false; }
  sec = utc;
  usec = 0;
  return true;
}

// NTP por los datos moviles del modem: AT+CNTP="servidor",zona -> AT+CNTP -> "+CNTP: codigo" -> AT+CCLK?
// No usa la red Ethernet, asi que no depende de su firewall.
static bool tryModemNtp(int64_t &sec, uint32_t &usec, String &why) {
  if (!modemIsReady()) { why = "módem no listo"; return false; }
  static const char *const servers[] = TIMESYNC_MODEM_NTP_SERVERS;
  static size_t start = 0;                         // servidor por el que arranca la ronda (rota si fallan)
  const size_t n = sizeof(servers) / sizeof(servers[0]);
  const size_t tries = n < (size_t)TIMESYNC_MODEM_NTP_MAX_TRIES ? n : (size_t)TIMESYNC_MODEM_NTP_MAX_TRIES;

  for (size_t k = 0; k < tries; k++) {
    size_t idx = (start + k) % n;
    int code;
    String raw;
    bool got = modemNtpSync(String(servers[idx]), TIMESYNC_CNTP_TZ_QUARTERS, TIMESYNC_MODEM_NTP_TIMEOUT_MS, code, raw);
    Serial.printf("[hora] NTP (módem) %s: %s | CNTP=%d | CCLK=%s\n", servers[idx],
                  got ? "respondió" : "sin respuesta", got ? code : -1, raw.c_str());
    if (!got || code != TIMESYNC_CNTP_OK_CODE) continue;

    int64_t utc;
    if (TIMESYNC_CNTP_TZ_QUARTERS == 0 && parseCclk(raw, utc, true)) {
      sec = utc;
      usec = 0;
      start = idx;                                 // el que funciona se mantiene primero
      return true;
    }
    // Con una zona distinta de 0 el reloj del modem quedo en hora local: se interpreta con el sufijo de zona
    if (TIMESYNC_CNTP_TZ_QUARTERS != 0 && parseCclk(raw, utc, false)) {
      sec = utc;
      usec = 0;
      start = idx;
      return true;
    }
  }
  start = (start + tries) % n;                     // la proxima ronda prueba otros servidores
  why = "ningún servidor respondió por datos móviles";
  return false;
}

// Prueba los metodos en el orden de TIMESYNC_ORDER hasta que uno funcione
static TimeSource runRound(int64_t &sec, uint32_t &usec) {
  for (const char *o = TIMESYNC_ORDER; *o; o++) {
    TimeSource src;
    bool ok;
    String why;
    switch (*o) {
      case 'M': case 'm': src = TIME_SRC_MODEM_NTP; ok = tryModemNtp(sec, usec, why); break;
      case 'G': case 'g': src = TIME_SRC_GPS;  ok = tryGps(sec, usec, why);  break;
      case 'N': case 'n': src = TIME_SRC_NTP;  ok = tryNtp(sec, usec, why);  break;
      case 'C': case 'c': src = TIME_SRC_CELL; ok = tryCell(sec, usec, why); break;
      default: continue;
    }
    if (ok) return src;
    Serial.printf("[hora] %s: %s\n", timeSourceName(src), why.c_str());
  }
  return TIME_SRC_NONE;
}

static void applyTime(int64_t sec, uint32_t usec, TimeSource src) {
  int64_t before = (int64_t)time(nullptr);
  bool hadValid = validEpoch(before);

  struct timeval tv;
  tv.tv_sec = (time_t)sec;
  tv.tv_usec = (suseconds_t)usec;
  settimeofday(&tv, nullptr);

  bool first = !everSynced;
  everSynced = true;
  lastSource = src;
  lastSyncMs = millis();

  String detail = String("fuente=") + timeSourceName(src);
  if (first) {
    // Los eventos anteriores a esta sincronizacion quedaron con "T+Ns" (segundos desde el arranque):
    // esta marca dice a que fecha y hora real corresponde T+0s.
    time_t t0 = (time_t)(sec - (int64_t)(millis() / 1000));
    struct tm bt;
    localtime_r(&t0, &bt);
    char bbuf[24];
    strftime(bbuf, sizeof(bbuf), "%Y-%m-%d %H:%M:%S", &bt);
    detail += String(" | T+0s = ") + bbuf;
  }
  if (hadValid) {
    char buf[24];
    snprintf(buf, sizeof(buf), " ajuste=%+lds", (long)(sec - before));   // cuanto se corrigio el reloj
    detail += buf;
  }
  emit(first ? "HORA_SINCRONIZADA" : "HORA_RESINCRONIZADA", detail, false);
}

// ---------- Tarea periodica ----------
static int64_t lastAdjustS = 0;          // cuanto corrigio el reloj la ultima sincronizacion
static bool    lastAdjustValid = false;

// Hace una ronda completa ahora (bloqueante) y actualiza el calendario de la proxima. true si sincronizo.
static bool doRound(TimeSource &srcOut) {
  started = true;
  forceNow = false;

  int64_t sec = 0;
  uint32_t usec = 0;
  TimeSource src = runRound(sec, usec);
  srcOut = src;

  if (src != TIME_SRC_NONE) {
    int64_t before = (int64_t)time(nullptr);
    lastAdjustValid = validEpoch(before);
    lastAdjustS = sec - before;
    applyTime(sec, usec, src);
    retryMs = TIMESYNC_RETRY_MIN_MS;
    nextTryMs = millis() + TIMESYNC_PERIOD_MS;
    failReported = false;
    return true;
  }

  // Fallaron todos los metodos: reintentar cada vez mas espaciado
  uint32_t now = millis();
  nextTryMs = now + retryMs;
  retryMs = (retryMs >= TIMESYNC_RETRY_MAX_MS / 2) ? TIMESYNC_RETRY_MAX_MS : retryMs * 2;

  uint32_t late  = everSynced ? (now - lastSyncMs) : now;                       // tiempo sin sincronizar
  uint32_t limit = (everSynced ? TIMESYNC_PERIOD_MS : 0) + TIMESYNC_ALERT_AFTER_MS;
  if (!failReported && late >= limit) {
    failReported = true;
    emit("HORA_SIN_SINCRONIZAR",
         String("no se pudo obtener la hora por ") + TIMESYNC_ORDER + " (NTP módem=M, GPS=G, NTP Ethernet/WiFi=N, red celular=C)", true);
  }
  return false;
}

void timeSyncTask(bool portIdle) {
  uint32_t now = millis();
  if (started && !forceNow && (int32_t)(now - nextTryMs) < 0) return;   // todavia no toca
  if (!portIdle) return;                       // modem ocupado: se reintenta en la proxima vuelta
  TimeSource src;
  doRound(src);
}

// Comando "Hora Sync": sincroniza en el acto y dice como salio (la respuesta va por SMS o consola)
bool timeSyncRunNow(String &summary) {
  if (!modemIsIdle()) { summary = "Módem ocupado, reintentar en unos segundos"; return false; }
  TimeSource src;
  if (doRound(src)) {
    time_t now = time(nullptr);
    struct tm tmv;
    localtime_r(&now, &tmv);
    char buf[24];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    summary = String("Hora sincronizada por ") + timeSourceName(src) + ": " + buf;
    if (lastAdjustValid) {
      char adj[40];
      snprintf(adj, sizeof(adj), "\nAjuste: %+lds", (long)lastAdjustS);
      summary += adj;
    }
    return true;
  }
  uint32_t waitS = (uint32_t)(nextTryMs - millis()) / 1000;
  char buf[96];
  if (waitS >= 120) snprintf(buf, sizeof(buf), "No se pudo sincronizar la hora. Se sigue intentando: próximo intento en %lu min", (unsigned long)((waitS + 30) / 60));
  else              snprintf(buf, sizeof(buf), "No se pudo sincronizar la hora. Se sigue intentando: próximo intento en %lu s", (unsigned long)waitS);
  summary = buf;
  return false;
}

void timeSyncNow() { forceNow = true; }

TimeSource timeSyncLastSource() { return lastSource; }

uint32_t timeSyncAgeSeconds() {
  return everSynced ? (millis() - lastSyncMs) / 1000 : 0xFFFFFFFFUL;
}

void timeSyncPrintStatus(Print &out) {
  time_t now = time(nullptr);
  if (timeSyncIsValid()) {
    struct tm tmv;
    localtime_r(&now, &tmv);
    char buf[24];
    strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
    out.printf("Hora local: %s\n", buf);
  } else {
    out.println("Hora local: SIN FECHA VÁLIDA (sin sincronizar)");
  }

  if (everSynced) {
    uint32_t age = timeSyncAgeSeconds();
    out.printf("Última sincronización: %s, hace %lu min\n", timeSourceName(lastSource), (unsigned long)(age / 60));
  } else {
    out.println("Última sincronización: ninguna desde el arranque");
  }

  int32_t wait = started ? (int32_t)(nextTryMs - millis()) / 1000 : 0;
  out.printf("Orden de métodos: %s | próximo intento en %ld s\n", TIMESYNC_ORDER, (long)(wait > 0 ? wait : 0));
}
