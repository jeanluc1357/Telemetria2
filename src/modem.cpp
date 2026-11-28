#include <Arduino.h>
#include "config.h"              // define los pines y TINY_GSM_* ANTES de incluir TinyGSM
#include <TinyGsmClient.h>       // Hay que usar TinyGSM-fork de lewisxhe
#include "modem.h"
#include "sms_pdu.h"
#include "alerts.h"

#ifndef TINY_GSM_FORK_LIBRARY
  #error "Falta TinyGSM-fork de lewisxhe: https://github.com/lewisxhe/TinyGSM-fork"
#endif

//#define DUMP_AT_COMMANDS
#ifdef DUMP_AT_COMMANDS
  #include <StreamDebugger.h>
  static StreamDebugger debugger(SerialAT, Serial);
  static TinyGsm modem(debugger);
#else
  static TinyGsm modem(SerialAT);
#endif

// 0 = los SMS recibidos se muestran en UTF-8 real (acentos, ñ, emojis)
// 1 = acentos/ñ salen como letras simples y el resto como [U+XXXX] (para consolas sin UTF-8)
#define CONSOLE_ASCII_ONLY 0

// Largo maximo de una linea del modem. Un SMS en modo PDU llega como una sola linea
// hexadecimal de hasta ~360 caracteres. Protege la RAM si el UART emite ruido sin fin de linea.
#define MODEM_RX_LINE_MAX 512

static ModemEventFn _evt = nullptr;
static bool _ready = false;
static bool (*_urcHook)(const String &) = nullptr;
void modemSetUrcHook(bool (*fn)(const String &)) { _urcHook = fn; }

// ---------- Estado de la llamada de voz asincrona (API modemCall*, la usa voice_engine) ----------
static ModemCallState mcState    = MCALL_IDLE;
static bool           mcBusy     = false;   // true desde el ATD hasta colgar: hace modemIsIdle()=false
static bool           mcAnswered = false;   // true tras "VOICE CALL: BEGIN"
static bool           mcPlayDone = false;   // true tras "audio play stop"
static int            mcLastDtmf = -1;      // ultimo digito DTMF (ascii) o -1

static void mcReset() { mcState = MCALL_IDLE; mcBusy = false; mcAnswered = false; mcPlayDone = false; }

// Procesa una URC relacionada con la llamada en curso. Devuelve true si la consumio (no se imprime).
static bool voiceHandleUrc(const String &line) {
  if (!mcBusy) return false;                 // fuera de una llamada no nos interesan estas lineas
  if (line.indexOf("VOICE CALL: BEGIN") >= 0) { mcAnswered = true; mcState = MCALL_ANSWERED; return true; }
  if (line.indexOf("VOICE CALL: END")   >= 0) { mcState = mcAnswered ? MCALL_ENDED : MCALL_NO_ANSWER; return true; }
  if (line.indexOf("MISSED_CALL")       >= 0) return true;   // ruido
  // Estado de la llamada por +CLCC (respaldo de "VOICE CALL: BEGIN" por si ese URC se pierde):
  //   +CLCC: <id>,<dir>,<stat>,...   stat: 0=activa(atendio) 6=desconectada; 2=disc,3=sonando (se ignoran)
  if (line.startsWith("+CLCC:")) {
    int c1 = line.indexOf(','), c2 = (c1 >= 0) ? line.indexOf(',', c1 + 1) : -1;
    int c3 = (c2 >= 0) ? line.indexOf(',', c2 + 1) : -1;
    if (c2 >= 0) {
      int stat = line.substring(c2 + 1, c3 >= 0 ? c3 : line.length()).toInt();
      if (stat == 0)      { mcAnswered = true; mcState = MCALL_ANSWERED; }
      else if (stat == 6) { mcState = mcAnswered ? MCALL_ENDED : MCALL_NO_ANSWER; }
    }
    return false;   // dejar que se imprima en el log (util para diagnostico)
  }
  if (line == "BUSY")       { mcState = MCALL_BUSY;      return true; }
  if (line == "NO ANSWER")  { mcState = MCALL_NO_ANSWER; return true; }
  if (line == "NO CARRIER") { mcState = mcAnswered ? MCALL_ENDED : MCALL_NO_ANSWER; return true; }
  // Fin de reproduccion: SOLO el URC de parada. OJO: "+CCMXPLAY" aparece tambien al ACEPTAR el comando
  // (inicio), asi que NO sirve como "terminado"; y "+AUDIOSTATE: audio play" (inicio) no contiene "stop".
  if (line.indexOf("audio play stop") >= 0 || line.indexOf("audio stop") >= 0) { mcPlayDone = true; return true; }
  // DTMF entrante (AT+DDET=1): "+DTMF: X" o "+RXDTMF: X" (X = 0..9,*,#,A..D)
  if (line.startsWith("+DTMF:") || line.startsWith("+RXDTMF:")) {
    int c = line.indexOf(':');
    String d = line.substring(c + 1); d.trim();
    if (d.length()) mcLastDtmf = d[0];
    return true;
  }
  return false;
}

// ---------- Recepcion de SMS ----------
static String rxLine;
static bool waitingSmsBody = false;      // true tras "+CMT:": la linea siguiente es el PDU en hexadecimal

static void emit(const String &event, const String &detail = "", bool isError = false) {
  if (_evt) _evt(event, detail, isError);
}

void modemSetEventHandler(ModemEventFn fn) { _evt = fn; }

// Texto de un SMS para el log: completo, o cortado a SMS_LOG_TEXT_MAX bytes (sin partir un caracter) y con "..."
static String logText(const String &s) {
  return s.length() <= (size_t)SMS_LOG_TEXT_MAX ? s : smsUtf8Truncate(s, SMS_LOG_TEXT_MAX) + "...";
}

static uint32_t regOkMs = 0;      // cuando se registro en la red (para esperar antes del primer SMS)
static bool     regOkSet = false;

static ModemSmsFn _smsFn = nullptr;
void modemSetSmsHandler(ModemSmsFn fn) { _smsFn = fn; }

static void printIncomingSms(const SmsDeliver &sms) {
  String text = CONSOLE_ASCII_ONLY ? smsUtf8ToAscii(sms.text) : sms.text;
  // Todo el bloque se arma y se escribe de una vez: así un carácter UTF-8 (ñ, acentos) no queda partido
  // entre dos escrituras del puerto serie.
  String blk = "\n========== MENSAJE RECIBIDO ==========\n";
  blk += "¡Hay un mensaje nuevo!\n";
  blk += "De    : " + sms.sender + "\n";
  blk += "Fecha : " + sms.timestamp + "\n";
  if (sms.isPart) blk += "Parte : " + String((unsigned)sms.partNo) + " de " + String((unsigned)sms.partTotal) + " (mensaje largo)\n";
  blk += "Texto : " + text + "\n";
  blk += "======================================\n";
  Serial.write((const uint8_t *)blk.c_str(), blk.length());
  // En el log no queda el PIN de administracion (si el mensaje empieza con el)
  String forLog = sms.text;
  if (strlen(SMSCMD_PIN) > 0 && forLog.startsWith(String(SMSCMD_PIN) + " ")) forLog = "[PIN]" + forLog.substring(strlen(SMSCMD_PIN));
  emit("SMS_RECIBIDO", sms.sender + ": " + logText(forLog));
  if (_smsFn) _smsFn(sms.sender, sms.text, sms.isPart);       // control por SMS (solo encola)
}

static bool isHexLine(const String &s) {
  if (s.length() < 20 || (s.length() % 2) != 0) return false;
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    bool hex = (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
    if (!hex) return false;
  }
  return true;
}

// La red puede reenviar un SMS que considera no confirmado: llega otra vez con el MISMO remitente, la MISMA hora
// de envio y el mismo texto (la PDU cruda puede diferir en algun bit, por eso no se compara la PDU). Se ignoran
// esas repeticiones para no ejecutar dos veces el mismo comando. Se recuerdan los ultimos 16 mensajes.
static uint32_t seenSms[16] = {0};
static uint8_t  seenSmsPos = 0;

static bool smsAlreadySeen(const SmsDeliver &sms) {
  String key = sms.sender + "|" + sms.timestamp + "|" + String((unsigned)sms.partNo) + "|" + sms.text;
  uint32_t h = 5381;
  for (size_t i = 0; i < key.length(); i++) h = h * 33 + (uint8_t)key[i];
  if (h == 0) h = 1;
  for (uint8_t i = 0; i < 16; i++) if (seenSms[i] == h) return true;
  seenSms[seenSmsPos] = h;
  seenSmsPos = (seenSmsPos + 1) & 15;
  return false;
}

static void noteDuplicate(const SmsDeliver &sms) {
  Serial.println("[módem] SMS repetido (la red lo reenvió), se ignora: " + sms.sender + " " + sms.timestamp);
}

// Aviso "+CMTI": el modem guardo un SMS nuevo en su memoria; se lee enseguida (ver modemPollStoredSms)
static bool     storedPollReq = false;
static uint32_t storedPollReqMs = 0;

// Procesa una linea completa que llego del modem
static void handleModemLine(String line);

// Durante un envio de SMS se lee el puerto directo para ver el prompt y la confirmacion. Todo lo que el modem
// diga en ese tiempo y no sea esa respuesta (por ejemplo un SMS entrante, +CMT) NO se descarta: se procesa aqui.
static void replayUrcs(const String &raw) {
  size_t p = 0;
  while (p < raw.length()) {
    int e = raw.indexOf('\n', p);
    if (e < 0) e = (int)raw.length();
    String l = raw.substring(p, (size_t)e);
    p = (size_t)e + 1;
    l.trim();
    if (l.length() == 0 || l == "OK" || l == "ERROR" || l.startsWith(">") || l.startsWith("+CMGS:")) continue;
    handleModemLine(l);
  }
}

static void handleModemLine(String line) {
  line.trim();
  if (line.length() == 0) return;

  if (waitingSmsBody) {
    waitingSmsBody = false;
    if (isHexLine(line)) {
      // La linea siguiente a +CMT es el SMS completo en formato PDU (hexadecimal)
      SmsDeliver sms;
      if (smsParseDeliver(line, sms)) {
        if (smsAlreadySeen(sms)) { noteDuplicate(sms); return; }
        printIncomingSms(sms);
      } else {
        Serial.println("SMS recibido en un formato PDU no soportado:");
        Serial.println(line);
        emit("SMS_RECEPCION_ERROR", "PDU no soportado", false);
      }
      return;
    }
    // No era el PDU esperado: se sigue procesando la linea normalmente
  }

  // El modem guardo un SMS nuevo: "+CMTI: "SM",<indice>". Se lee desde modemPollStoredSms()
  if (line.startsWith("+CMTI:")) {
    storedPollReq = true;
    storedPollReqMs = millis();
    return;
  }

  // Entrega directa (no se usa con CNMI=2,1, se conserva por si el modem la emite igual):
  // "+CMT: [<alpha>],<largo>" y en la linea siguiente el PDU
  if (line.startsWith("+CMT:")) {
    waitingSmsBody = true;
    return;
  }

  // URC de la llamada de voz en curso (VOICE CALL: BEGIN/END, NO CARRIER, BUSY, fin de audio, DTMF)
  if (voiceHandleUrc(line)) return;

  // Gancho de URC propias del cliente MQTT por datos moviles (+CMQTTRX..., +CMQTTCONNLOST, etc.)
  if (_urcHook && _urcHook(line)) return;

  // +MSTK = comandos SIM Toolkit de la SIM (ruido normal del operador), se ignoran
  if (line.startsWith("+MSTK")) return;

  // Avisos conocidos del modem (llegan en ingles): se muestran en español. Lo demas, tal cual con prefijo.
  if (line.startsWith("+CGNSSPWR: READY")) { Serial.println("[módem] GPS listo"); return; }
  if (line == "PB DONE")  { Serial.println("[módem] agenda de la SIM lista"); return; }
  if (line == "SMS DONE") { Serial.println("[módem] SMS listo"); return; }
  if (line == "RDY")      { Serial.println("[módem] arrancó"); return; }
  Serial.println("[módem] " + line);
}

// ---------- Arranque del modem (con limites) ----------
static bool startModem() {
  for (int round = 0; round < MODEM_START_ROUNDS; round++) {
    for (int i = 0; i < 10; i++) {
      if (modem.testAT(1000)) { Serial.println(); return true; }
      Serial.print(".");
    }
    Serial.println();
    Serial.printf("Sin respuesta del módem (ronda %d/%d), pulso de PWRKEY...\n", round + 1, MODEM_START_ROUNDS);
    digitalWrite(BOARD_PWRKEY_PIN, LOW);
    delay(100);
    digitalWrite(BOARD_PWRKEY_PIN, HIGH);
    delay(1000);
    digitalWrite(BOARD_PWRKEY_PIN, LOW);
  }
  return false;
}

// Espera SIM lista. Intenta desbloquear UNA sola vez (un PIN erroneo repetido bloquea la SIM).
static bool waitSimReady(uint32_t timeoutMs) {
  bool unlockTried = false;
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    SimStatus sim = modem.getSimStatus();
    if (sim == SIM_READY) {
      Serial.println("SIM lista");
      return true;
    }
    if (sim == SIM_LOCKED) {
      if (strlen(SIM_PIN) == 0) {
        Serial.println("La SIM está bloqueada y SIM_PIN está vacío");
        return false;
      }
      if (unlockTried) {
        Serial.println("La SIM sigue bloqueada tras el desbloqueo: PIN incorrecto?");
        return false;
      }
      Serial.println("La SIM está bloqueada. Desbloqueando...");
      modem.simUnlock(SIM_PIN);
      unlockTried = true;
      delay(2000);
      continue;
    }
    delay(1000);
  }
  Serial.println("Tiempo agotado esperando la SIM");
  return false;
}

// Devuelve 1 = registrado, 0 = timeout, -1 = rechazado
static int waitRegistration(uint32_t timeoutMs) {
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    RegStatus status = modem.getRegistrationStatus();
    switch (status) {
      case REG_OK_HOME:
        Serial.println("Registro OK");
        return 1;
      case REG_OK_ROAMING:
        Serial.println("Registro OK (roaming)");
        return 1;
      case REG_DENIED:
        Serial.println("Registro rechazado, revisar APN / SIM");
        return -1;
      case REG_UNREGISTERED:
      case REG_SEARCHING:
        Serial.printf("[%lu] Calidad de señal: %d\n", millis() / 1000, modem.getSignalQuality());
        break;
      default:
        Serial.printf("Estado de registro: %d\n", status);
        break;
    }
    delay(1000);
  }
  return 0;
}

ModemStatus modemInit() {
  _ready = false;

  // DTR en bajo: evita que quede flotante (en bajo el modem no debe entrar en sleep por DTR)
  pinMode(MODEM_DTR_PIN, OUTPUT);
  digitalWrite(MODEM_DTR_PIN, LOW);

  // Buffer de recepcion mas grande (por defecto 256 bytes). Si el loop() se bloquea unos
  // segundos (DHCP, escritura en la SD, envio de SMS), un SMS largo no se pierde.
  // Debe llamarse ANTES de begin().
  SerialAT.setRxBufferSize(1024);
  SerialAT.begin(MODEM_BAUDRATE, SERIAL_8N1, MODEM_RX_PIN, MODEM_TX_PIN);

  // Reset y encendido
  pinMode(MODEM_RESET_PIN, OUTPUT);
  digitalWrite(MODEM_RESET_PIN, !MODEM_RESET_LEVEL); delay(100);
  digitalWrite(MODEM_RESET_PIN, MODEM_RESET_LEVEL); delay(2600);
  digitalWrite(MODEM_RESET_PIN, !MODEM_RESET_LEVEL);

  pinMode(BOARD_PWRKEY_PIN, OUTPUT);
  digitalWrite(BOARD_PWRKEY_PIN, LOW);
  delay(100);
  digitalWrite(BOARD_PWRKEY_PIN, HIGH);
  delay(100);
  digitalWrite(BOARD_PWRKEY_PIN, LOW);

  Serial.println("Iniciando módem...");
  if (!startModem()) return MODEM_ERR_NO_AT;
  emit("MODEM_LISTO");

  if (!waitSimReady(SIM_TIMEOUT_MS)) return MODEM_ERR_SIM;
  emit("SIM_LISTA");

  if (!modem.setNetworkMode(MODEM_NETWORK_AUTO)) {
    Serial.println("Error: no se pudo fijar el modo de red");
    emit("RED_MODO_FALLO", "no se pudo fijar el modo de red", true);
  }
  Serial.print("Modo de red actual: ");
  Serial.println(modem.getNetworkModeString());

#ifdef NETWORK_APN
  Serial.printf("APN configurado: %s\n", NETWORK_APN);
  modem.sendAT(GF("+CGDCONT=1,\"IP\",\""), NETWORK_APN, "\"");
  if (modem.waitResponse() != 1) {
    Serial.println("Error: no se pudo configurar el APN");
    emit("APN_FALLO", NETWORK_APN, true);
  }
#endif

  Serial.println("Esperando registro en la red...");
  int reg = waitRegistration(REG_TIMEOUT_MS);
  if (reg < 0) return MODEM_ERR_REG_DENIED;
  if (reg == 0) return MODEM_ERR_REG_TIMEOUT;
  emit("RED_REGISTRADA", "señal=" + String(modem.getSignalQuality()));
  regOkMs = millis();
  regOkSet = true;
  Serial.println();

  // ---------- Configurar SMS ----------
  modem.sendAT("E0");                   // sin eco de comandos
  if (modem.waitResponse() != 1) {
    // Solo se registra en el log (no es motivo de SMS): los parsers buscan el ':' y toleran el eco
    emit("MODEM_ECO_FALLO", "no se pudo desactivar el eco", false);
  }
  // Modo PDU: la codificacion (GSM 7 bits o UCS2) la decide smsBuildSubmit() al enviar y
  // smsParseDeliver() al recibir, sin depender de AT+CSCS (que en modo texto distorsiona la ñ y los acentos)
  modem.sendAT("+CMGF=0");
  if (modem.waitResponse() != 1) {
    Serial.println("No se pudo activar el modo PDU (CMGF=0)");
    emit("SMS_CONFIG_FALLO", "CMGF=0 (modo PDU)", true);
  }
  // SMS entrantes: el modem los GUARDA en su memoria y avisa con "+CMTI" (CNMI=2,1); el programa los lee
  // (AT+CMGL) y los borra. Asi es el propio modem el que confirma la recepcion a la red al guardarlos.
  // Con la entrega directa (+CMT, CNMI=2,2) la red daba por no entregado un SMS que se respondia en el acto:
  // lo reenviaba a los ~3 min y mientras tanto retenia los SMS siguientes.
  modem.sendAT("+CNMI=2,1,0,0,0");
  if (modem.waitResponse() != 1) {
    Serial.println("No se pudo configurar la recepción de SMS (CNMI)");
    emit("SMS_CONFIG_FALLO", "CNMI", true);
  } else {
    Serial.println("Recepción de SMS habilitada");
  }

  // Hora de la red celular (NITZ): con CTZU=1 el modem actualiza su reloj al registrarse.
  // Si no esta soportado se ignora: la hora por red es solo uno de los metodos de sincronizacion.
  modem.sendAT("+CTZU=1");
  modem.waitResponse();

  // Deteccion de tonos DTMF entrantes (para el acuse opcional en las alarmas por voz). Si el modem no
  // lo soporta, se ignora: la funcion de voz igual llama y reproduce, solo que sin acuse por tecla.
  modem.sendAT("+DDET=1");
  modem.waitResponse();

  // Reporte automatico del estado de las llamadas (+CLCC): respaldo para detectar cuando atienden.
  modem.sendAT("+CLCC=1");
  modem.waitResponse();

  storedPollReq = true;                 // leer lo que haya quedado guardado mientras el equipo estaba apagado
  storedPollReqMs = millis();
  _ready = true;
  return MODEM_STATUS_OK;
}

const char *modemStatusText(ModemStatus s) {
  switch (s) {
    case MODEM_STATUS_OK:      return "OK";
    case MODEM_ERR_NO_AT:      return "El módem no responde a comandos AT";
    case MODEM_ERR_SIM:        return "SIM no disponible o bloqueada";
    case MODEM_ERR_REG_DENIED: return "Registro en la red rechazado (revisar APN / SIM)";
    case MODEM_ERR_REG_TIMEOUT:return "Tiempo agotado esperando el registro en la red";
  }
  return "Error desconocido";
}

bool modemIsReady() { return _ready; }

int modemSignalQuality() { return modem.getSignalQuality(); }

// Convierte el CSQ (0..31) a dBm (-113..-51 dBm). Devuelve 0 si el CSQ no es valido (99 = desconocido).
int csqToDbm(int csq) {
  if (csq < 0 || csq > 31) return 0;
  return -113 + 2 * csq;
}

// Pregunta a la SIM su propio numero con AT+CNUM. Devuelve el numero (ej "+5491122334455") o ""
// si la SIM no lo tiene grabado o el modem no esta libre. Respuesta: +CNUM: "alpha","numero",tipo
String modemGetOwnNumber() {
  if (!modemIsIdle()) return "";
  String resp;
  if (!modemAt("+CNUM", 3000, resp)) return "";
  int i = resp.indexOf("+CNUM:");
  if (i < 0) return "";
  int q1 = resp.indexOf('"', i);            // apertura del campo alpha
  int q2 = (q1 >= 0) ? resp.indexOf('"', q1 + 1) : -1;   // cierre alpha
  int q3 = (q2 >= 0) ? resp.indexOf('"', q2 + 1) : -1;   // apertura del numero
  int q4 = (q3 >= 0) ? resp.indexOf('"', q3 + 1) : -1;   // cierre del numero
  if (q3 < 0 || q4 < 0 || q4 <= q3 + 1) return "";
  String num = resp.substring(q3 + 1, q4);
  num.trim();
  return num;
}

// Muestra una respuesta cruda del módem en una línea (\r y \n visibles) y la acota
static String escRaw(const String &s, size_t maxLen = 90) {
  String o;
  for (size_t i = 0; i < s.length() && o.length() < maxLen; i++) {
    char c = s[i];
    if (c == '\r') o += "\\r";
    else if (c == '\n') o += "\\n";
    else if ((unsigned char)c < 32) o += '.';
    else o += c;
  }
  return o;
}

// Envia un SMS en modo PDU. Como un celular: GSM 7 bits si el texto entra (incluye la ñ),
// UCS2 si no (acentos agudos, emojis). Los textos largos se parten en varias partes.
static uint32_t wdDeadSince = 0;       // desde cuando no contesta AT (0 = contesta)

// "Cortacircuito" de SMS: si varios envios seguidos fallan (senal/red floja), se deja de intentar un rato para
// no colgar el modem una y otra vez. Los avisos quedan en la cola (alerts) y se reintentan al terminar la pausa.
#ifndef SMS_MAX_FAILS
#define SMS_MAX_FAILS 3
#endif
#ifndef SMS_PAUSE_MS
#define SMS_PAUSE_MS (15UL * 60UL * 1000UL)
#endif
static uint8_t  smsFails = 0;
static uint32_t smsPauseUntil = 0;     // 0 = sin pausa
static void smsRegisterFail() {
  if (++smsFails >= SMS_MAX_FAILS) {
    smsFails = 0;
    smsPauseUntil = millis() + SMS_PAUSE_MS;
    if (smsPauseUntil == 0) smsPauseUntil = 1;    // 0 queda reservado para "sin pausa"
    emit("SMS_PAUSADO", "demasiados SMS fallidos seguidos: se pausa el envío " + String((unsigned long)(SMS_PAUSE_MS / 60000UL)) + " min");
  }
}

bool modemSendSms(const String &dest, const String &text) {
  // Si el envio quedo en pausa por fallas repetidas, no se toca el modem (el aviso sigue en la cola y se reintenta luego)
  if (smsPauseUntil != 0) {
    if ((int32_t)(millis() - smsPauseUntil) < 0) return false;
    smsPauseUntil = 0;                  // se cumplio la pausa: se vuelve a intentar
  }
  // Tras registrarse, la red tarda unos segundos en dejar listo el envio de SMS (ver MODEM_SMS_SETTLE_MS)
  if (regOkSet) {
    uint32_t waited = 0;
    while ((uint32_t)(millis() - regOkMs) < MODEM_SMS_SETTLE_MS) {
      if (waited == 0) Serial.println("Esperando que la red quede lista para enviar SMS...");
      waited = 1;
      delay(100);
    }
  }

  static uint8_t concatRef = 0;
  std::vector<SmsPart> parts;
  SmsEncoding enc;

  if (!smsBuildSubmit(dest, text, parts, enc, ++concatRef)) {
    emit("SMS_ENVIO_FALLO", dest + ": destino inválido, texto vacío o demasiado largo");
    return false;
  }
  Serial.printf("SMS: %s, %u parte(s)\n", enc == SMS_ENC_GSM7 ? "GSM 7 bits" : "UCS2", (unsigned)parts.size());

  for (size_t i = 0; i < parts.size(); i++) {
    String which = "parte " + String((unsigned)(i + 1)) + "/" + String((unsigned)parts.size());

    // Hasta 2 intentos por parte: si el modem no da el prompt ">" pero sigue respondiendo AT, se reintenta una vez
    bool partOk = false;
    for (int attempt = 0; attempt < 2 && !partOk; attempt++) {
      modem.sendAT(GF("+CMGS="), parts[i].tpduLen);
      // Se espera el prompt ">" leyendo el puerto directo, para poder informar qué contestó el módem si no llega
      String promptRx;
      bool gotPrompt = false;
      for (uint32_t t0 = millis(); millis() - t0 < 5000UL;) {
        while (SerialAT.available()) promptRx += (char)SerialAT.read();
        if (promptRx.indexOf('>') >= 0) { gotPrompt = true; break; }
        if (promptRx.indexOf("ERROR") >= 0) break;
        delay(10);
      }
      replayUrcs(promptRx);
      if (!gotPrompt) {
        SerialAT.write((uint8_t)0x1B);              // ESC: cancela un envío que pudo quedar a medias
        bool alive = modemAlive(3000);              // ¿el módem sigue contestando AT?
        bool willRetry = alive && attempt == 0;
        emit("SMS_ENVIO_FALLO", dest + ": el módem no aceptó el envío (" + which + "), respondió: \"" + escRaw(promptRx, 60) +
                                "\" | responde AT: " + (alive ? "sí" : "no") + (willRetry ? " | se reintenta" : ""));
        if (willRetry) { delay(2000); continue; }
        if (!alive) {                               // colgado: no se le pide nada mas hasta que vuelva
          bool back = modemAlive(MODEM_RECOVER_MS);
          Serial.printf("[módem] %s\n", back ? "volvió a responder" : "sigue sin responder");
          if (!back) { if (wdDeadSince == 0) wdDeadSince = millis() - MODEM_RECOVER_MS; emit("MODEM_SIN_RESPUESTA", "el módem no responde tras un envío de SMS fallido", true); }
        }
        smsRegisterFail();
        return false;
      }
      SerialAT.print(parts[i].pdu);
      SerialAT.write((uint8_t)0x1A);                // Ctrl+Z: fin del mensaje
      SerialAT.flush();
      // Confirmacion de la red ("+CMGS: <n>" y "OK"): se lee el puerto directo para poder informar qué contestó
      String cRx;
      bool cOk = false, cErr = false;
      for (uint32_t t0 = millis(); millis() - t0 < SMS_SEND_TIMEOUT_MS;) {
        while (SerialAT.available()) cRx += (char)SerialAT.read();
        if (cRx.indexOf("+CMGS:") >= 0) { cOk = true; break; }
        if (cRx.indexOf("ERROR") >= 0)  { cErr = true; break; }
        delay(10);
      }
      if (!cOk) {
        // Ya se mando el texto: NO se reintenta (podria llegar duplicado)
        String why = cErr ? String("respondió: \"") + escRaw(cRx, 60) + "\""
                          : String("sin respuesta del módem en ") + String((unsigned long)(SMS_SEND_TIMEOUT_MS / 1000)) + " s";
        emit("SMS_ENVIO_FALLO", dest + ": sin confirmación de la red (" + which + "), " + why);
        if (!cErr) {
          // El envio puede seguir "colgado" dentro del modem: no se le pide nada mas hasta que vuelva a responder
          uint32_t t0 = millis();
          bool back = modemAlive(MODEM_RECOVER_MS);
          Serial.printf("[módem] %s (%lu s)\n", back ? "volvió a responder" : "sigue sin responder",
                        (unsigned long)((millis() - t0) / 1000));
          if (!back) { if (wdDeadSince == 0) wdDeadSince = millis() - MODEM_RECOVER_MS; emit("MODEM_SIN_RESPUESTA", "el módem no responde tras un envío de SMS fallido", true); }
        }
        smsRegisterFail();
        return false;
      }
      // "OK" final (puede haber llegado ya junto con +CMGS)
      for (uint32_t t0 = millis(); millis() - t0 < 1500UL && cRx.indexOf("OK", cRx.indexOf("+CMGS:")) < 0;) {
        while (SerialAT.available()) cRx += (char)SerialAT.read();
        delay(10);
      }
      replayUrcs(cRx);
      partOk = true;
    }
  }

  String extra = parts.size() > 1 ? " [" + String((unsigned)parts.size()) + " partes]" : "";
  smsFails = 0;                         // envio exitoso: se reinicia el cortacircuito
  emit("SMS_ENVIADO", dest + ": " + logText(text) + extra);
  return true;
}

void modemProcess() {
  // Leer del modem linea por linea
  while (SerialAT.available()) {
    char c = SerialAT.read();
    if (c == '\n') {
      handleModemLine(rxLine);
      rxLine = "";
    } else if (c != '\r') {
      if (rxLine.length() < MODEM_RX_LINE_MAX) rxLine += c;   // limite de seguridad
    }
  }
}

// Lectura de los SMS guardados en la memoria del modem: enseguida despues de un aviso "+CMTI" (espera
// SMS_CMTI_READ_DELAY_MS) y, por si un aviso se pierde, tambien cada SMS_STORED_POLL_MS. Cada mensaje se
// procesa y se borra de la memoria (tiene pocos lugares: si se llena, la red no puede entregar mas).
void modemPollStoredSms() {
  static uint32_t lastMs = 0;
  if (!_ready) return;
  bool byNotice = storedPollReq && (uint32_t)(millis() - storedPollReqMs) >= SMS_CMTI_READ_DELAY_MS;
  bool byTimer  = (uint32_t)(millis() - lastMs) >= SMS_STORED_POLL_MS;
  if (!byNotice && !byTimer) return;
  if (!modemIsIdle()) return;
  lastMs = millis();
  storedPollReq = false;

  modem.sendAT("+CMGL=4");
  String rx;
  bool complete = false;
  for (uint32_t t0 = millis(); millis() - t0 < 8000UL;) {
    while (SerialAT.available()) rx += (char)SerialAT.read();
    if (rx.endsWith("OK\r\n")) { complete = true; break; }
    if (rx.indexOf("ERROR") >= 0) break;
    delay(10);
  }
  if (rx.indexOf("+CMGL:") < 0) { replayUrcs(rx); return; }
  if (!complete) {
    // La lista llego cortada (modem lento o memoria con muchos mensajes): no se procesa ni se borra nada,
    // porque el ultimo mensaje podria estar incompleto. Se vuelve a pedir enseguida.
    Serial.println("[módem] lista de SMS guardados incompleta: se reintenta");
    storedPollReq = true;
    storedPollReqMs = millis();
    return;
  }

  std::vector<int> toDelete;
  size_t p = 0;
  while (p < rx.length()) {
    int e = rx.indexOf('\n', p);
    if (e < 0) e = (int)rx.length();
    String l = rx.substring(p, (size_t)e);
    p = (size_t)e + 1;
    l.trim();
    if (!l.startsWith("+CMGL:")) continue;
    int idx = l.substring(6).toInt();
    int c1 = l.indexOf(',');
    int stat = c1 > 0 ? l.substring(c1 + 1).toInt() : -1;
    // la linea siguiente es la PDU
    int e2 = rx.indexOf('\n', p);
    if (e2 < 0) e2 = (int)rx.length();
    String pdu = rx.substring(p, (size_t)e2);
    p = (size_t)e2 + 1;
    pdu.trim();
    if (stat != 0 && stat != 1) continue;               // 2 y 3 son mensajes enviados: no se tocan
    SmsDeliver sms;
    if (isHexLine(pdu) && smsParseDeliver(pdu, sms)) {
      if (smsAlreadySeen(sms)) noteDuplicate(sms);
      else printIncomingSms(sms);
    } else {
      Serial.println("SMS guardado en un formato PDU no soportado (se borra): " + pdu);
      emit("SMS_RECEPCION_ERROR", "PDU no soportado", false);
    }
    toDelete.push_back(idx);
  }
  for (size_t i = 0; i < toDelete.size(); i++) {
    modem.sendAT(GF("+CMGD="), toDelete[i]);
    modem.waitResponse(3000);
  }
  // Mientras se borraba pudo llegar otro aviso (+CMTI) y perderse: se vuelve a mirar enseguida
  if (!toDelete.empty()) { storedPollReq = true; storedPollReqMs = millis(); }
}

// Perro guardian del modem: si deja de contestar AT durante MODEM_DEAD_RESTART_MS seguidos (colgado, como
// despues de un envio de SMS fallido) se reinicia el ESP32. El arranque ya hace el reset por hardware del modem
// y lo inicializa de nuevo. alertsSetRestartReason() guarda el motivo y los avisos pendientes en memoria RTC:
// se envian al arrancar (alertsBegin).

void modemWatchdog() {
  static uint32_t lastMs = 0;
  if (!_ready || (uint32_t)(millis() - lastMs) < MODEM_WATCHDOG_MS) return;
  if (!modemIsIdle()) return;
  lastMs = millis();
  if (modem.testAT(1500)) { wdDeadSince = 0; return; }
  if (wdDeadSince == 0) {
    wdDeadSince = millis();
    Serial.println("[módem] no contesta AT (se reinicia solo si sigue así)");
    return;
  }
  uint32_t dead = (uint32_t)(millis() - wdDeadSince);
  if (dead >= MODEM_DEAD_RESTART_MS) {
    // Primero se reinicia SOLO el módem (reset por hardware + reconfiguración): así NO se corta el WiFi ni el
    // MQTT por red. Recién si el módem no se recupera, se reinicia todo el equipo como último recurso.
    emit("MODEM_REINICIO", "el módem no contesta hace " + String((unsigned long)(dead / 1000)) + " s: se reinicia el módem", false);
    Serial.println("Reiniciando el módem (sin reiniciar el equipo)...");
    ModemStatus st = modemInit();
    if (st == MODEM_STATUS_OK) {
      wdDeadSince = 0;
      lastMs = millis();
      emit("MODEM_RECUPERADO", "el módem volvió a responder tras reiniciarlo", false);
    } else {
      Serial.println("El reinicio del módem no alcanzó: se reinicia el equipo...");
      delay(1500);
      alertsSetRestartReason((String("el módem no se recuperó (") + modemStatusText(st) + ")").c_str());
      ESP.restart();
    }
  }
}

bool modemAlive(uint32_t timeoutMs) {
  for (uint32_t t0 = millis(); millis() - t0 < timeoutMs;) {
    if (modem.testAT(1000)) return true;
  }
  return false;
}

bool modemIsIdle() {
  return !mcBusy && !waitingSmsBody && rxLine.length() == 0 && !SerialAT.available();
}

bool modemGetNetworkTime(String &raw) {
  raw = "";
  modem.sendAT(GF("+CCLK?"));
  if (modem.waitResponse(2000L, GF("+CCLK: \"")) != 1) return false;
  raw = SerialAT.readStringUntil('"');       // aa/mm/dd,hh:mm:ss+zz
  modem.waitResponse();                      // "OK" final
  raw.trim();
  return raw.length() >= 17;
}

bool modemNtpSync(const String &server, int tzQuarters, uint32_t timeoutMs, int &code, String &cclk) {
  code = -1;
  cclk = "";

  // 0) Datos móviles: AT+CNTP necesita la conexión de datos activa. Si no está adjunto, se intenta adjuntar.
  modem.sendAT(GF("+CGATT?"));
  int attached = -1;
  if (modem.waitResponse(2000L, GF("+CGATT: ")) == 1) {
    attached = SerialAT.readStringUntil('\n').toInt();
    modem.waitResponse(200L);
  }
  if (attached == 0) {
    modem.sendAT(GF("+CGATT=1"));
    int r = modem.waitResponse(10000L);
    Serial.printf("[módem] datos móviles no adjuntos: AT+CGATT=1 -> %s\n", r == 1 ? "OK" : "sin OK");
  }

  // 1) servidor y zona horaria con la que el modem guarda la hora
  modem.sendAT(GF("+CNTP=\""), server, GF("\","), tzQuarters);
  int r1 = modem.waitResponse(2000L);
  if (r1 != 1) {
    Serial.printf("[módem] AT+CNTP=\"%s\",%d: el módem no dio OK (%s) | CGATT=%d\n", server.c_str(), tzQuarters,
                  r1 == 2 ? "ERROR" : "sin respuesta", attached);
    return false;
  }

  // 2) sincronizar: contesta OK enseguida y, cuando termina, llega "+CNTP: <codigo>".
  //    Se lee el puerto directo para poder mostrar la respuesta cruda si algo sale mal.
  while (SerialAT.available()) SerialAT.read();      // descarta restos (por ejemplo un "+CNTP:" tardío de un intento anterior)
  modem.sendAT(GF("+CNTP"));
  String rx;
  int p = -1;
  uint32_t t0 = millis();
  while (millis() - t0 < timeoutMs) {
    while (SerialAT.available()) rx += (char)SerialAT.read();
    p = rx.indexOf("+CNTP: ");
    if (p >= 0 && rx.indexOf('\n', p) >= 0) break;   // llegó la línea completa
    if (rx.indexOf("ERROR") >= 0) break;
    delay(20);
  }
  Serial.printf("[módem] AT+CNTP (%s): CGATT=%d | %lu ms | respuesta=\"%s\"\n", server.c_str(), attached,
                (unsigned long)(millis() - t0), escRaw(rx).c_str());
  if (rx.indexOf("+CMTI:") >= 0) { storedPollReq = true; storedPollReqMs = millis(); }   // llego un SMS mientras tanto
  if (p < 0 || rx.indexOf('\n', p) < 0) return false;
  String line = rx.substring(p + 7);
  line.trim();
  code = line.toInt();

  // 3) leer la hora que quedo en el reloj del modem
  modemGetNetworkTime(cclk);
  return true;
}

void modemSendRawAT(const String &cmd) {
  SerialAT.print(cmd);
  SerialAT.print("\r\n");
}

// Lee del puerto hasta ver ok1/ok2, "ERROR", el caracter 'stop' (0 = ninguno) o que venza el tiempo.
static bool atReadUntil(String &resp, uint32_t timeoutMs, const char *ok1, const char *ok2, char stop) {
  uint32_t t0 = millis();
  while ((uint32_t)(millis() - t0) < timeoutMs) {
    while (SerialAT.available()) {
      char c = SerialAT.read();
      resp += c;
      if (stop && c == stop) return true;
      if (resp.length() > 4096) resp.remove(0, 1024);     // tope de seguridad (payload MQTT puede ser grande)
    }
    if (ok1 && resp.indexOf(ok1) >= 0) return true;
    if (ok2 && resp.indexOf(ok2) >= 0) return true;
    if (resp.indexOf("ERROR") >= 0) return false;
    delay(3);
  }
  return false;
}

bool modemAt(const String &cmd, uint32_t timeoutMs, String &resp, const char *ok1, const char *ok2) {
  resp = "";
  SerialAT.print("AT");
  SerialAT.print(cmd);
  SerialAT.print("\r\n");
  bool ok = atReadUntil(resp, timeoutMs, ok1, ok2, 0);
  replayUrcs(resp);                 // +CMTI de un SMS, avisos +CMQTTRX, etc. no se pierden
  return ok;
}

bool modemAtData(const String &cmd, const String &data, uint32_t timeoutMs, String &resp, const char *ok) {
  resp = "";
  SerialAT.print("AT");
  SerialAT.print(cmd);
  SerialAT.print("\r\n");
  String pr;
  if (!atReadUntil(pr, 5000, nullptr, nullptr, '>')) { resp = pr; replayUrcs(pr); return false; }
  SerialAT.print(data);
  bool okSeen = atReadUntil(resp, timeoutMs, ok, nullptr, 0);
  replayUrcs(resp);
  return okSeen;
}

// ---------- Audio en llamada ----------
bool modemUploadFile(const String &modemPath, const uint8_t *data, size_t len) {
  // Borrado previo para sobrescribir limpio (CFTRANRX no pisa un archivo existente).
  // FSDEL trabaja con el NOMBRE a secas en el directorio actual (C:/), no con el prefijo de unidad.
  String fname = modemPath;
  int slash = fname.lastIndexOf('/');
  if (slash >= 0) fname = fname.substring(slash + 1);   // "C:/test.wav" -> "test.wav"
  String pre;
  modemAt("+FSDEL=" + fname, 3000, pre);                // se ignora el resultado (si no existia, da ERROR, no importa)
  String pr;
  SerialAT.print("AT+CFTRANRX=\"");
  SerialAT.print(modemPath);
  SerialAT.print("\",");
  SerialAT.print(len);
  SerialAT.print("\r\n");
  if (!atReadUntil(pr, 5000, nullptr, nullptr, '>')) { replayUrcs(pr); return false; }  // espera el prompt ">"
  size_t sent = 0;
  while (sent < len) {
    size_t chunk = len - sent; if (chunk > 512) chunk = 512;
    SerialAT.write(data + sent, chunk);
    SerialAT.flush();
    sent += chunk;
    delay(2);                         // respiro para no saturar el buffer del modem
  }
  String resp;
  bool ok = atReadUntil(resp, 15000, "OK", nullptr, 0);
  replayUrcs(resp);
  return ok;
}

bool modemCallPlayFile(const String &number, const String &modemPath, uint32_t answerTimeoutMs, uint32_t playTimeoutMs) {
  String resp;
  SerialAT.print("ATD");            // llamada de voz: termina en ';'
  SerialAT.print(number);
  SerialAT.print(";\r\n");
  if (!atReadUntil(resp, 10000, "OK", "ERROR", 0)) { replayUrcs(resp); return false; }
  replayUrcs(resp);

  // esperar atencion ("VOICE CALL: BEGIN") o fin ("NO CARRIER"/"BUSY"/"NO ANSWER")
  String ev;
  atReadUntil(ev, answerTimeoutMs, "VOICE CALL: BEGIN", "NO CARRIER", 0);
  bool answered = ev.indexOf("VOICE CALL: BEGIN") >= 0;
  replayUrcs(ev);
  if (!answered) { String h; modemAt("+CHUP", 3000, h); return false; }

  delay(2000);   // pausa corta tras atender antes de reproducir (que el que atiende lo escuche cuanto antes)

  // reproducir al remoto (modo 1 = remoto, 0 = una vez)
  if (!modemAt("+CCMXPLAY=\"" + modemPath + "\",1,0", 5000, resp, "OK")) { String h; modemAt("+CHUP", 3000, h); return false; }

  // esperar fin de la reproduccion (o que corten)
  String done;
  atReadUntil(done, playTimeoutMs, "audio play stop", "NO CARRIER", 0);
  replayUrcs(done);

  { String st; modemAt("+CCMXSTOP", 2000, st); }   // cierra el canal de audio prolijo (reduce el ruido al cortar)
  delay(1200);                                     // un momento tras el audio antes de colgar

  // colgar (reintento por el quirk de CHUP del A7670G)
  String h;
  if (!modemAt("+CHUP", 3000, h, "OK", "NO CARRIER")) modemAt("+CHUP", 3000, h);
  return true;
}

// ---------- Llamada de voz ASINCRONA ----------
// Las URC (VOICE CALL: BEGIN/END, NO CARRIER, BUSY, fin de audio, DTMF) las captura voiceHandleUrc()
// desde modemProcess(); aqui solo se envian comandos cortos y se consulta el estado.
bool modemCallDial(const String &number) {
  if (!_ready || mcBusy) return false;
  mcReset();
  mcBusy     = true;              // a partir de aca modemIsIdle() = false para los demas modulos
  mcState    = MCALL_DIALING;
  mcAnswered = false;
  mcPlayDone = false;
  mcLastDtmf = -1;
  String resp;
  SerialAT.print("ATD");          // llamada de voz: termina en ';'
  SerialAT.print(number);
  SerialAT.print(";\r\n");
  bool ok = atReadUntil(resp, 10000, "OK", "ERROR", 0);
  replayUrcs(resp);
  if (!ok || resp.indexOf("ERROR") >= 0) { mcReset(); return false; }   // el modem no acepto la llamada
  if (mcState == MCALL_DIALING) mcState = MCALL_RINGING;                 // (una URC pudo adelantarlo)
  return true;
}

ModemCallState modemCallPoll() {
  if (mcState == MCALL_PLAYING && mcPlayDone) return MCALL_PLAY_DONE;
  return mcState;
}

bool modemCallPlay(const String &modemPath) {
  if (!mcBusy || !mcAnswered) return false;
  mcPlayDone = false;
  String resp;
  bool ok = modemAt("+CCMXPLAY=\"" + modemPath + "\",1,0", 6000, resp, "OK");
  if (ok) mcState = MCALL_PLAYING;
  return ok;
}

// Cierra el canal de audio prolijo al TERMINAR una reproduccion (sin colgar la llamada). Evita el "chasquido"
// que mete el modem al llegar al fin del archivo. Se llama tras cada play; si no hay llamada activa, no hace nada.
void modemCallStopAudio() {
  if (!mcBusy) return;
  String st; modemAt("+CCMXSTOP", 2000, st);
}

bool modemCallHangup() {
  if (!mcBusy) { mcState = MCALL_IDLE; return true; }
  { String st; modemAt("+CCMXSTOP", 2000, st); }                         // cierra el canal de audio prolijo
  String h;
  if (!modemAt("+CHUP", 3000, h, "OK", "NO CARRIER")) modemAt("+CHUP", 3000, h);   // quirk de CHUP del A7670G
  mcReset();
  return true;
}

bool modemCallBusy()        { return mcBusy; }
int  modemCallLastDtmf()    { return mcLastDtmf; }
void modemCallResetDtmf()   { mcLastDtmf = -1; }

Stream &modemSerial() { return SerialAT; }
