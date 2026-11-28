#pragma once
/*
  Modulo del modem A7670: arranque, SIM, red, SMS (envio y recepcion).
  No conoce la SD ni las alertas: avisa de lo que pasa mediante un
  "manejador de eventos" que se registra con modemSetEventHandler().
*/
#include <Arduino.h>

enum ModemStatus {
  MODEM_STATUS_OK = 0,
  MODEM_ERR_NO_AT,         // el modem no responde a comandos AT
  MODEM_ERR_SIM,           // SIM ausente, bloqueada o PIN incorrecto
  MODEM_ERR_REG_DENIED,    // registro rechazado por la red
  MODEM_ERR_REG_TIMEOUT    // no se registro en el tiempo limite
};

// event: nombre corto (ej "SMS_RECIBIDO"), detail: texto, isError: true si es un error
typedef void (*ModemEventFn)(const String &event, const String &detail, bool isError);

void modemSetEventHandler(ModemEventFn fn);

// Se llama por cada SMS recibido y decodificado (texto en UTF-8). isPart = es una parte de un mensaje largo.
// El manejador debe ser rapido y NO enviar SMS ni consultar al modem desde aqui (esta dentro de la lectura
// del puerto): lo habitual es encolar el mensaje y procesarlo despues desde loop().
typedef void (*ModemSmsFn)(const String &sender, const String &text, bool isPart);
void modemSetSmsHandler(ModemSmsFn fn);

// Enciende el modem, espera SIM y red y configura los SMS. Con limites de tiempo.
ModemStatus modemInit();
const char *modemStatusText(ModemStatus s);

bool modemIsReady();                 // true si modemInit() termino bien
int  modemSignalQuality();
int  csqToDbm(int csq);              // CSQ (0..31) -> dBm (-113..-51); 0 si el CSQ no es valido (99 = desconocido)
String modemGetOwnNumber();         // numero propio de la SIM via AT+CNUM ("" si no esta grabado o el modem no esta libre)

// Envia un SMS. El texto va en UTF-8 (acentos, ñ, emojis). La codificacion se elige sola,
// como en un celular: GSM de 7 bits si todo el texto entra (la ñ entra), UCS2 si no (á, é, ó, emojis).
// Los textos largos se parten en varias partes (hasta SMS_MAX_PARTS).
// Emite el evento SMS_TX o SMS_TX_FALLO.
bool modemSendSms(const String &dest, const String &text);

// Llamar en cada vuelta de loop(): lee el modem y procesa SMS entrantes
void modemProcess();

// Llamar desde loop(): lee, procesa y borra los SMS que el módem guardó (tras el aviso +CMTI y cada SMS_STORED_POLL_MS)
void modemPollStoredSms();

// Llamar desde loop(): si el módem no contesta AT durante MODEM_DEAD_RESTART_MS seguidos, reinicia el ESP32
void modemWatchdog();

// true si no hay datos a medio recibir (es seguro consultar al modem por AT)
bool modemIsIdle();
bool modemAlive(uint32_t timeoutMs);   // espera hasta timeoutMs a que el modem conteste AT (true = responde)

// Hora que la red celular le informo al modem (NITZ), tal como la devuelve AT+CCLK?:
// "aa/mm/dd,hh:mm:ss+zz" (zz = zona horaria en cuartos de hora). Devuelve false si no la entrega.
// Si la red no informo la hora, el modem devuelve una fecha por defecto (anio < 2024):
// quien la use debe validarla.
bool modemGetNetworkTime(String &raw);

// Sincroniza el reloj del modem con un servidor NTP usando los datos moviles (AT+CNTP) y lee la hora con
// AT+CCLK?. Es BLOQUEANTE (hasta timeoutMs). Devuelve true si el modem informo un resultado: 'code' es el valor
// de "+CNTP: <code>" (0 = ok en la familia A76xx) y 'cclk' la hora tal como la devuelve AT+CCLK?
// (el modem la guarda con la zona horaria tzQuarters, en cuartos de hora; con 0 queda en UTC).
bool modemNtpSync(const String &server, int tzQuarters, uint32_t timeoutMs, int &code, String &cclk);

// Manda un comando AT tal cual (para la consola)
void modemSendRawAT(const String &cmd);

// Puerto serie del modem (lo usa el modulo GPS)
Stream &modemSerial();

// ---------- AT generico (para el cliente MQTT por datos moviles) ----------
// Llamar SOLO cuando modemIsIdle() es true (toman el puerto un momento). Las lineas no solicitadas que
// lleguen mezcladas (por ejemplo +CMTI de un SMS, o los avisos +CMQTTRX) se reprocesan igual que siempre.
//
// modemAt: envia "AT"+cmd y espera hasta ver ok1 (u ok2) o "ERROR" o que venza timeoutMs. 'resp' recibe el crudo.
bool modemAt(const String &cmd, uint32_t timeoutMs, String &resp, const char *ok1 = "OK", const char *ok2 = nullptr);
// modemAtData: envia "AT"+cmd, espera el prompt ">", envia 'data' y espera 'ok'. Para AT+CMQTTTOPIC/PAYLOAD/etc.
bool modemAtData(const String &cmd, const String &data, uint32_t timeoutMs, String &resp, const char *ok = "OK");

// Gancho para procesar lineas no solicitadas propias (por ejemplo +CMQTTRX...). Devuelve true si la consumio.
void modemSetUrcHook(bool (*fn)(const String &line));

// ---------- Audio en llamada (motor de alarmas por voz) ----------
// Llamar SOLO con modemIsIdle() == true.
// Sube 'len' bytes CRUDOS al filesystem del modem (ej "C:/test.wav") con AT+CFTRANRX. true si el modem acepto.
bool modemUploadFile(const String &modemPath, const uint8_t *data, size_t len);
// BLOQUEANTE (prueba de banco): llama por voz a 'number', espera atencion, reproduce 'modemPath' al remoto y cuelga.
// El motor real (voice_engine) usa la API asincrona de abajo.
bool modemCallPlayFile(const String &number, const String &modemPath, uint32_t answerTimeoutMs, uint32_t playTimeoutMs);

// ---------- Llamada de voz ASINCRONA (la usa voice_engine) ----------
// No bloquea: se avanza desde loop(). Mientras hay una llamada en curso, modemIsIdle() devuelve false,
// asi el envio de SMS, el sondeo de SMS guardados, el watchdog y el cliente MQTT esperan su turno.
enum ModemCallState {
  MCALL_IDLE = 0,    // libre
  MCALL_DIALING,     // ATD enviado, esperando aceptacion del comando
  MCALL_RINGING,     // llamando, aun sin atender
  MCALL_ANSWERED,    // atendieron ("VOICE CALL: BEGIN")
  MCALL_PLAYING,     // reproduciendo el audio
  MCALL_PLAY_DONE,   // termino de reproducir
  MCALL_ENDED,       // la llamada termino (cortaron) luego de atender
  MCALL_NO_ANSWER,   // no atendieron / no hubo portadora
  MCALL_BUSY,        // ocupado
  MCALL_FAILED       // el modem rechazo el comando de llamada
};

bool           modemCallDial(const String &number);   // inicia la llamada (solo si modemIsReady() y no hay otra). false si no pudo
ModemCallState modemCallPoll();                        // estado actual (se actualiza con las URC que llegan por modemProcess)
bool           modemCallPlay(const String &modemPath); // en MCALL_ANSWERED: arranca la reproduccion al remoto
void           modemCallStopAudio();                   // cierra el canal de audio al terminar un play (evita el chasquido del modem) sin colgar
bool           modemCallHangup();                      // cierra el audio y cuelga; vuelve a MCALL_IDLE
bool           modemCallBusy();                        // true si hay una llamada tomando el modem
int            modemCallLastDtmf();                    // ultimo digito DTMF recibido (-1 si ninguno); char '0'..'9','*','#','A'..'D'
void           modemCallResetDtmf();                   // olvida el ultimo DTMF
