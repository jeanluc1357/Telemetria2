#pragma once
/*
  WiFi como cliente (estacion) y eleccion de la salida a internet.

  - La red WiFi (nombre y clave) se guarda en memoria permanente (NVS) y se cambia con el comando
    "Wifi <red> <clave>" (consola o SMS de administrador con PIN). "Wifi Borrar" la quita y apaga el WiFi.
    Si el nombre tiene espacios va entre comillas: Wifi "Mi Red" clave
    Tambien se configura desde la pagina del modo AP (ver ap_config.h).
  - El WiFi se reconecta solo si se corta.
  - Prioridad de salida: Ethernet si tiene IP; si no, WiFi. netUpdateRoute() la ajusta en cada vuelta.
  - Si WIFI_ENABLED es 0 en config.h no se incluye el WiFi (ahorra flash).
*/
#include <Arduino.h>

typedef void (*WifiEventFn)(const String &event, const String &detail, bool isError);
void wifiSetEventHandler(WifiEventFn fn);

void wifiBegin();                 // lee la configuracion y conecta (si hay una red guardada)
void wifiUpdate();                // llamar en cada vuelta de loop(): informa cambios y ajusta la salida

bool wifiConfigured();
bool wifiConnected();             // asociado y con IP
String wifiSsid();                // red guardada ("" si no hay)

// Cambia la red (la guarda y reconecta). Devuelve false si los datos no son validos.
bool wifiSet(const String &ssid, const String &pass, String &msg);
bool wifiClear(String &msg);
void wifiPrintStatus(Print &out);

// ---------- Punto de acceso (modo AP, lo usa ap_config) ----------
// El cliente WiFi sigue funcionando mientras el AP esta activo.
bool wifiApOn(const String &ssid, const String &pass);
void wifiApOff();
bool wifiApActive();

// ---------- Salida a internet ----------
bool        netOnline();          // hay alguna interfaz (Ethernet o WiFi) con IP
const char *netActiveName();      // "Ethernet", "WiFi" o "ninguna"
void        netUpdateRoute();     // Ethernet primero, WiFi despues
