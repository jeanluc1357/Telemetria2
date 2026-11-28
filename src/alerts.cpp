#include "alerts.h"
#include <esp_system.h>
#include "config.h"
#include "modem.h"
#include "sd_log.h"
#include "sms_pdu.h"
#include "device_info.h"

// ---------- Cola de errores pendientes ----------
struct AlertItem {
  String   msg;   // mensaje limpio (sirve para detectar repetidos)
  uint32_t ms;    // millis() del momento del error: la fecha se arma al enviar (ver fullOf)
  bool     notice; // true = aviso informativo (cambio de una entrada): sin filtro de repetidos y con envio mas rapido
  String   dest;   // "" = destino por defecto (_dest); si no, numero especifico (ruteo por telefono)
};

static AlertItem pending[ALERT_QUEUE_MAX];
static int       pendingCount = 0;

// Errores enviados hace poco (para no repetirlos)
struct RecentItem { String msg; uint32_t ms; bool used; };
static RecentItem recent[ALERT_QUEUE_MAX];

static String   _dest;
static uint32_t lastSendMs = 0;
static bool     haveSent   = false;

// ---------- Memoria RTC: sobrevive a ESP.restart() ----------
#define RTC_MAGIC 0xA1E27001UL
static RTC_NOINIT_ATTR uint32_t rtcMagic;
static RTC_NOINIT_ATTR char     rtcPending[ALERT_MAX_SMS_CHARS + 1];
#define RTC_REASON_MAGIC 0xB007C0DEUL
static RTC_NOINIT_ATTR uint32_t rtcReasonMagic;
static RTC_NOINIT_ATTR char     rtcReason[64];
// Reinicios seguidos sin llegar a funcionar ALERT_BOOT_STABLE_MS: si el equipo entra en un ciclo de reinicios
// (por ejemplo una caida de tension cada vez que el modem transmite) no debe mandar un SMS en cada vuelta.
#define RTC_BOOT_MAGIC 0xB0075EEDUL
static RTC_NOINIT_ATTR uint32_t rtcBootMagic;
static RTC_NOINIT_ATTR uint32_t rtcBootCount;
#ifndef ALERT_BOOT_MAX_NOTICES
#define ALERT_BOOT_MAX_NOTICES 3            // reinicios seguidos que se avisan por SMS; los siguientes solo van al log
#endif
#ifndef ALERT_BOOT_STABLE_MS
#define ALERT_BOOT_STABLE_MS   600000UL     // funcionando este tiempo (10 min) el equipo se considera estable de nuevo
#endif

// El texto viaja en UTF-8: la ñ y los acentos se conservan (sms_pdu elige GSM 7 bits o UCS2 al enviar).
// Solo se quitan saltos de línea y caracteres de control, para que cada alerta sea una sola línea.
static String cleanText(const String &s) {
  String out;
  out.reserve(s.length());
  for (size_t i = 0; i < s.length(); i++) {
    unsigned char c = (unsigned char)s[i];
    if (c < 32 || c == 127) out += ' ';      // CR, LF, tabulaciones y otros de control
    else out += (char)c;                      // ASCII y bytes UTF-8 (>=128) se dejan como están
  }
  return out;
}

// "[fecha hora] mensaje". La fecha se calcula al enviar: si el reloj se sincronizo despues del error,
// sale con la fecha y hora reales del error y no con "T+Ns".
static String fullOf(const AlertItem &it) {
  return "[" + sdLogTimeAtMs(it.ms) + "] " + it.msg;
}

static bool wasSentRecently(const String &msg) {
  for (int i = 0; i < ALERT_QUEUE_MAX; i++) {
    if (recent[i].used && recent[i].msg == msg && millis() - recent[i].ms < ALERT_DEDUP_MS) return true;
  }
  return false;
}

static void markSent(const String &msg) {
  // Usa un lugar libre; si no hay, reemplaza el registro de mayor antiguedad
  int slot = 0;
  uint32_t maxAge = 0;
  for (int i = 0; i < ALERT_QUEUE_MAX; i++) {
    if (!recent[i].used) { slot = i; break; }
    uint32_t age = millis() - recent[i].ms;
    if (age > maxAge) { maxAge = age; slot = i; }
  }
  recent[slot].msg  = msg;
  recent[slot].ms   = millis();
  recent[slot].used = true;
}

static void enqueue(const String &rawMsg, bool notice = false, const String &dest = String()) {
  String msg = cleanText(rawMsg);
  if (!notice) {
    if (wasSentRecently(msg)) return;
    for (int i = 0; i < pendingCount; i++) {
      if (pending[i].msg == msg && !pending[i].notice) return;   // ya esta en la cola
    }
  }
  if (pendingCount >= ALERT_QUEUE_MAX) {               // cola llena: descartar el mas viejo
    for (int i = 1; i < pendingCount; i++) pending[i - 1] = pending[i];
    pendingCount--;
  }
  pending[pendingCount].msg    = msg;
  pending[pendingCount].ms     = millis();
  pending[pendingCount].notice = notice;
  pending[pendingCount].dest   = dest;
  pendingCount++;
}

static bool anyNoticePending() {
  for (int i = 0; i < pendingCount; i++) if (pending[i].notice) return true;
  return false;
}

// Arma el texto del SMS con los errores que entren y envia. Devuelve true si se envio.
static bool sendPending() {
  if (pendingCount == 0) return false;

  // Un SMS lleva solo errores ("ALERTA:") o solo avisos ("AVISO:"), y un solo destino: los avisos de entradas
  // salen primero (no esperan detras de una tanda de errores). El destino de la tanda es el del primer pendiente
  // de ese tipo; los de otro destino viajan en los proximos SMS (ruteo de alarmas por telefono).
  bool kindNotice = anyNoticePending();
  String dest = _dest;
  for (int i = 0; i < pendingCount; i++) {
    if (pending[i].notice == kindNotice) { dest = pending[i].dest.length() ? pending[i].dest : _dest; break; }
  }
  if (dest.length() == 0) return false;

  String text = kindNotice ? "AVISO: " : "ALERTA: ";
  int idx[ALERT_QUEUE_MAX];
  int used = 0;
  for (int i = 0; i < pendingCount; i++) {
    if (pending[i].notice != kindNotice) continue;
    String eff = pending[i].dest.length() ? pending[i].dest : _dest;
    if (eff != dest) continue;                          // esta tanda es de un unico destino
    String add = (used ? " | " : "") + fullOf(pending[i]);
    if (text.length() + add.length() > ALERT_MAX_SMS_CHARS) {
      if (used > 0) break;                              // el resto va en el proximo SMS
      add = smsUtf8Truncate(add, ALERT_MAX_SMS_CHARS - text.length());   // sin cortar un carácter a la mitad
    }
    text += add;
    idx[used++] = i;
  }

  bool ok = modemSendSms(dest, text);
  lastSendMs = millis();
  haveSent = true;

  if (ok) {
    if (!kindNotice) for (int k = 0; k < used; k++) markSent(pending[idx[k]].msg);
    // se quitan de la cola los enviados (idx esta en orden creciente)
    int w = 0, k = 0;
    for (int i = 0; i < pendingCount; i++) {
      if (k < used && idx[k] == i) { k++; continue; }
      pending[w++] = pending[i];
    }
    pendingCount = w;
  }
  return ok;
}

// Guarda los errores pendientes en memoria RTC para enviarlos tras el reinicio
// El error fatal (fatalClean) se guarda PRIMERO y, si no entra completo, se trunca:
// es el motivo del reinicio y el que mas importa conservar.
static void savePendingToRtc(const String &fatalClean) {
  const int budget = ALERT_MAX_SMS_CHARS - 20;     // deja lugar al prefijo "Reinicio previo: "
  String joined;

  for (int i = 0; i < pendingCount; i++) {
    if (pending[i].msg == fatalClean) {
      joined = fullOf(pending[i]);
      if ((int)joined.length() > budget) joined = smsUtf8Truncate(joined, budget);
      break;
    }
  }
  for (int i = 0; i < pendingCount; i++) {
    if (pending[i].msg == fatalClean) continue;    // ya esta al principio
    String add = (joined.length() ? " | " : "") + fullOf(pending[i]);
    if ((int)(joined.length() + add.length()) > budget) break;
    joined += add;
  }
  if (joined.length() == 0) return;

  memset(rtcPending, 0, sizeof(rtcPending));
  joined.toCharArray(rtcPending, sizeof(rtcPending));
  rtcMagic = RTC_MAGIC;
}

// Motivo del arranque en español, segun el hardware (esp_reset_reason)
static const char *resetReasonText(esp_reset_reason_t r) {
  switch (r) {
    case ESP_RST_POWERON:   return "encendido";
    case ESP_RST_EXT:       return "reset externo (pulsador o pin EN)";
    case ESP_RST_SW:        return "reinicio por software";
    case ESP_RST_PANIC:     return "falla del programa (panic)";
    case ESP_RST_INT_WDT:   return "watchdog de interrupciones (programa colgado)";
    case ESP_RST_TASK_WDT:  return "watchdog de tarea (programa colgado)";
    case ESP_RST_WDT:       return "watchdog (programa colgado)";
    case ESP_RST_DEEPSLEEP: return "salida de sueño profundo";
    case ESP_RST_BROWNOUT:  return "tensión de alimentación baja (brownout)";
    case ESP_RST_SDIO:      return "reset por SDIO";
    default:                return "desconocido";
  }
}

void alertsSetRestartReason(const char *reason) {
  memset(rtcReason, 0, sizeof(rtcReason));
  strncpy(rtcReason, reason ? reason : "", sizeof(rtcReason) - 1);
  rtcReasonMagic = RTC_REASON_MAGIC;
  // Los avisos que todavia no se enviaron no deben perderse con el reinicio: quedan en memoria RTC y salen
  // al arrancar como "Reinicio previo: ...". (alertFatal ya los guardo antes: no se pisan.)
  if (rtcMagic != RTC_MAGIC && pendingCount > 0) savePendingToRtc("");
}

// ---------- API ----------
void alertsSetDestination(const String &destination) {
  if (destination.length()) _dest = destination;   // vacio = se mantiene el destino actual
}

void alertsBegin(const String &destination) {
  _dest = destination;

  // Motivo del arranque: si fue un reinicio pedido por nosotros se usa el texto anotado antes;
  // en otro caso (corte de luz, panic, watchdog, brownout...) lo informa el hardware.
  {
    esp_reset_reason_t rr = esp_reset_reason();
    String reason;
    if (rr == ESP_RST_SW && rtcReasonMagic == RTC_REASON_MAGIC) {
      rtcReason[sizeof(rtcReason) - 1] = 0;
      reason = String(rtcReason);
    } else {
      reason = resetReasonText(rr);
    }
    rtcReasonMagic = 0;

    // Contador de reinicios seguidos (vuelve a 0 al encender o tras ALERT_BOOT_STABLE_MS funcionando)
    if (rtcBootMagic != RTC_BOOT_MAGIC || rr == ESP_RST_POWERON) { rtcBootMagic = RTC_BOOT_MAGIC; rtcBootCount = 0; }
    rtcBootCount++;
    String detail = "motivo: " + reason;
    if (rtcBootCount > 1) detail += " | reinicio seguido nro. " + String((unsigned long)rtcBootCount);
    sdLogEvent("ARRANQUE", detail);
    if (rtcBootCount <= ALERT_BOOT_MAX_NOTICES) {
      alertNotice("Equipo iniciado. Motivo: " + reason);
    } else if (rtcBootCount == ALERT_BOOT_MAX_NOTICES + 1) {
      alertNotice("Equipo iniciado. Motivo: " + reason + ". Reinicios repetidos: no se avisan los siguientes hasta que funcione " +
                  String((unsigned long)(ALERT_BOOT_STABLE_MS / 60000UL)) + " min seguidos");
    }
  }

  // ¿Quedo un error pendiente de antes del reinicio?
  if (rtcMagic == RTC_MAGIC) {
    rtcPending[sizeof(rtcPending) - 1] = 0;
    String prev(rtcPending);
    rtcMagic = 0;
    if (prev.length() > 0) {
      sdLogEvent("REINICIO_PREVIO", prev);
      enqueue("Reinicio previo: " + prev);
    }
  }
}

void alertError(const String &msg) {
  sdLogEvent("ERROR", msg);                 // siempre queda en el log
  if (!devSysNotices()) return;             // avisos del sistema deshabilitados: no se manda por SMS
  enqueue(msg);
}

void alertNotice(const String &msg) {
  if (!devSysNotices()) return;             // avisos del sistema deshabilitados: no se manda por SMS
  enqueue(msg, true);
}

void alertNoticeTo(const String &dest, const String &msg) {
  if (dest.length() == 0) { enqueue(msg, true); return; }   // sin numero: al destino por defecto
  enqueue(msg, true, dest);
}

void alertFatal(const String &msg) {
  Serial.printf("\nERROR FATAL: %s\n", msg.c_str());
  sdLogEvent("ERROR_FATAL", msg);
  enqueue(msg);

  // Si el modem esta operativo, intentar avisar ya mismo (bloqueante)
  if (modemIsReady()) sendPending();

  // Lo que no se pudo enviar queda guardado para despues del reinicio
  if (pendingCount > 0) savePendingToRtc(cleanText(msg));

  Serial.printf("Reiniciando en %d s...\n", RESTART_WAIT_SEC);
  delay(RESTART_WAIT_SEC * 1000UL);
  alertsSetRestartReason("error fatal");
  ESP.restart();
}

void alertsProcess() {
  static bool stable = false;
  if (!stable && millis() >= ALERT_BOOT_STABLE_MS) { stable = true; rtcBootCount = 0; }   // ya no es un ciclo de reinicios
  if (pendingCount == 0) return;
  if (!modemIsReady() || !modemIsIdle()) return;
  uint32_t minGap = anyNoticePending() ? ALERT_NOTICE_INTERVAL_MS : ALERT_MIN_INTERVAL_MS;
  if (haveSent && millis() - lastSendMs < minGap) return;
  sendPending();
}
