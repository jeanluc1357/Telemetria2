#include "mqtt_cell.h"
#include "config.h"
#include "modem.h"
#include "mqtt_tb.h"       // tbRpcEnqueue()
#include "voice_engine.h"  // voiceBusy(): pausar los datos durante una llamada de voz
#include <Arduino.h>

#if MQTT_CELL_ENABLED

#define RPC_REQ_PREFIX "v1/devices/me/rpc/request/"
#define RPC_SUB_TOPIC  "v1/devices/me/rpc/request/+"

// ---------- Configuracion ----------
static String   host_, token_, clientId_;
static uint16_t port_ = 0;

// ---------- Estado ----------
enum Phase { P_IDLE, P_CONNECTING, P_READY, P_HOLDOFF };
static Phase    phase = P_IDLE;
static bool     want = false;
static bool     serviceStarted = false;     // AT+CMQTTSTART hecho (persiste mientras no se reinicie)
static int      step = 0;
static uint32_t holdUntil = 0;
static volatile bool lost = false;
static String   lastErr;
static uint32_t connectedSince = 0;
static uint32_t pubOk = 0, pubFail = 0;

// ---------- Recepcion (RPC) por URC +CMQTTRX... ----------
// Reconstruye topic y payload a partir de las lineas +CMQTTRXTOPIC / +CMQTTRXPAYLOAD. Se asume que el topic y
// el payload (JSON corto de un RPC) no traen saltos de linea, que es el caso de ThingsBoard.
static int    rxState = 0;       // 0 inactivo, 1 en curso, 2 proxima linea = topic, 3 proxima linea = payload
static String rxTopic, rxPayload;

static bool cellUrc(const String &line) {
  if (line.startsWith("+CMQTTRXSTART"))   { rxTopic = ""; rxPayload = ""; rxState = 1; return true; }
  if (line.startsWith("+CMQTTRXTOPIC"))   { rxState = 2; return true; }
  if (line.startsWith("+CMQTTRXPAYLOAD")) { rxState = 3; return true; }
  if (line.startsWith("+CMQTTRXEND")) {
    if (rxTopic.startsWith(RPC_REQ_PREFIX)) tbRpcEnqueue(rxTopic, rxPayload);
    rxState = 0;
    return true;
  }
  if (rxState == 2) { rxTopic = line;   rxState = 1; return true; }
  if (rxState == 3) { rxPayload = line; rxState = 1; return true; }
  if (line.startsWith("+CMQTTCONNLOST") || line.startsWith("+CMQTTNONET")) { lost = true; return true; }
  if (line.startsWith("+CMQTTPING")) return true;
  return false;
}

// ---------- API ----------
void cellBegin() {
  modemSetUrcHook(cellUrc);
}

void cellConfig(const String &host, uint16_t port, const String &token, const String &clientId) {
  host_ = host;
  port_ = port;
  token_ = token;
  clientId_ = clientId + "-c";        // distinto del cliente por red (evita choques de client-id en ThingsBoard)
}

void cellStart() { want = true; }

// Muestra en la consola el crudo de una respuesta del modem, en una linea y acotado (para depurar el canal celular)
static String esc(const String &s, size_t maxLen = 140) {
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

static void teardownQuiet() {
  String resp;
  if (modemIsReady() && modemIsIdle()) {
    modemAt("+CMQTTDISC=0,60", 8000, resp, "+CMQTTDISC:", "OK");
    modemAt("+CMQTTREL=0", 3000, resp, "OK");
  }
  phase = P_IDLE;
}

void cellStop() {
  if (!want && phase == P_IDLE) return;
  want = false;
  teardownQuiet();
}

bool cellConnected() { return phase == P_READY && !lost; }

static void holdoff(const String &why, uint32_t ms = 20000) {
  lastErr = why;
  holdUntil = millis() + ms;
  phase = P_HOLDOFF;
  Serial.printf("[celular MQTT] %s (se reintenta en %lu s)\n", why.c_str(), (unsigned long)(ms / 1000));
}

// Un paso del arranque por vuelta (cada uno exige el modem libre). Cada comando se muestra en la consola.
static void connectStep() {
  String resp;
  bool ok;
  switch (step) {
    case 0:   // datos moviles adjuntos
      ok = modemAt("+CGATT=1", 15000, resp, "OK");
      Serial.printf("[celular MQTT] CGATT=1: %s | %s\n", ok ? "OK" : "FALLO", esc(resp).c_str());
      if (!ok) { holdoff("no se pudieron activar los datos móviles (CGATT)"); return; }
      step++;
      return;
    case 1:   // servicio MQTT iniciado (una vez) y, ANTES de adquirir el cliente, configurar el contexto SSL 0
      if (!serviceStarted) {
        ok = modemAt("+CMQTTSTART", 15000, resp, "+CMQTTSTART:", "OK");
        Serial.printf("[celular MQTT] CMQTTSTART: %s | %s\n", ok ? "OK" : "FALLO/ya iniciado", esc(resp).c_str());
        serviceStarted = true;         // si ya estaba iniciado, el modem responde ERROR: se sigue igual
      }
#if MQTT_CELL_TLS
      ok = modemAt("+CSSLCFG=\"sslversion\",0,4", 3000, resp, "OK");            // TLS 1.0-1.2
      Serial.printf("[celular MQTT] CSSLCFG sslversion: %s | %s\n", ok ? "OK" : "FALLO", esc(resp).c_str());
      ok = modemAt(String("+CSSLCFG=\"authmode\",0,") + String(MQTT_CELL_TLS_VERIFY ? 2 : 0), 3000, resp, "OK");
      Serial.printf("[celular MQTT] CSSLCFG authmode=%d: %s | %s\n", MQTT_CELL_TLS_VERIFY ? 2 : 0, ok ? "OK" : "FALLO", esc(resp).c_str());
      modemAt("+CSSLCFG=\"ignorelocaltime\",0,1", 3000, resp, "OK");            // no rechazar por hora/fecha
      modemAt("+CSSLCFG=\"enableSNI\",0,1", 3000, resp, "OK");                  // SNI (mejor esfuerzo)
#endif
      step++;
      return;
    case 2:   // soltar cualquier sesion previa y adquirir el cliente
      modemAt("+CMQTTDISC=0,60", 8000, resp, "+CMQTTDISC:", "OK");     // por si quedo conectada de antes
      modemAt("+CMQTTREL=0", 3000, resp, "OK");                        // por si quedo adquirido de antes
      ok = modemAt(String("+CMQTTACCQ=0,\"") + clientId_ + "\"," + String(MQTT_CELL_TLS ? 1 : 0), 6000, resp, "OK");
      Serial.printf("[celular MQTT] CMQTTACCQ: %s | %s\n", ok ? "OK" : "FALLO", esc(resp).c_str());
      if (!ok) { holdoff("el módem no adquirió el cliente MQTT (CMQTTACCQ): " + esc(resp, 60)); return; }
      step++;
      return;
    case 3:   // asociar el contexto SSL 0 (ya configurado) a la sesion MQTT
#if MQTT_CELL_TLS
      ok = modemAt("+CMQTTSSLCFG=0,0", 3000, resp, "OK");
      Serial.printf("[celular MQTT] CMQTTSSLCFG=0,0: %s | %s\n", ok ? "OK" : "FALLO", esc(resp).c_str());
#endif
      step++;
      return;
    case 4: {  // conectar
      uint16_t p = port_;
#if MQTT_CELL_PORT
      p = MQTT_CELL_PORT;                    // puerto propio del canal celular (diagnostico)
#endif
      String url = String("tcp://") + host_ + ":" + String((unsigned)p);
      // ThingsBoard: usuario = token de acceso, sin contraseña. Este firmware (A7670M7_F) rechaza con "ERROR"
      // el comando si se le pasa una contraseña vacia ("")  ->  se manda SOLO el usuario cuando no hay contraseña.
      String cmd = String("+CMQTTCONNECT=0,\"") + url + "\"," + String(MQTT_CELL_KEEPALIVE) + ",1";
      if (token_.length()) cmd += String(",\"") + token_ + "\"";
      ok = modemAt(cmd, 20000, resp, "+CMQTTCONNECT:");
      Serial.printf("[celular MQTT] CMQTTCONNECT %s: %s | %s\n", url.c_str(), ok ? "respondió" : "sin respuesta/ERROR", esc(resp).c_str());
      if (!ok || resp.indexOf("+CMQTTCONNECT: 0,0") < 0) {
        holdoff("no conectó a ThingsBoard por celular (ver consola): " + esc(resp, 60));
        return;
      }
      step++;
      return;
    }
    case 5: {  // suscripcion a los pedidos del panel (RPC); si falla, igual sirve para enviar
      String t = RPC_SUB_TOPIC;
      modemAtData(String("+CMQTTSUBTOPIC=0,") + String(t.length()) + ",1", t, 5000, resp, "OK");
      ok = modemAt("+CMQTTSUB=0", 10000, resp, "+CMQTTSUB:");
      Serial.printf("[celular MQTT] CMQTTSUB: %s | %s\n", ok ? "OK" : "FALLO (no recibirá comandos del panel)", esc(resp).c_str());
      step++;
      return;
    }
    default:
      phase = P_READY;
      lost = false;
      connectedSince = millis();
      Serial.println("[celular MQTT] conectado a ThingsBoard por datos móviles");
      return;
  }
}

void cellProcess() {
  if (!want) { if (phase != P_IDLE && phase != P_HOLDOFF) phase = P_IDLE; return; }
  if (!modemIsReady()) return;
  // Una sesión MQTT abierta sobre el enlace de datos del celular CUELGA el módem durante el CSFB de una
  // llamada de voz (comprobado en banco: por WiFi, sin sesión en el celular, la voz anda 100%). Por eso,
  // al EMPEZAR una campaña de voz se CIERRA la sesión (antes de llamar) y no se toca el módem con datos
  // mientras dura. Al terminar, se reconecta con una sesión fresca.
  static bool wasVoiceBusy = false;
  if (voiceBusy()) {
    if (!wasVoiceBusy) {
      wasVoiceBusy = true;
      if (phase == P_READY) { Serial.println("[celular MQTT] campaña de voz: se cierra la sesión MQTT antes de llamar"); lost = false; teardownQuiet(); }
    }
    return;   // mientras dura la campaña, no se hace nada de datos por celular
  }
  if (wasVoiceBusy) { wasVoiceBusy = false; Serial.println("[celular MQTT] fin de campaña de voz: reconectando"); }
  uint32_t now = millis();

  if (phase == P_HOLDOFF) {
    if ((int32_t)(now - holdUntil) < 0) return;
    phase = P_CONNECTING;
    step = 0;
  }
  if (phase == P_IDLE) { phase = P_CONNECTING; step = 0; }

  if (phase == P_CONNECTING) {
    if (!modemIsIdle()) return;
    connectStep();
    return;
  }
  if (phase == P_READY && lost) {
    lost = false;
    teardownQuiet();
    holdoff("el operador cortó la conexión MQTT");
  }
}

bool cellPublish(const char *topic, const String &payload, int qos) {
  if (phase != P_READY || lost) return false;
  if (voiceBusy()) return false;    // no publicar por celular durante una campaña de voz (ver cellProcess)
  // Espera corta a que el modem quede libre (puede estar leyendo un SMS); si no, se omite esta publicacion
  uint32_t t0 = millis();
  while (!modemIsIdle() && (uint32_t)(millis() - t0) < 1000UL) delay(5);
  if (!modemIsIdle()) return false;

  String resp;
  String tp = topic;
  if (!modemAtData(String("+CMQTTTOPIC=0,") + String(tp.length()), tp, 5000, resp, "OK")) { pubFail++; return false; }
  if (!modemAtData(String("+CMQTTPAYLOAD=0,") + String(payload.length()), payload, 8000, resp, "OK")) { pubFail++; return false; }
  if (!modemAt(String("+CMQTTPUB=0,") + String(qos) + "," + String(MQTT_CELL_PUB_TIMEOUT),
               (uint32_t)MQTT_CELL_PUB_TIMEOUT * 1000UL + 5000UL, resp, "+CMQTTPUB:")) { pubFail++; return false; }
  if (resp.indexOf("+CMQTTPUB: 0,0") < 0) {       // error de publicacion: puede ser conexion caida
    pubFail++;
    if (resp.indexOf("+CMQTTPUB: 0,") >= 0) lost = true;
    return false;
  }
  pubOk++;
  return true;
}

const char *cellStateText() {
  switch (phase) {
    case P_IDLE:       return want ? "iniciando" : "apagado";
    case P_CONNECTING: return "conectando";
    case P_READY:      return lost ? "conexión perdida" : "conectado";
    case P_HOLDOFF:    return "esperando para reintentar";
  }
  return "?";
}

void cellPrintStatus(Print &out) {
  out.printf("Celular (datos móviles) MQTT: %s\n", cellStateText());
  if (phase == P_READY) out.printf("Conectado hace %lu min | publicados %lu, fallidos %lu\n",
                                   (unsigned long)((millis() - connectedSince) / 60000UL), (unsigned long)pubOk, (unsigned long)pubFail);
  else if (lastErr.length()) out.printf("Último problema: %s\n", lastErr.c_str());
}

#else  // MQTT_CELL_ENABLED == 0
void cellBegin() {}
void cellConfig(const String &, uint16_t, const String &, const String &) {}
void cellStart() {}
void cellStop() {}
bool cellConnected() { return false; }
bool cellPublish(const char *, const String &, int) { return false; }
void cellProcess() {}
void cellPrintStatus(Print &out) { out.print("Celular MQTT: deshabilitado (MQTT_CELL_ENABLED 0)\n"); }
const char *cellStateText() { return "deshabilitado"; }
#endif
