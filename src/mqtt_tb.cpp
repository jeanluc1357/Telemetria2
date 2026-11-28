#include "mqtt_tb.h"
#include "config.h"
#include "commands.h"
#include "io_expander.h"
#include "input_cfg.h"
#include "cfg_store.h"
#include "alarm_engine.h"
#include "device_info.h"
#include "modem.h"
#include "gps.h"
#include "sd_log.h"
#include "alerts.h"
#include "time_sync.h"
#include "wifi_sta.h"
#include "mqtt_cell.h"
#include "battery.h"
#include <Network.h>
#include <Preferences.h>
#include <sys/time.h>
#include "mqtt_client.h"
#include "esp_crt_bundle.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

#define T_TELEMETRY  "v1/devices/me/telemetry"
#define T_ATTRIBUTES "v1/devices/me/attributes"
#define T_RPC_REQ    "v1/devices/me/rpc/request/"
#define T_RPC_RESP   "v1/devices/me/rpc/response/"

#if MQTT_CELL_ENABLED
  #define CELL_POSSIBLE() (modemIsReady() && devCell())   // datos moviles para ThingsBoard habilitados (runtime, devCell)
#else
  #define CELL_POSSIBLE() (false)
#endif

static TbEventFn _evFn = nullptr;
void tbSetEventHandler(TbEventFn fn) { _evFn = fn; }
static void emit(const String &event, const String &detail, bool isError) {
  if (_evFn) _evFn(event, detail, isError);
}

// =====================================================================
//  Transporte por RED (Ethernet / WiFi): cliente esp-mqtt sobre lwIP
// =====================================================================
static esp_mqtt_client_handle_t cli = nullptr;
static volatile bool lwipUp = false;
static volatile bool lwipEverUp = false;   // la conexion por red (LWIP) llego a conectar a ThingsBoard alguna vez en este intento
static volatile int  lastErrType = 0, lastConnRc = 0, lastTlsErr = 0;

struct RpcItem { char id[16]; char payload[TB_RPC_MAX_LEN]; };
static QueueHandle_t rpcQ = nullptr;

static String host_, token_, uri_, clientId_;
static uint16_t port_ = TB_PORT;
static uint16_t periodMin_ = TB_PERIOD_MS / 60000UL;   // intervalo del reporte periodico, en minutos (0 = desactivado)

static void rpcPush(const char *id, size_t idLen, const char *payload, size_t plen) {
  if (!rpcQ || idLen == 0 || idLen >= sizeof(((RpcItem *)0)->id)) return;
  RpcItem it;
  memcpy(it.id, id, idLen);
  it.id[idLen] = 0;
  size_t n = plen < sizeof(it.payload) - 1 ? plen : sizeof(it.payload) - 1;
  memcpy(it.payload, payload, n);
  it.payload[n] = 0;
  xQueueSend(rpcQ, &it, 0);
}

void tbRpcEnqueue(const String &topic, const String &payload) {
  const size_t pre = sizeof(T_RPC_REQ) - 1;
  if (topic.length() <= pre || strncmp(topic.c_str(), T_RPC_REQ, pre) != 0) return;
  rpcPush(topic.c_str() + pre, topic.length() - pre, payload.c_str(), payload.length());
}

static void onMqttEvent(void *, esp_event_base_t, int32_t eventId, void *data) {
  esp_mqtt_event_handle_t ev = (esp_mqtt_event_handle_t)data;
  switch ((esp_mqtt_event_id_t)eventId) {
    case MQTT_EVENT_CONNECTED:
      lwipUp = true;
      lwipEverUp = true;
      esp_mqtt_client_subscribe(ev->client, T_RPC_REQ "+", 1);
      break;
    case MQTT_EVENT_DISCONNECTED:
      lwipUp = false;
      break;
    case MQTT_EVENT_DATA: {
      if (ev->current_data_offset != 0 || ev->data_len != ev->total_data_len) break;
      const size_t pre = sizeof(T_RPC_REQ) - 1;
      if (ev->topic_len <= (int)pre || strncmp(ev->topic, T_RPC_REQ, pre) != 0) break;
      rpcPush(ev->topic + pre, (size_t)ev->topic_len - pre, ev->data, (size_t)ev->data_len);
      break;
    }
    case MQTT_EVENT_ERROR:
      if (ev->error_handle) {
        lastErrType = ev->error_handle->error_type;
        lastConnRc  = ev->error_handle->connect_return_code;
        lastTlsErr  = ev->error_handle->esp_tls_last_esp_err;
      }
      break;
    default: break;
  }
}

static bool lwipPub(const char *topic, const String &json, int qos) {
  if (!cli || !lwipUp) return false;
  return esp_mqtt_client_enqueue(cli, topic, json.c_str(), (int)json.length(), qos, 0, true) >= 0;
}

static void lwipStop() {
  if (!cli) return;
  esp_mqtt_client_stop(cli);
  esp_mqtt_client_destroy(cli);
  cli = nullptr;
  lwipUp = false;
  lwipEverUp = false;
}

static void lwipStart() {
  lwipStop();
  lwipEverUp = false;
  if (token_.length() == 0 || host_.length() == 0) return;
  uri_ = String(TB_TLS ? "mqtts://" : "mqtt://") + host_ + ":" + String((unsigned)port_);
  esp_mqtt_client_config_t cfg = {};
  cfg.broker.address.uri = uri_.c_str();
#if TB_TLS
  cfg.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
#endif
  cfg.credentials.username = token_.c_str();
  cfg.credentials.client_id = clientId_.c_str();
  cfg.session.keepalive = 60;
  cfg.network.reconnect_timeout_ms = 15000;
  cfg.network.timeout_ms = 15000;
  cfg.task.stack_size = 8192;
  cfg.buffer.size = 2048;
  cfg.outbox.limit = 32 * 1024;
  cli = esp_mqtt_client_init(&cfg);
  if (!cli) { emit("MQTT_FALLO", "no se pudo crear el cliente MQTT", true); return; }
  esp_mqtt_client_register_event(cli, (esp_mqtt_event_id_t)ESP_EVENT_ANY_ID, onMqttEvent, nullptr);
  esp_mqtt_client_start(cli);
  Serial.printf("ThingsBoard (red): conectando a %s\n", uri_.c_str());
}

// =====================================================================
//  Administrador: elige el canal (Ethernet > WiFi > datos moviles)
// =====================================================================
enum Tx { TX_NONE, TX_LWIP, TX_CELL };
static Tx       activeTx = TX_NONE;
static uint32_t lwipStartMs = 0;
static bool     lanBlocked = false;        // la red local tiene IP pero no llega a ThingsBoard (firewall)
static uint32_t lanBlockedMs = 0;
static bool     mgrConnected = false;
static uint32_t connectedSince = 0, disconnectedSince = 0;
static uint32_t sentMsgs = 0;
static bool     offlineAlerted = false;

static bool connectedActive() {
  return activeTx == TX_LWIP ? lwipUp : activeTx == TX_CELL ? cellConnected() : false;
}

static bool pubActive(const char *topic, const String &json, int qos) {
  bool ok = activeTx == TX_LWIP ? lwipPub(topic, json, qos)
          : activeTx == TX_CELL ? cellPublish(topic, json, qos) : false;
  if (ok) sentMsgs++;
  return ok;
}

const char *tbChannelName() {
  static String b;
  if (connectedActive()) b = (activeTx == TX_CELL) ? String("Datos móviles") : String(netActiveName());
  else if (activeTx == TX_CELL) b = "Datos móviles (conectando)";
  else if (activeTx == TX_LWIP) b = String(netActiveName()) + " (conectando)";
  else b = "ninguna";
  return b.c_str();
}

// =====================================================================
//  JSON
// =====================================================================
static String jsonEsc(const String &s) {
  String o;
  o.reserve(s.length() + 8);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if (c == '\n') o += "\\n";
    else if (c == '\r') continue;
    else if (c == '\t') o += "\\t";
    else if ((unsigned char)c < 0x20) o += ' ';
    else o += c;
  }
  return o;
}

static String u64str(uint64_t v) {
  char buf[24];
  int i = sizeof(buf) - 1;
  buf[i] = 0;
  do { buf[--i] = (char)('0' + v % 10); v /= 10; } while (v && i > 0);
  return String(&buf[i]);
}

static String withTs(const String &values) {
  if (!timeSyncIsValid()) return "{" + values + "}";
  struct timeval tv;
  gettimeofday(&tv, nullptr);
  uint64_t ms = (uint64_t)tv.tv_sec * 1000ULL + (uint64_t)(tv.tv_usec / 1000);
  return "{\"ts\":" + u64str(ms) + ",\"values\":{" + values + "}}";
}

static bool anyAlarm() { return alarmAnyActive(); }   // estado real del motor de alarmas (cfg_store)

// =====================================================================
//  Configuracion
// =====================================================================
static void loadCfg() {
  host_ = TB_HOST;
  token_ = TB_TOKEN;
  port_ = TB_PORT;
  periodMin_ = TB_PERIOD_MS / 60000UL;
  Preferences p;
  if (p.begin("tb", true)) {
    if (p.isKey("h"))  host_   = p.getString("h", host_);
    if (p.isKey("t"))  token_  = p.getString("t", token_);
    if (p.isKey("p"))  port_   = p.getUShort("p", port_);
    if (p.isKey("pm")) periodMin_ = p.getUShort("pm", periodMin_);
    p.end();
  }
}

static void applyConfigToTransports() {
  cellConfig(host_, port_, token_, clientId_);
}

// Rehace la conexion con la configuracion nueva (token/servidor): apaga ambos canales y deja que el administrador reelija
static void tbReconfigure() {
  if (activeTx == TX_LWIP) lwipStop();
  else if (activeTx == TX_CELL) cellStop();
  activeTx = TX_NONE;
  mgrConnected = false;
  lanBlocked = false;
  applyConfigToTransports();
}

void tbBegin() {
  if (!rpcQ) rpcQ = xQueueCreate(4, sizeof(RpcItem));
  uint64_t mac = ESP.getEfuseMac();
  char id[24];
  snprintf(id, sizeof(id), "tlm-%04X%08lX", (unsigned)((mac >> 32) & 0xFFFF), (unsigned long)(mac & 0xFFFFFFFFUL));
  clientId_ = id;
  Network.begin();
  loadCfg();
  cellBegin();
  applyConfigToTransports();
  disconnectedSince = millis();
}

bool tbConnected() { return connectedActive(); }
String   tbHost()     { return host_; }
uint16_t tbPort()     { return port_; }
bool     tbHasToken() { return token_.length() > 0; }

bool tbSetToken(const String &token, String &msg) {
  String t = token;
  t.trim();
  if (t.length() < 4 || t.length() > 64 || t.indexOf(' ') >= 0) { msg = "Token inválido"; return false; }
  Preferences p;
  if (p.begin("tb", false)) { p.putString("t", t); p.end(); }
  token_ = t;
  tbReconfigure();
  msg = "ThingsBoard: token guardado, conectando";
  return true;
}

bool tbSetHost(const String &host, uint16_t port, String &msg) {
  String h = host;
  h.trim();
  if (h.length() < 3 || h.length() > 64 || h.indexOf(' ') >= 0) { msg = "Servidor inválido"; return false; }
  if (port == 0) port = TB_PORT;
  Preferences p;
  if (p.begin("tb", false)) { p.putString("h", h); p.putUShort("p", port); p.end(); }
  host_ = h;
  port_ = port;
  tbReconfigure();
  msg = "ThingsBoard: servidor " + h + ":" + String((unsigned)port) + ", conectando";
  return true;
}

uint16_t tbPeriodMin() { return periodMin_; }

bool tbSetPeriodMin(uint16_t m, String &msg) {
  if (m > 9999) { msg = "Intervalo inválido (0-9999 min)"; return false; }
  periodMin_ = m;
  Preferences p;
  if (p.begin("tb", false)) { p.putUShort("pm", m); p.end(); }
  msg = m ? ("ThingsBoard: intervalo de reporte = " + String((unsigned)m) + " min")
          : "ThingsBoard: reporte periódico desactivado (intervalo 0)";
  return true;
}

void tbPrintStatus(Print &out) {
  if (token_.length() == 0) { out.print("ThingsBoard: sin token (Mqtt Token <token>)\n"); return; }
  out.printf("ThingsBoard: %s (%s:%u%s)\n", connectedActive() ? "conectado" : "sin conexión", host_.c_str(), (unsigned)port_, TB_TLS ? ", TLS" : "");
  out.printf("Datos por: %s\n", tbChannelName());
  if (periodMin_) out.printf("Intervalo de reporte: %u min\n", (unsigned)periodMin_);
  else            out.print("Intervalo de reporte: desactivado (0)\n");
  if (connectedActive()) out.printf("Conectado hace %lu min | enviados %lu\n", (unsigned long)((millis() - connectedSince) / 60000UL), (unsigned long)sentMsgs);
  else {
    out.printf("Sin conexión hace %lu s%s\n", (unsigned long)((millis() - disconnectedSince) / 1000UL), lanBlocked ? " | red local bloqueada (firewall): usando datos móviles" : "");
    if (lastErrType) out.printf("Último error de red: tipo %d, código %d, TLS 0x%x\n", lastErrType, lastConnRc, lastTlsErr);
  }
  cellPrintStatus(out);
}

// =====================================================================
//  Publicaciones
// =====================================================================
static uint64_t lastIn = 0, lastOut = 0;
static bool     haveLast = false;
static String   lastAttr;

static String ioValues(bool inputs, bool outputs, uint64_t inMask, uint64_t outMask, bool onlyChanged) {
  String v;
  if (inputs) {
    for (uint8_t i = 0; i < ioInputCount(); i++) {
      uint8_t n = i + 1;
      if (n <= CFG_DIGIN_COUNT && !cfgDigIn(n).reporta) continue;   // entrada que no reporta al servidor: no se publica
      bool now = (inMask >> i) & 1;
      if (onlyChanged && haveLast && now == (bool)((lastIn >> i) & 1)) continue;
      if (v.length()) v += ',';
      v += "\"ent" + String((unsigned)n) + "\":" + (now ? "1" : "0");
    }
  }
  if (outputs) {
    for (uint8_t i = 0; i < ioOutputCount(); i++) {
      bool now = (outMask >> i) & 1;
      if (onlyChanged && haveLast && now == (bool)((lastOut >> i) & 1)) continue;
      if (v.length()) v += ',';
      v += "\"sal" + String((unsigned)(i + 1)) + "\":" + (now ? "1" : "0");
    }
  }
  return v;
}

static String attributesJson() {
  String a = "{\"fw\":\"" FW_VERSION "\",\"salida_red\":\"" + String(tbChannelName()) + "\"";
  a += ",\"modelo\":\"" + jsonEsc(devModel()) + "\",\"serie\":\"" + jsonEsc(devSerial()) + "\",\"ubicacion\":\"" + jsonEsc(devLocation()) + "\"";
  IPAddress ip = Network.getDefaultInterface() ? Network.getDefaultInterface()->localIP() : IPAddress();
  a += ",\"ip\":\"" + ip.toString() + "\"";
  for (uint8_t n = 1; n <= ioInputCount(); n++) { if (n <= CFG_DIGIN_COUNT && !cfgDigIn(n).reporta) continue; a += ",\"etq_ent" + String((unsigned)n) + "\":\"" + jsonEsc(inputLabel(n)) + "\""; }
  for (uint8_t n = 1; n <= ioOutputCount(); n++) a += ",\"etq_sal" + String((unsigned)n) + "\":\"" + jsonEsc(outputLabel(n)) + "\"";
  return a + "}";
}

static void publishSnapshot() {
  uint64_t in = ioReadInputs(), out = ioReadOutputs();
  String v = ioValues(true, true, in, out, false);
  v += ",\"alarma\":" + String(anyAlarm() ? 1 : 0);
  v += ",\"estado\":" + String(estadoAnyActive() ? 1 : 0);
  v += ",\"heap\":" + String((unsigned long)ESP.getFreeHeap());
  v += ",\"uptime_s\":" + String((unsigned long)(millis() / 1000UL));
  v += ",\"red\":\"" + String(tbChannelName()) + "\"";
  v += ",\"sd_ok\":" + String(sdIsReady() ? 1 : 0);
  if (modemIsReady() && modemIsIdle()) {
    int sq = modemSignalQuality();
    if (sq >= 0 && sq <= 31) { v += ",\"senal\":" + String(sq); v += ",\"senal_dbm\":" + String(csqToDbm(sq)); }
  }
#if BAT_ENABLED
 #if BAT_INT_ENABLED
  v += ",\"bat_int\":" + String(batInternalV(), 2);
 #endif
 #if BAT_EXT_ENABLED
  if (batExternalPresent()) v += ",\"bat_ext\":" + String(batExternalV(), 1);
 #endif
#endif
  if (pubActive(T_TELEMETRY, withTs(v), 1)) { lastIn = in; lastOut = out; haveLast = true; }
}

static void publishGps() {
  if (!modemIsReady() || !modemIsIdle()) return;
  GpsPosition p;
  if (!gpsGetPosition(p)) return;
  char buf[160];
  snprintf(buf, sizeof(buf), "\"latitude\":%.6f,\"longitude\":%.6f,\"velocidad\":%.1f,\"satelites\":%u",
           p.latitude, p.longitude, p.speedKmh, (unsigned)p.satellites);
  pubActive(T_TELEMETRY, withTs(String(buf)), 1);
}

void tbPublishEvent(const String &event, const String &detail) {
  if (!connectedActive()) return;
  if (event == "SMS_RECIBIDO") return;
  String t = detail.length() ? event + ": " + detail : event;
  if (t.length() > 300) t = t.substring(0, 300);
  pubActive(T_TELEMETRY, withTs("\"evento\":\"" + jsonEsc(t) + "\""), 1);
}

// =====================================================================
//  RPC
// =====================================================================
static bool jsonGet(const char *js, const char *key, String &out) {
  String k = String("\"") + key + "\"";
  const char *p = strstr(js, k.c_str());
  if (!p) return false;
  p += k.length();
  while (*p == ' ' || *p == ':') p++;
  out = "";
  if (*p == '"') {
    p++;
    while (*p && *p != '"') {
      if (*p == '\\' && p[1]) { p++; char c = *p; out += (c == 'n') ? '\n' : (c == 't') ? '\t' : c; }
      else out += *p;
      p++;
    }
    return true;
  }
  int depth = 0;
  while (*p && !(depth == 0 && (*p == ',' || *p == '}'))) {
    if (*p == '{' || *p == '[') depth++;
    if (*p == '}' || *p == ']') depth--;
    out += *p++;
  }
  out.trim();
  return true;
}

static bool truthy(const String &v) {
  String u = v;
  u.toLowerCase();
  return u == "true" || u == "1" || u == "on";
}

static void rpcReply(const char *id, const String &json) {
  pubActive((String(T_RPC_RESP) + id).c_str(), json, 1);
}

static void handleRpc(const RpcItem &it) {
  String method, params;
  if (!jsonGet(it.payload, "method", method)) { rpcReply(it.id, "{\"error\":\"falta method\"}"); return; }
  jsonGet(it.payload, "params", params);

  if (method == "cmd") {
    StringPrint out;
    CmdContext ctx;
    ctx.source = CMD_FROM_MQTT;
    ctx.role = PHONE_ADMIN;
    ctx.pinOk = true;
    ctx.sender = "ThingsBoard";
    sdLogEvent("MQTT_COMANDO", params.substring(0, 60));
    cmdExecute(params, out, ctx);
    String r = out.text;
    if (r.length() > 1500) r = r.substring(0, 1500) + "...";
    rpcReply(it.id, "{\"respuesta\":\"" + jsonEsc(r) + "\"}");
    return;
  }

  int n = 0;
  if (method.startsWith("setSal") || method.startsWith("getSal") || method.startsWith("getEnt")) n = method.substring(6).toInt();

  if (method.startsWith("getEnt")) {
    if (n < 1 || n > ioInputCount()) { rpcReply(it.id, "{\"error\":\"entrada inválida\"}"); return; }
    rpcReply(it.id, ioReadInput((uint8_t)n) ? "true" : "false");
    return;
  }
  if (method.startsWith("getSal")) {
    if (n < 1 || n > ioOutputCount()) { rpcReply(it.id, "{\"error\":\"salida inválida\"}"); return; }
    rpcReply(it.id, ioReadOutput((uint8_t)n) ? "true" : "false");
    return;
  }
  if (method.startsWith("setSal")) {
    if (n < 1 || n > ioOutputCount()) { rpcReply(it.id, "{\"error\":\"salida inválida\"}"); return; }
    uint8_t owner = outputOwner((uint8_t)n);
    if (owner) { rpcReply(it.id, "{\"error\":\"es el LED de " + jsonEsc(inputLabel(owner)) + "\"}"); return; }
    bool v = truthy(params);
    bool ok = ioWriteOutput((uint8_t)n, v);
    if (ok) sdLogEvent("SALIDA", outputLabel((uint8_t)n) + "=" + String(v ? 1 : 0) + " (OUT" + String(n) + ") por ThingsBoard");
    rpcReply(it.id, ioReadOutput((uint8_t)n) ? "true" : "false");
    return;
  }
  rpcReply(it.id, "{\"error\":\"método desconocido\"}");
}

// =====================================================================
//  Aviso de por donde salen los datos
// =====================================================================
static String   lastStableCh;
static String   lastConnCh;            // ultimo canal por el que estuvimos realmente conectados
static uint32_t chOfflineSince = 0;    // cuando pasamos a "sin conexion"
static bool     firstChannelReport = true;
#ifndef TB_CH_BLIP_MS
#define TB_CH_BLIP_MS 30000UL          // reconexion al MISMO canal en menos de esto = parpadeo (no avisa por SMS)
#endif
static void reportChannel() {
  String c = connectedActive() ? ((activeTx == TX_CELL) ? String("Datos móviles") : String(netActiveName()))
                               : String("sin conexión");
  if (c == lastStableCh) return;
  String prev = lastStableCh;
  lastStableCh = c;
  bool connected = connectedActive();
  // Antiparpadeo: si volvemos al mismo canal tras una desconexion breve (p.ej. el CSFB de una llamada de
  // voz), es un parpadeo conocido -> se registra en el log pero NO se avisa por SMS.
  bool blip = false;
  if (connected) {
    if (lastConnCh.length() && c == lastConnCh && chOfflineSince && (uint32_t)(millis() - chOfflineSince) < TB_CH_BLIP_MS) blip = true;
    lastConnCh = c;
  } else {
    chOfflineSince = millis();
  }
  sdLogEvent("TB_CANAL", "datos a ThingsBoard por: " + c + (prev.length() ? " (antes: " + prev + ")" : ""));
  // Por SMS se avisa solo cuando quedo conectado por un canal, no en el primer arranque, y no si es parpadeo
  if (!firstChannelReport && connected && !blip) alertNotice("Datos a ThingsBoard ahora por: " + c);
  firstChannelReport = false;
}

// =====================================================================
//  loop()
// =====================================================================
void tbProcess() {
  uint32_t now = millis();
  if (token_.length() == 0 || host_.length() == 0) return;

  bool lan = netOnline();
  bool cellOk = CELL_POSSIBLE();

  if (lanBlocked && (uint32_t)(now - lanBlockedMs) > TB_LAN_REPROBE_MS) lanBlocked = false;   // reintentar la red local
  if (lwipUp) lanBlocked = false;

  bool lanPref = lan && !lanBlocked;   // se prefiere la red local (Ethernet/WiFi) cuando tiene IP y no esta bloqueada

  if (lanPref) {
    // "Make before break": NO se suelta el celular hasta que la red local REALMENTE conecto a ThingsBoard.
    // Se levanta LWIP en paralelo y, mientras no conecte, se sigue publicando por celular (si hay).
    if (!cli) { lwipStart(); lwipStartMs = now; }
    if (lwipUp) {
      if (activeTx != TX_LWIP) { if (activeTx == TX_CELL) cellStop(); activeTx = TX_LWIP; }
    } else if (!lwipEverUp) {
      // Primer intento por red (todavia no conecto): puente por celular mientras tanto.
      if (cellOk) { if (activeTx != TX_CELL) { activeTx = TX_CELL; cellStart(); } }
      else { if (activeTx == TX_CELL) cellStop(); activeTx = TX_NONE; }
      // Red con IP pero sin llegar a ThingsBoard por TB_LAN_FALLBACK_MS (firewall): se bloquea y se sigue por celular.
      if (cellOk && (uint32_t)(now - lwipStartMs) > TB_LAN_FALLBACK_MS) {
        lanBlocked = true; lanBlockedMs = now;
        sdLogEvent("TB_LAN_BLOQUEADA", "no se llega a ThingsBoard por la red local; se sigue por datos móviles");
        lwipStop();
      }
    }
    // else (ya habia conectado por red y se cayo un momento): esp-mqtt reconecta solo, no se cambia de canal.
  } else {
    // Se quiere celular (no hay red local con IP, o esta bloqueada por firewall). Se cierra el intento por red.
    if (cli) lwipStop();
    if (cellOk) { if (activeTx != TX_CELL) { activeTx = TX_CELL; cellStart(); } }
    else { if (activeTx == TX_CELL) cellStop(); activeTx = TX_NONE; }
  }

  if (activeTx == TX_CELL) cellProcess();      // el canal por red lo maneja su propia tarea

  // Conexion establecida / caida
  bool nowConn = connectedActive();
  if (nowConn && !mgrConnected) {
    mgrConnected = true;
    connectedSince = now;
    if (offlineAlerted) emit("MQTT_RESTABLECIDO", "Conexión con ThingsBoard restablecida (por " + String(tbChannelName()) + ")", false);
    offlineAlerted = false;
    sdLogEvent("MQTT_CONECTADO", "ThingsBoard " + host_ + " por " + String(tbChannelName()));
    haveLast = false;
    lastAttr = attributesJson();
    pubActive(T_ATTRIBUTES, lastAttr, 1);
    publishSnapshot();
  } else if (!nowConn && mgrConnected) {
    mgrConnected = false;
    disconnectedSince = now;
    sdLogEvent("MQTT_DESCONECTADO", "ThingsBoard (se reintenta solo)");
  }

  reportChannel();

  if (!nowConn && !offlineAlerted && (lan || cellOk) && (uint32_t)(now - disconnectedSince) >= TB_ALERT_MS) {
    offlineAlerted = true;
    emit("MQTT_SIN_CONEXION", "sin conexión con ThingsBoard hace " + String((unsigned long)(TB_ALERT_MS / 60000UL)) + " min", true);
  }

  RpcItem it;
  if (rpcQ && xQueueReceive(rpcQ, &it, 0) == pdTRUE) handleRpc(it);

  if (!nowConn) return;

  // Cambios de entradas / salidas en el acto (y la alarma si cambio una entrada)
  uint64_t in = ioReadInputs(), out = ioReadOutputs();
  if (haveLast && (in != lastIn || out != lastOut)) {
    String v = ioValues(true, true, in, out, true);
    if (in != lastIn) { if (v.length()) v += ','; v += "\"alarma\":" + String(anyAlarm() ? 1 : 0); v += ",\"estado\":" + String(estadoAnyActive() ? 1 : 0); }
    if (v.length() && pubActive(T_TELEMETRY, withTs(v), 1)) { lastIn = in; lastOut = out; }
  }

  static uint32_t lastSnap = 0, lastGps = 0, lastAttrCheck = 0;
  if (periodMin_ > 0 && now - lastSnap >= (uint32_t)periodMin_ * 60000UL) { lastSnap = now; publishSnapshot(); }
  if (now - lastGps >= TB_GPS_PERIOD_MS) { lastGps = now; publishGps(); }
  if (now - lastAttrCheck >= 10000UL) {
    lastAttrCheck = now;
    String a = attributesJson();
    if (a != lastAttr && pubActive(T_ATTRIBUTES, a, 1)) lastAttr = a;
  }
}
