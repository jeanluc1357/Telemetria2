#pragma once
/*
  Envio de datos a ThingsBoard por MQTT (con TLS), por Ethernet o WiFi. Convive con los SMS: las alertas,
  avisos y comandos por SMS siguen igual; ThingsBoard recibe ademas todos los datos.

  Que se envia (API de dispositivo de ThingsBoard, usuario MQTT = token del dispositivo):
    - Telemetria "v1/devices/me/telemetry":
        ent1..entN y sal1..salM (0/1) cuando cambian, y todas juntas cada TB_PERIOD_MS
        senal (0..31), heap, uptime_s, red ("Ethernet"/"WiFi"), cada TB_PERIOD_MS
        latitude, longitude, velocidad, satelites cada TB_GPS_PERIOD_MS (si hay fix)
        evento: cada linea del log ("EVENTO: detalle")
      Con el reloj sincronizado, cada dato lleva su fecha y hora real ({"ts":..., "values":{...}}).
    - Atributos "v1/devices/me/attributes": firmware, IP, salida, etiquetas de entradas y salidas
      (etq_ent1, etq_sal21...), al conectar y cuando cambian.
  Que se recibe (RPC desde el panel, "v1/devices/me/rpc/request/<id>"):
    - "cmd"        params: texto de un comando (los mismos de la consola/SMS, ej. "Estado"). Responde el texto.
    - "setSal<n>"  params: true/false. Cambia la salida n (para un widget de interruptor). Responde el estado.
    - "getSal<n>"  responde true/false.     - "getEnt<n>" responde true/false.
    Los pedidos por RPC tienen permiso de administrador (el acceso lo controla el usuario de ThingsBoard),
    salvo los comandos que son solo de consola.

  La conexion, la reconexion y el TLS corren en una tarea propia del ESP32: el loop() no se frena.
  Sin conexion, los datos de ese momento no se acumulan (quedan en el log de la SD); al reconectar se
  envia el estado completo.
*/
#include <Arduino.h>

typedef void (*TbEventFn)(const String &event, const String &detail, bool isError);
void tbSetEventHandler(TbEventFn fn);

void tbBegin();                    // lee servidor y token (NVS / config.h) y arranca el cliente
void tbProcess();                  // llamar en cada vuelta de loop()
bool tbConnected();

// Espejo del log de eventos (se conecta con sdLogSetMirror)
void tbPublishEvent(const String &event, const String &detail);

// Configuracion (se guarda en memoria permanente y reinicia la conexion)
bool tbSetToken(const String &token, String &msg);
bool tbSetHost(const String &host, uint16_t port, String &msg);
void tbPrintStatus(Print &out);
String   tbHost();
uint16_t tbPort();
bool     tbHasToken();

// Intervalo del reporte periodico a ThingsBoard, en minutos (0 = desactivado). Se guarda en NVS.
uint16_t tbPeriodMin();
bool     tbSetPeriodMin(uint16_t m, String &msg);

// Canal por el que salen los datos a ThingsBoard: "Ethernet", "WiFi", "Datos móviles" o "ninguna"
const char *tbChannelName();

// Encola un pedido RPC recibido por el canal celular (lo llama mqtt_cell). topic = ".../rpc/request/<id>"
void tbRpcEnqueue(const String &topic, const String &payload);
