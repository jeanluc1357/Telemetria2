#include "ethernet_w5500.h"
#include "config.h"
#include <SPI.h>
#include <ETH.h>                      // Ethernet del framework (lwIP): el mismo TCP/IP que el WiFi, con TLS y MQTT
#include <Network.h>
#include <NetworkClient.h>
#include <NetworkUdp.h>
#include <esp_random.h>

/*
  W5500 manejado por el driver Ethernet del ESP32 (ETH.h) y no por la libreria "Ethernet" de Arduino.
  Asi la red Ethernet y la WiFi usan la misma pila TCP/IP: cualquier cliente (NTP, TLS, MQTT) funciona
  igual por las dos, y el sistema elige solo la salida (ver wifi_sta.cpp: netUpdateRoute).

  El W5500 no tiene conectado el pin INT: el driver lo consulta cada ETH_POLL_MS (tarea propia).
  Comparte el bus SPI con la SD: los dos usan la misma instancia SPI, que se bloquea por transaccion.
*/

#ifndef ETH_POLL_MS
#define ETH_POLL_MS        10          // consulta del W5500 (sin pin de interrupcion)
#endif
#ifndef ETH_SPI_MHZ
#define ETH_SPI_MHZ        14          // reloj SPI del W5500 (el driver usa 20 por defecto; 14 es mas tolerante con cables)
#endif
#ifndef ETH_DHCP_ALERT_MS
#define ETH_DHCP_ALERT_MS  30000UL     // con cable y sin IP este tiempo: aviso de DHCP
#endif

static W5500State   state = W5500_NO_HARDWARE;
static bool         ethEnabled = true;         // Ethernet habilitada por configuracion (devEth). false = no se levanta ni reintenta
static bool         started = false;           // ETH.begin() funciono
static bool         linkUp = false;
static bool         hasIp = false;
static uint32_t     linkDownSince = 0;
static bool         linkDownAlerted = false;
static uint16_t     linkCuts = 0;
static uint32_t     linkUpSince = 0;
static bool         dhcpFailReported = false;
static uint32_t     lastPoll = 0;
static uint32_t     lastHwRetry = 0;
static W5500EventFn _evFn = nullptr;

void w5500SetEventHandler(W5500EventFn fn) { _evFn = fn; }

bool w5500Enabled() { return ethEnabled; }

// Habilita/deshabilita la Ethernet en vivo. Al deshabilitar, baja la interfaz (ETH.end) para que deje de ser
// la salida a internet; al habilitar, intenta levantar el chip ahora. No emite avisos: el que la llama los registra.
void w5500SetEnabled(bool on) {
  if (on == ethEnabled) return;
  ethEnabled = on;
  if (on) {
    w5500Begin();                 // ya pasa la guarda de ethEnabled
  } else {
    if (started) ETH.end();
    started = false; linkUp = false; hasIp = false;
    linkDownAlerted = false; dhcpFailReported = false;
    state = W5500_NO_HARDWARE;
  }
}

static void emit(const String &event, const String &detail, bool isError) {
  if (_evFn) _evFn(event, detail, isError);
}

String w5500MacText() {
  if (!started) return "--";
  String m = ETH.macAddress();
  m.toUpperCase();
  return m;
}

void w5500PrepareBus() {
  pinMode(W5500_CS_PIN, OUTPUT);
  digitalWrite(W5500_CS_PIN, HIGH);
  pinMode(BOARD_SD_CS_PIN, OUTPUT);
  digitalWrite(BOARD_SD_CS_PIN, HIGH);
}

// Bus SPI del W5500: el mismo de la SD (por defecto) o uno propio (HSPI) si en config.h se definen sus pines
#if defined(W5500_SPI_SCK) && defined(W5500_SPI_MISO) && defined(W5500_SPI_MOSI)
static SPIClass ethSpi(HSPI);
static SPIClass &ethBus() { return ethSpi; }
static void ethBusBegin() { ethSpi.begin(W5500_SPI_SCK, W5500_SPI_MISO, W5500_SPI_MOSI); }
#define ETH_BUS_TEXT "SPI propio"
#else
static SPIClass &ethBus() { return SPI; }
static void ethBusBegin() { SPI.begin(BOARD_SCK_PIN, BOARD_MISO_PIN, BOARD_MOSI_PIN); }   // si la SD ya lo inicio, no hace nada
#define ETH_BUS_TEXT "SPI compartido con la SD"
#endif

static bool startEth() {
  ethBusBegin();
  ETH.setPollPeriod(ETH_POLL_MS);
  // irq = -1: sin pin de interrupcion (consulta periodica). El reset lo hace el propio driver.
  if (!ETH.begin(ETH_PHY_W5500, 1, W5500_CS_PIN, -1, W5500_RST_PIN, ethBus(), ETH_SPI_MHZ)) return false;
#if !W5500_USE_DHCP
  ETH.config(IPAddress(W5500_STATIC_IP), IPAddress(W5500_GATEWAY), IPAddress(W5500_SUBNET), IPAddress(W5500_DNS));
#endif
  ETH.setHostname("telemetria");
  return true;
}

bool w5500Begin() {
  if (!ethEnabled) { state = W5500_NO_HARDWARE; started = false; return false; }   // deshabilitada por configuracion
  w5500PrepareBus();
  lastHwRetry = millis();
  started = startEth();
  if (!started) {
    state = W5500_NO_HARDWARE;
    emit("ETH_HW_FALLO", "W5500 no detectado (revisar SPI, CS y alimentación 3.3V)", true);
    return false;
  }

  // Espera corta de la autonegociacion (la IP llega sola despues, sin bloquear)
  uint32_t t0 = millis();
  while (!ETH.linkUp() && millis() - t0 < W5500_LINK_WAIT_MS) delay(100);
  linkUp = ETH.linkUp();
  hasIp = ETH.hasIP();
  linkDownSince = linkUpSince = millis();
  state = !linkUp ? W5500_LINK_DOWN : (hasIp ? W5500_READY : W5500_NO_IP);
  if (!linkUp) emit("ETH_SIN_ENLACE_INICIO", "sin cable o sin enlace al iniciar", false);
  Serial.printf("W5500 detectado (MAC %s, %s), enlace %s\n", w5500MacText().c_str(), ETH_BUS_TEXT, linkUp ? "OK, esperando IP" : "caído");
  return true;
}

void w5500Update() {
  if (!ethEnabled) return;                       // deshabilitada por configuracion: no reintenta el hardware
  uint32_t now = millis();
  if (now - lastPoll < W5500_POLL_MS) return;
  lastPoll = now;

  if (!started) {
    if (now - lastHwRetry >= W5500_HW_RETRY_MS) {
      lastHwRetry = now;
      ETH.end();
      started = startEth();
      if (started) {
        emit("ETH_HW_RECUPERADO", "Chip Ethernet W5500 detectado de nuevo", false);
        linkUp = false; hasIp = false;
        linkDownSince = now;
        state = W5500_LINK_DOWN;
      }
    }
    return;
  }

  // 1) Enlace (cable)
  bool up = ETH.linkUp();
  if (up != linkUp) {
    linkUp = up;
    dhcpFailReported = false;
    if (up) {
      linkUpSince = now;
      uint32_t secs = (now - linkDownSince) / 1000UL;
      // Si el corte se aviso por SMS, la reconexion tambien se avisa (AVISO por SMS); si fue breve, solo al log
      if (linkDownAlerted) emit("ETH_ENLACE_RESTABLECIDO", "Cable de red conectado de nuevo (estuvo " + String(secs) + " s desconectado)", false);
      else                 emit("ETH_ENLACE_OK", "cable de red conectado (corte breve de " + String(secs) + " s, sin aviso)", false);
      linkDownAlerted = false;
    } else {
      linkDownSince = now;
      linkDownAlerted = false;
      emit("ETH_ENLACE_CAIDO_INICIO", "cable de red desconectado", false);       // solo al log: puede ser un parpadeo
    }
  }
  if (!linkUp && !linkDownAlerted && now - linkDownSince >= W5500_LINK_ALERT_MS) {
    linkDownAlerted = true;
    linkCuts++;
    emit("ETH_ENLACE_CAIDO", "Cable de red desconectado (corte " + String(linkCuts) + ")", true);
  }

  // 2) IP (la pide el propio driver por DHCP; aqui solo se informa)
  bool ip = linkUp && ETH.hasIP();
  if (ip != hasIp) {
    hasIp = ip;
    if (ip) {
      if (dhcpFailReported) emit("ETH_IP_RESTABLECIDO", "Ethernet obtuvo IP " + ETH.localIP().toString(), false);
      else                  emit("ETH_IP", "IP " + ETH.localIP().toString(), false);
      dhcpFailReported = false;
    } else if (linkUp) {
      emit("ETH_IP_PERDIDA", "se perdió la IP de Ethernet", false);
      linkUpSince = now;                         // vuelve a contar el tiempo sin IP
    }
  }
  if (linkUp && !hasIp && !dhcpFailReported && now - linkUpSince >= ETH_DHCP_ALERT_MS) {
    dhcpFailReported = true;
    emit("ETH_DHCP_FALLO", "con cable pero sin IP hace " + String((unsigned long)(ETH_DHCP_ALERT_MS / 1000)) + " s (DHCP)", true);
  }

  state = !linkUp ? W5500_LINK_DOWN : (hasIp ? W5500_READY : W5500_NO_IP);
}

W5500State w5500State()   { return state; }
bool w5500IsReady()       { return state == W5500_READY; }
bool w5500LinkUp()        { return linkUp; }
IPAddress w5500LocalIP()  { return started ? ETH.localIP() : IPAddress(); }

void w5500PrintStatus(Print &out) {
  const char *txt = "?";
  switch (state) {
    case W5500_NO_HARDWARE: txt = "chip NO detectado"; break;
    case W5500_LINK_DOWN:   txt = "sin enlace (cable)"; break;
    case W5500_NO_IP:       txt = "enlace OK, sin IP"; break;
    case W5500_READY:       txt = "LISTO"; break;
  }
  out.printf("Ethernet: %s (%s)\n", txt, W5500_USE_DHCP ? "DHCP" : "IP fija");
  out.printf("MAC: %s\n", w5500MacText().c_str());
  if (state == W5500_READY) {
    out.printf("IP: %s\n", ETH.localIP().toString().c_str());
    out.printf("Máscara: %s\n", ETH.subnetMask().toString().c_str());
    out.printf("Gateway: %s\n", ETH.gatewayIP().toString().c_str());
    out.printf("DNS: %s\n", ETH.dnsIP().toString().c_str());
    if (ETH.linkSpeed()) out.printf("Enlace: %u Mbps %s\n", (unsigned)ETH.linkSpeed(), ETH.fullDuplex() ? "full" : "half");
  }
}

// ---------- Utilidades de red (usan la salida activa: Ethernet o WiFi) ----------
static bool anyIp() { return Network.isOnline(); }

bool w5500TestTcp(const char *host, uint16_t port, uint32_t timeoutMs) {
  if (!anyIp()) return false;
  NetworkClient client;
  bool ok = client.connect(host, port, (int32_t)timeoutMs) == 1;
  client.stop();
  return ok;
}

// ---------- Cliente NTP (SNTP, RFC 4330) ----------
bool w5500NtpGetTime(const char *server, time_t &sec, uint32_t &usec) {
  if (!anyIp()) return false;

  IPAddress ip;
  if (!ip.fromString(server)) {
    if (Network.hostByName(server, ip) != 1) return false;
  }

  NetworkUDP udp;
  if (udp.begin((uint16_t)(49152 + (esp_random() % 16384))) != 1) return false;   // puerto local aleatorio

  uint8_t req[48] = {0};
  req[0] = 0x23;                                   // LI=0, VN=4, Modo=3 (cliente)
  uint32_t r1 = esp_random(), r2 = esp_random();   // marca de envio aleatoria: la respuesta debe repetirla
  memcpy(&req[40], &r1, 4);
  memcpy(&req[44], &r2, 4);

  uint32_t t0 = millis();
  if (!udp.beginPacket(ip, 123)) { udp.stop(); return false; }
  udp.write(req, sizeof(req));
  if (!udp.endPacket()) { udp.stop(); return false; }

  uint8_t rsp[48];
  bool got = false;
  while (millis() - t0 < W5500_NTP_TIMEOUT_MS) {
    int n = udp.parsePacket();
    if (n >= 48) {
      udp.read(rsp, 48);
      if (memcmp(&rsp[24], &req[40], 8) == 0) { got = true; break; }   // descarta paquetes ajenos
    }
    delay(2);
  }
  uint32_t rtt = millis() - t0;
  udp.stop();
  if (!got) return false;

  uint8_t li = rsp[0] >> 6, mode = rsp[0] & 0x07, stratum = rsp[1];
  if (li == 3 || (mode != 4 && mode != 5) || stratum == 0 || stratum > 15) return false;

  uint32_t ntpSec = ((uint32_t)rsp[40] << 24) | ((uint32_t)rsp[41] << 16) | ((uint32_t)rsp[42] << 8) | rsp[43];
  uint32_t frac   = ((uint32_t)rsp[44] << 24) | ((uint32_t)rsp[45] << 16) | ((uint32_t)rsp[46] << 8) | rsp[47];
  if (ntpSec == 0) return false;

  int64_t unixSec = (ntpSec >= 2208988800UL) ? (int64_t)ntpSec - 2208988800LL
                                             : (int64_t)ntpSec + 4294967296LL - 2208988800LL;
  uint64_t us = ((uint64_t)frac * 1000000ULL) >> 32;
  us += (uint64_t)(rtt / 2) * 1000ULL;
  unixSec += (int64_t)(us / 1000000ULL);
  usec = (uint32_t)(us % 1000000ULL);
  sec = (time_t)unixSec;
  return true;
}
