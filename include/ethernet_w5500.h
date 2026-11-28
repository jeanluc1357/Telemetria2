#pragma once
/*
  Modulo Ethernet W5500 (USR-ES1 / Starware) por SPI, con el driver Ethernet del ESP32 (ETH.h).

  - La IP (DHCP o fija, segun config.h) la obtiene el driver en segundo plano, sin bloquear.
  - w5500Update() informa los cambios de cable e IP por el manejador de eventos (igual que modem e io_expander).
  - Ethernet y WiFi comparten la misma pila TCP/IP: para abrir conexiones se usan NetworkClient /
    NetworkClientSecure / NetworkUDP, que salen por la interfaz activa (ver wifi_sta.h).
*/
#include <Arduino.h>
#include <IPAddress.h>

enum W5500State {
  W5500_NO_HARDWARE,   // el chip no responde por SPI
  W5500_LINK_DOWN,     // chip OK, sin cable / sin enlace
  W5500_NO_IP,         // hay enlace pero todavia no hay IP
  W5500_READY          // enlace + IP: se puede usar la red
};

// event: nombre corto (ej "ETH_ENLACE_CAIDO"), detail: texto, isError: true si es un error
typedef void (*W5500EventFn)(const String &event, const String &detail, bool isError);
void w5500SetEventHandler(W5500EventFn fn);

// Dejar el CS del W5500 (y el de la SD) en alto. Llamar al INICIO de setup(), antes de
// usar el bus SPI, para que un CS flotante no interfiera con la SD.
void w5500PrepareBus();

// Detecta el chip, espera el enlace y obtiene IP.
// Devuelve true si el CHIP fue detectado (el enlace/IP pueden quedar pendientes:
// ver w5500IsReady()).
bool w5500Begin();

// Llamar en cada vuelta de loop()
void w5500Update();

// Habilita/deshabilita la Ethernet en vivo (devEth). Deshabilitada: el chip no se levanta ni reintenta y la
// interfaz se baja (ETH.end); el equipo queda con WiFi o datos moviles. Llamar w5500SetEnabled(devEth()) antes
// de w5500Begin() en el arranque.
void w5500SetEnabled(bool on);
bool w5500Enabled();

W5500State w5500State();
bool       w5500IsReady();          // enlace + IP
bool       w5500LinkUp();
IPAddress  w5500LocalIP();
String     w5500MacText();
void       w5500PrintStatus(Print &out);

// Consulta la hora a un servidor NTP (UDP 123) por la red IP activa (Ethernet o WiFi). 'server' puede ser nombre o IP.
// Es BLOQUEANTE (hasta W5500_NTP_DNS_TIMEOUT_MS + W5500_NTP_TIMEOUT_MS). Valida la respuesta
// y compensa la mitad del retardo de ida y vuelta. Devuelve la hora UTC en sec + usec.
#include <time.h>
bool w5500NtpGetTime(const char *server, time_t &sec, uint32_t &usec);

// Prueba de conectividad por la red IP activa: resuelve el nombre (si es host) y abre una conexion TCP.
bool w5500TestTcp(const char *host, uint16_t port, uint32_t timeoutMs = 3000);
