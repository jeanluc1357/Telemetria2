#include "internet_check.h"
#include "config.h"
#include "modem.h"
#include "ethernet_w5500.h"
#include "time_sync.h"
#include "sd_log.h"
#include "alerts.h"
#include "wifi_sta.h"

struct TcpTest { const char *host; uint16_t port; };

// Prueba la red IP activa (Ethernet o, si no hay, WiFi)
static String testEthernet(bool &ok) {
  ok = false;
  if (!netOnline()) {
    switch (w5500State()) {
      case W5500_NO_HARDWARE: return wifiConfigured() ? "Ethernet: chip no detectado | WiFi: sin conexión" : "Ethernet: chip no detectado";
      case W5500_LINK_DOWN:   return wifiConfigured() ? "Ethernet: sin cable | WiFi: sin conexión" : "Ethernet: sin cable";
      default:                return wifiConfigured() ? "Ethernet: sin IP (DHCP) | WiFi: sin conexión" : "Ethernet: sin IP (DHCP)";
    }
  }
  String name = netActiveName();
  static const TcpTest tests[] = INTERNET_TCP_TESTS;
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
    if (w5500TestTcp(tests[i].host, tests[i].port, INTERNET_TCP_TIMEOUT_MS)) {
      ok = true;
      return name + ": OK (TCP a " + tests[i].host + ":" + String((unsigned)tests[i].port) + ")";
    }
  }
  return name + ": conectado, sin salida a internet (¿firewall?)";
}

static String testMobile(bool &ok, bool &testable) {
  ok = false;
  testable = false;
  if (!modemIsReady()) return "Datos móviles: módem no listo";
  if (!modemAlive(5000)) return "Datos móviles: no se pudo comprobar (el módem no responde)";
  testable = true;
  int code;
  String cclk;
  bool got = modemNtpSync(INTERNET_MOBILE_NTP, 0, INTERNET_MOBILE_TIMEOUT_MS, code, cclk);
  if (got && code == TIMESYNC_CNTP_OK_CODE) {
    ok = true;
    return String("Datos móviles: OK (NTP ") + INTERNET_MOBILE_NTP + ")";
  }
  return "Datos móviles: sin respuesta NTP";
}

static bool           haveLast = false;
static InternetResult last;
static uint32_t       lastMs = 0;

InternetResult internetCheckRun() {
  InternetResult r;
  String eth = testEthernet(r.ethOk);
  bool mobTestable;
  String mob = testMobile(r.mobileOk, mobTestable);
  r.ethText = eth;
  r.mobText = mob;
  r.anyOk = r.ethOk || r.mobileOk;
  r.inconclusive = !r.anyOk && !mobTestable;      // sin salida por Ethernet y el modem no pudo probarse
  String head = r.anyOk ? "Internet: SÍ" : (r.inconclusive ? "Internet: sin determinar" : "Internet: NO");
  r.lines   = head + "\n" + eth + "\n" + mob;
  r.summary = head + " | " + eth + " | " + mob;
  if (!r.inconclusive) {        // queda como "ultimo resultado conocido" (lo muestra ESTADO); un "sin determinar" no lo pisa
    last = r;
    lastMs = millis();
    haveLast = true;
  }
  return r;
}

String internetStatusText() {
  if (!haveLast) return "Internet: sin verificar";
  uint32_t min = (uint32_t)(millis() - lastMs) / 60000UL;
  String age = min == 0 ? "hace menos de 1 min" : "hace " + String((unsigned long)min) + " min";
  String how;
  if (last.ethOk && last.mobileOk) how = String(" por ") + netActiveName() + " y datos móviles";
  else if (last.ethOk)             how = String(" por ") + netActiveName();
  else if (last.mobileOk)          how = " por datos móviles";
  return String(last.anyOk ? "Internet: SÍ" : "Internet: NO") + how + " (" + age + ")";
}

static bool     done = false;
static uint32_t nextMs = 0;
static uint8_t  inconclusiveTries = 0;

void internetCheckTask(bool portIdle) {
  if (!portIdle || !modemIsReady()) return;

  if (!done) {                                                  // verificacion de arranque
    if (!timeSyncFirstRoundDone()) return;                      // espera a la primera ronda de hora
    if (inconclusiveTries > 0 && (int32_t)(millis() - nextMs) < 0) return;   // esperando para reintentar
    Serial.println("Verificando conexión a internet...");
    InternetResult r = internetCheckRun();
    Serial.println(r.lines);
    if (r.inconclusive && ++inconclusiveTries < 3) {            // el modem no respondio: no se avisa, se reintenta
      nextMs = millis() + INTERNET_INCONCLUSIVE_RETRY_MS;
      return;
    }
    done = true;
    nextMs = millis() + INTERNET_RECHECK_MS;

    if (r.anyOk) {
      sdLogEvent("INTERNET_OK", r.summary);
#if INTERNET_CHECK_SMS_OK
      alertNotice(r.summary);     // por la cola de alertas: va al destino configurado (admin de telefonos.txt)
#endif
    } else {
      alertError("Sin internet: " + r.ethText + " | " + r.mobText);     // log + SMS de alerta
    }
    return;
  }

#if INTERNET_RECHECK_MS > 0
  if ((int32_t)(millis() - nextMs) < 0) return;                 // todavia no toca
  bool wasOk = haveLast ? last.anyOk : true;
  bool wasEth = haveLast ? last.ethOk : false, wasMob = haveLast ? last.mobileOk : false;
  InternetResult r = internetCheckRun();
  if (r.inconclusive) { nextMs = millis() + INTERNET_INCONCLUSIVE_RETRY_MS; return; }   // no se pudo comprobar: ni avisa ni cambia el estado
  nextMs = millis() + INTERNET_RECHECK_MS;

  if (wasOk && !r.anyOk) {
    alertError("Se perdió internet: " + r.ethText + " | " + r.mobText);
  } else if (!wasOk && r.anyOk) {
    sdLogEvent("INTERNET_RESTABLECIDO", r.summary);
    alertNotice("internet restablecido. " + r.summary);   // por la cola: al admin de telefonos.txt
  } else if (r.ethOk != wasEth || r.mobileOk != wasMob) {
    sdLogEvent("INTERNET_CAMBIO", r.summary);                    // sigue habiendo (o no) internet, pero cambio el camino: solo al log
  }
#endif
}
