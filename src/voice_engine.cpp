#include "voice_engine.h"
#include "modem.h"
#include "sd_log.h"
#include "cfg_store.h"
#include "alerts.h"
#include <time.h>

// ---------- Parametros (se pueden redefinir en config.h) ----------
#ifndef VOICE_RING_MS
#define VOICE_RING_MS       30000UL   // cuanto esperar a que atiendan
#endif
#ifndef VOICE_PREPLAY_MS
#define VOICE_PREPLAY_MS     1000UL   // pausa tras atender antes de reproducir (corta: que lo escuchen cuanto antes)
#endif
#ifndef VOICE_PLAY_MAX_MS
#define VOICE_PLAY_MAX_MS   12000UL   // tope de reproduccion si no llega "audio play stop"
#endif
#ifndef VOICE_POSTPLAY_MS
#define VOICE_POSTPLAY_MS    1200UL   // tras el audio antes de colgar
#endif
#ifndef VOICE_ACK_MS
#define VOICE_ACK_MS         6000UL   // ventana para que marquen la tecla de confirmacion
#endif
#ifndef VOICE_GAP_MS
#define VOICE_GAP_MS         4000UL   // entre una llamada y la siguiente: un respiro para que el modem vuelva a LTE
                                      // (los cuelgues por CSFB seguidos eran por energia: se resolvieron con la bateria)
#endif
#ifndef VOICE_ATTEMPTS
#define VOICE_ATTEMPTS           2    // intentos por numero si no atienden / ocupado
#endif
#ifndef VOICE_QUEUE_LEN
#define VOICE_QUEUE_LEN          6    // trabajos encolados a la vez
#endif
#ifndef VOICE_DESTS_MAX
#define VOICE_DESTS_MAX          8    // telefonos por trabajo
#endif
#ifndef VOICE_AUDIO_DIR
#define VOICE_AUDIO_DIR     "/audio"  // carpeta de los audios en la SD
#endif
#ifndef VOICE_AUDIO_MAX_BYTES
#define VOICE_AUDIO_MAX_BYTES  (262144UL)   // 256 KB tope por audio
#endif

// ---------- Cola de trabajos ----------
struct VoiceJob {
  String  sdFile;                       // ruta SD ya resuelta (ej "/audio/ent1_in.wav")
  String  label;                        // para el log
  String  smsText;                      // texto de la alarma, para el respaldo por SMS
  String  dests[VOICE_DESTS_MAX];       // numeros a llamar
  bool    fbElig[VOICE_DESTS_MAX];      // true = elegible para SMS de respaldo (telefono "audio" sin "sms")
  uint8_t nDest = 0;
};

static VoiceJob q[VOICE_QUEUE_LEN];
static uint8_t  qHead = 0, qTail = 0, qCount = 0;

// ---------- Maquina de estados de la campaña ----------
enum VState { VS_IDLE, VS_UPLOAD, VS_DIAL, VS_RING, VS_PREPLAY, VS_PLAY, VS_WAITACK, VS_POSTPLAY, VS_HANGUP, VS_GAP };
static VState   vs = VS_IDLE;
static VoiceJob cur;                     // trabajo en curso
static uint8_t  curDest = 0;             // indice del destino actual
static uint8_t  curAttempt = 0;          // intento del destino actual
static uint8_t  curReplays = 0;          // repeticiones de audio que quedan (acuse DTMF)
static uint32_t curPlayMs = 0;           // duracion estimada del audio en curso (ms)
static uint32_t vsT0 = 0;                // marca de tiempo del estado actual
static String   g_modemFile = "";        // archivo SD actualmente subido al modem ("" = ninguno)
static String   g_modemPath = "";        // ruta en el modem del archivo subido (ej "C:/sirena.wav")

// ---------- Utilidades ----------
static String resolveSdPath(const String &f) {
  String s = f; s.trim();
  if (s.length() == 0) return s;
  if (s[0] == '/') return s;
  return String(VOICE_AUDIO_DIR) + "/" + s;
}

static String baseName(const String &path) {
  int s = path.lastIndexOf('/');
  return (s >= 0) ? path.substring(s + 1) : path;
}

// Duracion estimada del audio (ms) a partir del tamaño del WAV: 8 kHz, 16 bits, mono = 16 bytes/ms.
// Asi no dependemos de un URC de "fin de reproduccion" que el modem puede no mandar.
static uint32_t estimatePlayMs(const String &sdPath) {
  size_t sz = sdFileSize(sdPath.c_str());
  if (sz <= 44) return 3000;                         // sin datos utiles: un default razonable
  uint32_t ms = (uint32_t)((sz - 44) / 16);          // 16 bytes por ms (cabecera WAV ~44 B)
  if (ms < 800) ms = 800;
  if (ms > VOICE_PLAY_MAX_MS) ms = VOICE_PLAY_MAX_MS;
  return ms + 500;                                   // margen para que no corte la ultima palabra
}

static bool csvHas(const String &csv, const String &num) {
  return ("," + csv + ",").indexOf("," + num + ",") >= 0;
}

static bool inQuietHours() {
  const VozCfg &v = cfgVoz();
  if (v.silDesde < 0 || v.silHasta < 0 || v.silDesde == v.silHasta) return false;
  if (!sdLogIsTimeSynced()) return false;              // sin hora confiable, mejor no suprimir alarmas
  time_t now = time(nullptr);
  struct tm t; localtime_r(&now, &t);
  int h = t.tm_hour;
  if (v.silDesde < v.silHasta) return (h >= v.silDesde && h < v.silHasta);
  return (h >= v.silDesde || h < v.silHasta);          // cruza la medianoche
}

// (anti-rebote movido a alarm_engine: estabilizacion por alarma, no por campaña de voz)

// Sube el audio de la SD al modem (bloqueante unos segundos). Cachea: si ya esta subido ese archivo, no re-sube.
// El nombre en el modem conserva el del archivo (asi la extension .wav/.amr queda correcta para CCMXPLAY).
static bool ensureUploaded(const String &sdPath) {
  if (g_modemFile == sdPath && g_modemPath.length()) return true;   // ya esta en el modem
  size_t sz = sdFileSize(sdPath.c_str());
  if (sz == 0) { sdLogEvent("VOZ_FALLO", "audio vacio o ausente: " + sdPath); return false; }
  if (sz > VOICE_AUDIO_MAX_BYTES) { sdLogEvent("VOZ_FALLO", "audio demasiado grande: " + sdPath); return false; }
  String modemPath = "C:/" + baseName(sdPath);
  uint8_t *buf = (uint8_t *)malloc(sz);
  if (!buf) { sdLogEvent("VOZ_FALLO", "sin memoria para el audio (" + String((unsigned)sz) + " B)"); return false; }
  size_t n = sdReadBytes(sdPath.c_str(), buf, sz);
  bool ok = (n == sz) && modemUploadFile(modemPath, buf, sz);
  free(buf);
  if (ok) { g_modemFile = sdPath; g_modemPath = modemPath; sdLogEvent("VOZ_AUDIO", "subido al modem: " + modemPath + " (" + String((unsigned)sz) + " B)"); }
  else    { g_modemFile = ""; g_modemPath = ""; sdLogEvent("VOZ_FALLO", "no se pudo subir el audio: " + sdPath); }
  return ok;
}

static void gotoState(VState s) { vs = s; vsT0 = millis(); }
static bool elapsed(uint32_t ms) { return (uint32_t)(millis() - vsT0) >= ms; }

// Respaldo por SMS al destino actual, si es elegible (telefono "audio" sin "sms") y esta habilitado
static void fallbackSms(uint8_t destIdx) {
  if (destIdx >= cur.nDest) return;
  if (cfgVoz().smsFallback && cur.fbElig[destIdx] && cur.smsText.length()) {
    alertNoticeTo(cur.dests[destIdx], cur.smsText);
    sdLogEvent("VOZ_FALLBACK", "SMS de respaldo a " + cur.dests[destIdx]);
  }
}

// avanza al siguiente destino tras atender (con o sin confirmacion)
static void afterAnswered() { curDest++; curAttempt = 0; gotoState(VS_GAP); }
// tras no-atiende/ocupado/fallo: reintenta el mismo numero o pasa al siguiente si se agotaron los intentos
static void afterFailure() {
  curAttempt++;
  if (curAttempt >= VOICE_ATTEMPTS) { fallbackSms(curDest); curDest++; curAttempt = 0; }   // nunca atendio: respaldo SMS
  gotoState(VS_GAP);
}

// ---------- API ----------
void voiceBegin() { vs = VS_IDLE; qHead = qTail = qCount = 0; g_modemFile = ""; g_modemPath = ""; }

void voiceEnqueue(const String &sdAudioFile, const String &destsCsv, const String &fallbackCsv,
                  const String &smsText, const String &alarmId, bool entering) {
  String path = resolveSdPath(sdAudioFile);
  if (path.length() == 0) return;
  if (!sdFileExists(path.c_str())) { sdLogEvent("VOZ_FALLO", "audio no encontrado en la SD: " + path); return; }

  VoiceJob job;
  job.sdFile  = path;
  job.label   = alarmId + ": " + smsText;
  job.smsText = smsText;
  int start = 0;                                        // parsear destinos (coma), sin vacios ni repetidos
  while (start <= (int)destsCsv.length() && job.nDest < VOICE_DESTS_MAX) {
    int c = destsCsv.indexOf(',', start);
    String num = (c < 0) ? destsCsv.substring(start) : destsCsv.substring(start, c);
    num.trim();
    if (num.length() >= 3) {
      bool dup = false;
      for (uint8_t i = 0; i < job.nDest; i++) if (job.dests[i] == num) { dup = true; break; }
      if (!dup) { job.fbElig[job.nDest] = csvHas(fallbackCsv, num); job.dests[job.nDest] = num; job.nDest++; }
    }
    if (c < 0) break;
    start = c + 1;
  }
  if (job.nDest == 0) return;                           // nadie a quien llamar

  // horario de silencio: no se llama; si corresponde, respaldo por SMS a los "audio sin sms"
  if (inQuietHours()) {
    sdLogEvent("VOZ_SILENCIO", job.label + " (horario de silencio, no se llama)");
    if (cfgVoz().smsFallback && smsText.length())
      for (uint8_t i = 0; i < job.nDest; i++) if (job.fbElig[i]) alertNoticeTo(job.dests[i], smsText);
    return;
  }

  if (qCount >= VOICE_QUEUE_LEN) {                      // cola llena: descarta el mas viejo
    qHead = (qHead + 1) % VOICE_QUEUE_LEN; qCount--;
    sdLogEvent("VOZ_FALLO", "cola de voz llena: se descarto el trabajo mas viejo");
  }
  q[qTail] = job; qTail = (qTail + 1) % VOICE_QUEUE_LEN; qCount++;
  sdLogEvent("VOZ_COLA", job.label + " -> " + String((unsigned)job.nDest) + " tel (" + path + ")");
}

bool voiceBusy() { return vs != VS_IDLE || qCount > 0; }

void voicePoll() {
  switch (vs) {
    case VS_IDLE: {
      if (qCount == 0 || !modemIsReady()) return;
      if (!modemIsIdle()) return;                        // esperar a que el modem este libre (sin SMS en curso)
      cur = q[qHead]; qHead = (qHead + 1) % VOICE_QUEUE_LEN; qCount--;
      curDest = 0; curAttempt = 0;
      gotoState(VS_UPLOAD);
      break;
    }

    case VS_UPLOAD: {
      if (!modemIsIdle()) return;
      if (!ensureUploaded(cur.sdFile)) { gotoState(VS_IDLE); return; }   // sin audio no hay llamada (el SMS ya salio aparte)
      gotoState(VS_DIAL);
      break;
    }

    case VS_DIAL: {
      if (curDest >= cur.nDest) { sdLogEvent("VOZ_FIN", cur.label); gotoState(VS_IDLE); return; }
      if (!modemIsIdle()) return;                        // esperar turno del modem
      if (modemCallDial(cur.dests[curDest])) { gotoState(VS_RING); }
      else { sdLogEvent("VOZ_LLAMADA", "no se pudo iniciar la llamada a " + cur.dests[curDest]); afterFailure(); }
      break;
    }

    case VS_RING: {
      ModemCallState st = modemCallPoll();
      if (st == MCALL_ANSWERED) { gotoState(VS_PREPLAY); break; }
      if (st == MCALL_BUSY || st == MCALL_NO_ANSWER || st == MCALL_ENDED || st == MCALL_FAILED || elapsed(VOICE_RING_MS)) {
        modemCallHangup();
        const char *why = (st == MCALL_BUSY) ? "ocupado" : "no atendio";
        sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": " + why + " (intento " + String(curAttempt + 1) + "/" + String(VOICE_ATTEMPTS) + ")");
        afterFailure();
      }
      break;
    }

    case VS_PREPLAY: {
      if (modemCallPoll() == MCALL_ENDED) { modemCallHangup(); sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": cortaron antes del audio"); fallbackSms(curDest); afterAnswered(); break; }
      if (!elapsed(VOICE_PREPLAY_MS)) return;
      if (modemCallPlay(g_modemPath)) { curReplays = cfgVoz().reintentos; curPlayMs = estimatePlayMs(cur.sdFile); gotoState(VS_PLAY); }
      else { modemCallHangup(); sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": no se pudo reproducir"); fallbackSms(curDest); afterAnswered(); }
      break;
    }

    case VS_PLAY: {
      ModemCallState st = modemCallPoll();
      if (st == MCALL_PLAY_DONE || st == MCALL_ENDED || elapsed(curPlayMs)) {
        if (st == MCALL_ENDED) { modemCallHangup(); sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": cortaron durante el audio"); fallbackSms(curDest); afterAnswered(); break; }
        modemCallStopAudio();                          // cierra el canal de audio al terminar cada reproduccion (evita el chasquido del modem al llegar al fin del wav)
        if (cfgVoz().ackReq) gotoState(VS_WAITACK);    // esperar la tecla (vale incluso si la marcaron durante el audio)
        else gotoState(VS_POSTPLAY);
      }
      break;
    }

    case VS_WAITACK: {
      if (modemCallPoll() == MCALL_ENDED) { modemCallHangup(); sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": atendio, corto sin confirmar"); fallbackSms(curDest); afterAnswered(); break; }
      if (modemCallLastDtmf() == (int)cfgVoz().ackTecla) {
        modemCallHangup(); sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": CONFIRMADO (tecla " + String(cfgVoz().ackTecla) + ")"); afterAnswered(); break;
      }
      if (elapsed(VOICE_ACK_MS)) {
        if (curReplays > 0) { curReplays--; modemCallResetDtmf(); if (modemCallPlay(g_modemPath)) gotoState(VS_PLAY); else { modemCallHangup(); fallbackSms(curDest); afterAnswered(); } }
        else { modemCallHangup(); sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": atendio, SIN confirmar"); fallbackSms(curDest); afterAnswered(); }
      }
      break;
    }

    case VS_POSTPLAY: {
      if (!elapsed(VOICE_POSTPLAY_MS)) return;
      gotoState(VS_HANGUP);
      break;
    }

    case VS_HANGUP: {
      modemCallHangup();
      sdLogEvent("VOZ_LLAMADA", cur.dests[curDest] + ": mensaje reproducido");
      afterAnswered();
      break;
    }

    case VS_GAP: {
      if (!elapsed(VOICE_GAP_MS)) return;
      if (curDest >= cur.nDest) { sdLogEvent("VOZ_FIN", cur.label); gotoState(VS_IDLE); }
      else gotoState(VS_DIAL);
      break;
    }
  }
}

void voicePrintStatus(Print &out) {
  static const char *N[] = { "libre", "subiendo", "discando", "llamando", "pre", "reproduciendo", "esperando-tecla", "post", "colgando", "pausa" };
  out.printf("Voz: %s", N[vs]);
  if (vs != VS_IDLE) out.printf(" | tel %u/%u (intento %u) | %s", (unsigned)(curDest + 1), (unsigned)cur.nDest, (unsigned)(curAttempt + 1), cur.label.c_str());
  out.printf(" | en cola: %u\n", (unsigned)qCount);
}
