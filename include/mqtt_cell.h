#pragma once
/*
  Cliente MQTT por los DATOS MOVILES del modem A7670 (comandos AT+CMQTT...), para ThingsBoard cuando no hay
  Ethernet ni WiFi. Comparte el puerto del modem con los SMS: cada paso se hace solo cuando el modem esta libre
  (modemIsIdle), asi los SMS siguen funcionando.

  Lo maneja mqtt_tb (el "administrador"): decide cuando usar este canal y le pide publicar. Los pedidos del panel
  (RPC) que llegan por aca se entregan a mqtt_tb con la misma cola que el canal por red.

  Seguridad: por celular la conexion va cifrada (TLS) pero, por defecto, sin verificar el certificado del servidor
  (MQTT_CELL_TLS_VERIFY 0). Es lo habitual en modems celulares; el canal por Ethernet/WiFi si verifica.
*/
#include <Arduino.h>

void cellBegin();                       // una sola vez (registra el gancho de URC del modem)
void cellConfig(const String &host, uint16_t port, const String &token, const String &clientId);
void cellStart();                       // empezar a conectar (cuando este canal pasa a ser el activo)
void cellStop();                        // desconectar y liberar
bool cellConnected();
bool cellPublish(const char *topic, const String &payload, int qos);
void cellProcess();                     // avanzar la maquina de estados (llamar en loop mientras este activo)
void cellPrintStatus(Print &out);
const char *cellStateText();
