#include "wifi_sta.h"
#include "config.h"
#include "ethernet_w5500.h"   // w5500Enabled(): la Ethernet solo cuenta como salida si esta habilitada por config
#include <ETH.h>
#include <Network.h>
#include <Preferences.h>

#ifndef WIFI_ENABLED
#define WIFI_ENABLED 1
#endif

#if WIFI_ENABLED
#include <WiFi.h>
#endif

static WifiEventFn _evFn = nullptr;
void wifiSetEventHandler(WifiEventFn fn) { _evFn = fn; }
static void emit(const String &event, const String &detail, bool isError) {
  if (_evFn) _evFn(event, detail, isError);
}

// =====================================================================
//  Salida a internet: Ethernet primero, WiFi despues
// =====================================================================
static const char *activeName = "ninguna";

// "En linea" = hay un enlace REAL a internet: Ethernet o WiFi cliente (STA) con IP. A proposito NO usa
// Network.isOnline(), que da verdadero tambien con el punto de acceso (AP) encendido o con un WiFi que todavia
// no conecto: eso hacia que el equipo soltara el celular por el solo hecho de tener el AP activo.
bool netOnline() {
  bool eth = w5500Enabled() && ETH.started() && ETH.hasIP();   // si la Ethernet esta deshabilitada, no cuenta como salida
#if WIFI_ENABLED
  return eth || (WiFi.STA.started() && WiFi.STA.hasIP());
#else
  return eth;
#endif
}
const char *netActiveName() { return activeName; }

void netUpdateRoute() {
  const char *want = "ninguna";
  if (w5500Enabled() && ETH.started() && ETH.hasIP()) {
    want = "Ethernet";
    if (!ETH.isDefault()) ETH.setDefault();
  }
#if WIFI_ENABLED
  else if (WiFi.STA.started() && WiFi.STA.hasIP()) {
    want = "WiFi";
    if (!WiFi.STA.isDefault()) WiFi.STA.setDefault();
  }
#endif
  if (strcmp(want, activeName) != 0) {
    String from = activeName;
    activeName = want;
    emit("RED_SALIDA", String("salida a internet: ") + want + " (antes: " + from + ")", false);
  }
}

#if WIFI_ENABLED
// =====================================================================
//  WiFi: cliente (STA) y punto de acceso (AP) pueden estar activos a la vez
// =====================================================================
static Preferences prefs;
static String      ssid_, pass_;
static bool        apOn = false;
static bool        wasConnected = false;
static uint32_t    downSince = 0;
static bool        downAlerted = false;
static uint32_t    reconnectAt = 0;          // reconexion diferida (ver wifiSet)
static bool        reconnectPending = false;

static void loadCfg() {
  ssid_ = WIFI_SSID;
  pass_ = WIFI_PASS;
  if (prefs.begin("wifi", true)) {
    if (prefs.isKey("s")) { ssid_ = prefs.getString("s", ""); pass_ = prefs.getString("p", ""); }
    prefs.end();
  }
}

// Modo segun lo que haga falta: cliente si hay red guardada, AP si esta pedido
static void applyMode() {
  bool sta = ssid_.length() > 0;
  wifi_mode_t m = (sta && apOn) ? WIFI_AP_STA : apOn ? WIFI_AP : sta ? WIFI_STA : WIFI_OFF;
  if (WiFi.getMode() != m) WiFi.mode(m);
}

static void connectNow() {
  WiFi.persistent(false);                    // la configuracion la guarda este modulo, no la libreria
  applyMode();
  if (ssid_.length() == 0) return;
  WiFi.setAutoReconnect(true);
  WiFi.setHostname("telemetria");
  WiFi.begin(ssid_.c_str(), pass_.c_str());
  downSince = millis();
  downAlerted = false;
}

void wifiBegin() {
  loadCfg();
  if (ssid_.length() == 0) { Serial.println("WiFi: sin red configurada (comando Wifi <red> <clave> o modo AP)"); return; }
  Serial.printf("WiFi: conectando a \"%s\"\n", ssid_.c_str());
  connectNow();
}

bool wifiConfigured() { return ssid_.length() > 0; }
bool wifiConnected()  { return ssid_.length() > 0 && WiFi.status() == WL_CONNECTED; }
String wifiSsid()     { return ssid_; }

void wifiUpdate() {
  static uint32_t last = 0;
  if (reconnectPending && (int32_t)(millis() - reconnectAt) >= 0) {
    reconnectPending = false;
    WiFi.disconnect(false);
    wasConnected = false;
    connectNow();
  }
  if (millis() - last < 500) return;
  last = millis();
  netUpdateRoute();
  if (ssid_.length() == 0) return;

  bool c = WiFi.status() == WL_CONNECTED && WiFi.STA.hasIP();
  if (c != wasConnected) {
    wasConnected = c;
    if (c) {
      String d = "\"" + ssid_ + "\" IP " + WiFi.localIP().toString() + " señal " + String(WiFi.RSSI()) + " dBm";
      if (downAlerted) emit("WIFI_RESTABLECIDO", "WiFi conectado de nuevo: " + d, false);
      else             emit("WIFI_CONECTADO", d, false);
      downAlerted = false;
    } else {
      downSince = millis();
      emit("WIFI_DESCONECTADO", "\"" + ssid_ + "\"", false);
    }
  }
  // Aviso solo si el WiFi hace falta (no hay Ethernet) y sigue caido
  if (!c && !downAlerted && millis() - downSince >= WIFI_ALERT_MS && !(ETH.started() && ETH.hasIP())) {
    downAlerted = true;
    emit("WIFI_SIN_CONEXION", "no se pudo conectar a \"" + ssid_ + "\" y no hay Ethernet", true);
  }
}

// La reconexion se hace un instante despues (en wifiUpdate): si el pedido llego por la pagina del modo AP,
// la respuesta alcanza a salir antes de que la radio cambie de canal.
bool wifiSet(const String &ssid, const String &pass, String &msg) {
  if (ssid.length() == 0 || ssid.length() > 32) { msg = "Nombre de red inválido (1 a 32 caracteres)"; return false; }
  if (pass.length() > 0 && (pass.length() < 8 || pass.length() > 63)) { msg = "Clave inválida (8 a 63 caracteres, o sin clave)"; return false; }
  ssid_ = ssid;
  pass_ = pass;
  if (prefs.begin("wifi", false)) { prefs.putString("s", ssid_); prefs.putString("p", pass_); prefs.end(); }
  reconnectPending = true;
  reconnectAt = millis() + 1500;
  msg = "WiFi: guardado, conectando a \"" + ssid_ + "\"";
  return true;
}

bool wifiClear(String &msg) {
  if (prefs.begin("wifi", false)) { prefs.putString("s", ""); prefs.putString("p", ""); prefs.end(); }
  ssid_ = ""; pass_ = "";
  reconnectPending = false;
  WiFi.disconnect(false);
  applyMode();                               // sin red y sin AP: WiFi apagado
  wasConnected = false;
  msg = apOn ? "WiFi: red borrada (el modo AP sigue activo)" : "WiFi: red borrada, WiFi apagado";
  return true;
}

void wifiPrintStatus(Print &out) {
  if (ssid_.length() == 0) out.print("WiFi: sin red configurada\n");
  else if (wifiConnected()) {
    out.printf("WiFi: conectado a \"%s\" (%d dBm)\n", ssid_.c_str(), (int)WiFi.RSSI());
    out.printf("IP: %s\n", WiFi.localIP().toString().c_str());
  } else {
    out.printf("WiFi: sin conexión a \"%s\"\n", ssid_.c_str());
  }
  if (apOn) out.printf("Modo AP: activo (%s)\n", WiFi.softAPSSID().c_str());
  out.printf("Salida a internet: %s\n", activeName);
}

// ---------- Punto de acceso (lo maneja ap_config) ----------
bool wifiApOn(const String &ssid, const String &pass) {
  apOn = true;
  applyMode();
  if (!WiFi.softAP(ssid.c_str(), pass.c_str(), 0, 0, 2)) {   // canal automatico, visible, hasta 2 equipos
    apOn = false;
    applyMode();
    return false;
  }
  return true;
}

void wifiApOff() {
  if (!apOn) return;
  WiFi.softAPdisconnect(false);
  apOn = false;
  applyMode();
}

bool wifiApActive() { return apOn; }

#else   // WIFI_ENABLED == 0
void wifiBegin() {}
void wifiUpdate() { static uint32_t last = 0; if (millis() - last >= 500) { last = millis(); netUpdateRoute(); } }
bool wifiConfigured() { return false; }
bool wifiConnected() { return false; }
String wifiSsid() { return ""; }
bool wifiSet(const String &, const String &, String &msg) { msg = "WiFi deshabilitado en config.h (WIFI_ENABLED 0)"; return false; }
bool wifiClear(String &msg) { msg = "WiFi deshabilitado en config.h"; return false; }
void wifiPrintStatus(Print &out) { out.printf("WiFi: deshabilitado | Salida a internet: %s\n", activeName); }
bool wifiApOn(const String &, const String &) { return false; }
void wifiApOff() {}
bool wifiApActive() { return false; }
#endif
