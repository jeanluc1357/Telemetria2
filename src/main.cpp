/*
  LilyGO T-A7670 (ESP32 + A7670) - SMS + GPS + log de eventos en SD + alertas por SMS
  Base: Random Nerd Tutorials (Rui Santos & Sara Santos)

  Modulos:
    config.h   -> pines, APN, destinos, tiempos
    modem.*    -> modem: arranque, SIM, red, SMS
    gps.*      -> GPS: posicion y hora
    time_sync.* -> fecha y hora del ESP32: GPS, NTP o red celular
    sd_log.*   -> tarjeta SD y log de eventos con fecha y hora
    alerts.*   -> errores: log + SMS de aviso
    io_expander.* -> entradas/salidas digitales con MCP23017 (I2C)
    ethernet_w5500.* -> red Ethernet con el modulo W5500 (SPI)
    phonebook.* -> numeros autorizados a mandar comandos por SMS (memoria permanente)
    internet_check.* -> verifica la salida a internet (Ethernet y datos moviles) y avisa el resultado
    wifi_sta.* -> WiFi (cliente) y eleccion de la salida a internet: Ethernet primero, WiFi despues
    mqtt_tb.*  -> envio de datos a ThingsBoard por MQTT y control desde su panel (Ethernet, WiFi o datos moviles)
    mqtt_cell.* -> cliente MQTT por los datos moviles del modem (respaldo cuando no hay Ethernet ni WiFi)
    device_info.* -> datos del equipo (numero de serie, modelo, ubicacion), editables
    ap_config.* -> modo AP (comando Ap On) con una pagina para configurar todo desde el celular
    commands.*  -> interprete de comandos (consola y SMS)
    sms_control.* -> recibe SMS, autoriza al remitente, ejecuta el comando y responde
*/
#include <Arduino.h>
#include "config.h"
#include "modem.h"
#include "gps.h"
#include "time_sync.h"
#include "sd_log.h"
#include "alerts.h"
#include "io_expander.h"
#include "ethernet_w5500.h"
#include "phonebook.h"
#include "commands.h"
#include "input_cfg.h"
#include "cfg_store.h"
#include "alarm_engine.h"
#include "voice_engine.h"
#include "sms_control.h"
#include "internet_check.h"
#include "wifi_sta.h"
#include "mqtt_tb.h"
#include "ap_config.h"
#include "device_info.h"
#include "battery.h"
#include <nvs_flash.h>
#include <esp_timer.h>
#include <esp_system.h>   // esp_restart()

// Eventos que informan los modulos (modem, IO): los errores van a alertas (log + SMS),
// el resto al log
// Los eventos "..._RESTABLECIDO" / "..._RECUPERADO" (algo que habia fallado y se aviso por SMS volvio a andar)
// van al log y ademas por SMS como AVISO, para saber que el problema se resolvio.
static bool isRecovery(const String &event) {
  return event.endsWith("_RESTABLECIDO") || event.endsWith("_RECUPERADO")
      || event.endsWith("_RESTABLECIDA") || event.endsWith("_RECUPERADA");   // formas femeninas (ej. BATERIA_..._RECUPERADA)
}

void onModuleEvent(const String &event, const String &detail, bool isError) {
  if (isError) {
#if !IO_CHIP_FAIL_SMS
    // En el banco, sin los MCP23017: la falla de un expansor va solo al log (sin SMS), para no ocupar el modem
    if (event.startsWith("IO_CHIP")) { sdLogEvent(event, detail); return; }
#endif
#if !ETH_FAIL_SMS
    // En el banco, sin la placa Ethernet: los errores del W5500 (no detectado, cable caido, DHCP) van solo al log.
    // Los avisos de reconexion (ETH_..._RECUPERADO / _RESTABLECIDO) no son errores y siguen saliendo por SMS.
    if (event.startsWith("ETH_")) { sdLogEvent(event, detail); return; }
#endif
    alertError(detail.length() ? event + ": " + detail : event);
  } else {
    sdLogEvent(event, detail);
    if (isRecovery(event)) alertNotice(detail.length() ? detail : event);
  }
}

// Cambio (ya filtrado) de una entrada digital
void onInputChange(uint8_t input, bool state) {
  inputsOnChange(input, state);      // LED asociado, registro en el log y aviso por SMS si la entrada lo pide
  alarmOnDigitalChange(input, state); // motor de alarmas: avisa si esta entrada entra/sale de alarma (config del SD)
}

// Boton "a fabrica": si se mantiene presionado FACTORY_BTN_HOLD_MS, parpadea los LED (acuse) y lleva el equipo
// a valores de fabrica (borra la NVS y reinicia). El pulsador es una entrada del MCP (ver config.h).
#if FACTORY_BTN_ENABLED
static void factoryButtonTask() {
  static uint32_t pressStart = 0;
  uint32_t now = millis();
  bool pressed = ioReadInput(FACTORY_BTN_IO_INPUT);   // entrada tipo 'L': true = pulsado (si el chip esta offline, false)
  if (!pressed) { pressStart = 0; return; }
  if (pressStart == 0) { pressStart = now; return; }
  if (now - pressStart >= FACTORY_BTN_HOLD_MS) {
    pressStart = 0;
    Serial.println("Botón de fábrica mantenido: llevando a valores de fábrica...");
    sdLogEvent("FABRICA_BOTON", "pulsador mantenido " + String(FACTORY_BTN_HOLD_MS / 1000UL) + " s");
    ioBlinkAll(FACTORY_BLINK_TIMES, FACTORY_BLINK_MS);   // acuse visual: se leyó el comando
    cmdRequestFactory();                                 // el loop hace el nvs_flash_erase + reinicio
  }
}
#endif

// ---------- Consola ----------
// Los comandos viven en commands.cpp y se comparten con el control por SMS. Escribir AYUDA para la lista.
#define CONSOLE_LINE_MAX 256     // largo maximo de una linea de consola
String txLine;

void handleConsoleLine(String line) {
  line.trim();
  if (line.length() == 0) return;
  CmdContext ctx;                // consola: siempre con permiso de administrador, sin PIN
  cmdExecute(line, Serial, ctx);
}

// ---------- Watchdog de loop colgado ----------
// Un timer de fondo revisa que loop() siga girando. Si se traba mas de LOOP_STALL_MS (por ejemplo el
// servidor del modo AP esperando a un cliente), reinicia el equipo. La config vive en SD/NVS: no se pierde nada.
#ifndef LOOP_STALL_MS
#define LOOP_STALL_MS 120000UL      // 2 min sin una vuelta de loop() = colgado -> reiniciar
#endif
volatile uint32_t g_loopTick = 0;
static void loopStallCheck(void *) {
  if (g_loopTick != 0 && (uint32_t)(millis() - g_loopTick) > LOOP_STALL_MS) {
    Serial.println("[watchdog] loop colgado > tope: reiniciando equipo");
    Serial.flush();
    esp_restart();
  }
}
static void loopWatchdogBegin() {
  g_loopTick = millis();
  esp_timer_create_args_t a = {};
  a.callback = &loopStallCheck;
  a.name     = "loopwd";
  esp_timer_handle_t h;
  if (esp_timer_create(&a, &h) == ESP_OK) esp_timer_start_periodic(h, 5000000ULL);   // revisa cada 5 s
}

void setup() {
  Serial.begin(115200);
  delay(2000);                // tiempo para abrir el monitor serie
  Serial.println("Iniciando...");
  timeSyncBegin(TZ_POSIX);
  timeSyncSetEventHandler(onModuleEvent);
  w5500PrepareBus();      // CS del W5500 y de la SD en alto antes de usar el bus SPI compartido

  // Alimentacion de la placa (modem y SD)
  pinMode(BOARD_POWERON_PIN, OUTPUT);
  digitalWrite(BOARD_POWERON_PIN, HIGH);

  // ---------- SD (no es fatal si falla) ----------
  sdLogSetEventHandler(onModuleEvent);   // avisos del log de la SD (tarjeta perdida o llena, recorte fallido)
  bool sdOk = sdBegin(BOARD_SCK_PIN, BOARD_MISO_PIN, BOARD_MOSI_PIN, BOARD_SD_CS_PIN);
  Serial.println(sdOk ? "SD OK" : "SD no disponible: los eventos solo se mostrarán por consola");

  // ---------- Datos del equipo (serie, modelo, ubicacion + flags Telealarma/avisos) ----------
  // Se carga ANTES de las alertas para que el aviso "Equipo iniciado" respete el flag de avisos del sistema.
  devInfoBegin();

  // ---------- Alertas (recupera errores pendientes de antes de un reinicio) ----------
  alertsBegin(ALERT_DESTINATION);
  if (!sdOk) alertError("SD no disponible");

  // ---------- Agenda de numeros autorizados (control por SMS) ----------
  if (phonebookBegin()) Serial.printf("Agenda: %d número(s) autorizado(s)\n", phoneCount());
  else                  alertError("No se pudo abrir la agenda de números autorizados (NVS)");

  // ---------- Entradas/salidas (MCP23017) ----------
  // Se inician antes que el modem: sus salidas quedan en estado seguro (apagadas) desde el arranque
  ioSetEventHandler(onModuleEvent);
  ioSetInputHandler(onInputChange);
  ioBegin();     // si algun chip falla, avisa por alertError (el SMS sale cuando haya red)
  inputsBegin(); // etiquetas, mensajes y LED de cada entrada (memoria permanente)
#if TELEALARMA_LED_OUT
  ioWriteOutput(TELEALARMA_LED_OUT, devEnabled());   // LED de estado del Telealarma (encendido = habilitado)
#endif

  // ---------- Baterias (interna 18650 + externa 12V) ----------
  batterySetEventHandler(onModuleEvent);   // "batería baja" va por el mismo camino: log + SMS + ThingsBoard
  batteryBegin();

  // ---------- Config del motor de alarmas (SD key=value + respaldo NVS) ----------
  // Carga /cfg/*.txt (o los genera con valores por defecto). Pasivo en Fase 1:
  // provee el modelo de datos; la evaluacion de alarmas se agrega en las fases siguientes.
  cfgBegin();
  cfgPrintStatus(Serial);
  // Los avisos de sistema (arranque, internet, errores) salen al admin de telefonos.txt (si hay);
  // si telefonos.txt esta vacio, se mantiene el destino fijo de config.h (ALERT_DESTINATION).
  alertsSetDestination(cfgAdminPhone());

  // ---------- Motor de alarmas (Fase 2) ----------
  // Evalua entradas y analogicas contra la config del SD y avisa al entrar/salir de alarma.
  // Sincroniza el estado actual sin despachar (no inunda de avisos al arrancar).
  alarmBegin();
  voiceBegin();      // motor de alarmas por llamada de voz (reproduce audios de la SD a los telefonos con medio "audio")
  // El pulsador "a fabrica" es una entrada del MCP (ent21); no necesita pinMode ni pull-up externo.

  // ---------- Modem ----------
  modemSetEventHandler(onModuleEvent);
  modemSetSmsHandler(smsControlOnReceived);   // los SMS de numeros autorizados se ejecutan como comandos
  ModemStatus st = modemInit();
  if (st != MODEM_STATUS_OK) alertFatal(modemStatusText(st));   // reinicia el ESP32

  // ---------- Numero propio de la SIM (autocompletar desde el modem si no esta cargado) ----------
  if (devSim().length() == 0) {
    String own = modemGetOwnNumber();
    if (own.length()) {
      devSetSim(own);
      Serial.printf("Número de SIM detectado: %s\n", own.c_str());
    }
  }

  // ---------- GPS ----------
  if (gpsBegin(modemSerial())) {
    Serial.println("GPS encendido (esperando fix, el reloj se sincroniza solo)");
    sdLogEvent("GPS_ENCENDIDO");
  } else {
    Serial.println("No se pudo encender el GPS");
    alertError("GPS: no se pudo encender");
  }

  // ---------- Ethernet (W5500) ----------
  // Va despues del modem: lo critico (alertas por SMS) arranca primero y esto puede tardar
  // unos segundos (enlace + DHCP). Un fallo del chip, del cable o del DHCP se informa por
  // alertError y el SMS sale desde loop(), ya con el modem listo.
  w5500SetEventHandler(onModuleEvent);
  w5500SetEnabled(devEth());   // si la Ethernet esta deshabilitada por configuracion, no se levanta (ni reintenta)
  w5500Begin();

  // ---------- WiFi y ThingsBoard ----------
  wifiSetEventHandler(onModuleEvent);
  wifiBegin();
  tbSetEventHandler(onModuleEvent);
  sdLogSetMirror(tbPublishEvent);       // cada evento del log tambien va a ThingsBoard (si esta conectado)
  tbBegin();                            // conecta en segundo plano: no frena el arranque
  apSetEventHandler(onModuleEvent);     // el modo AP se activa a pedido (comando Ap On)

  // Si al encender ya hay alarmas activas: un SMS con la lista (por telefono) + una llamada generica.
  // Va al final del arranque, con el modem ya registrado; los SMS se encolan y la llamada la procesa voicePoll().
  alarmBootSummary();

  loopWatchdogBegin();   // red de seguridad: si loop() se cuelga, reinicia solo (ver arriba)
}

void loop() {
  g_loopTick = millis();   // "sigo vivo" para el watchdog de loop colgado
  modemProcess();
  inputsUpdate();                     // mantiene cada LED igual a su entrada
  modemWatchdog();                    // si el módem se cuelga mucho tiempo, reinicia el equipo
  modemPollStoredSms();               // lee los SMS nuevos que el módem guardó
  smsControlProcess();    // ejecuta (y responde) un comando recibido por SMS, con el modem libre
  if (cmdRestartPending()) {
    Serial.println("Reinicio pedido: reiniciando...");
    delay(1500);          // da tiempo a que termine de salir la respuesta
    if (cmdFactoryPending()) {
      Serial.println("Valores de fábrica: se borra la memoria permanente (NVS)");
      nvs_flash_erase();  // agenda, entradas, salidas, WiFi y ThingsBoard vuelven a los valores de config.h
    }
    ESP.restart();
  }
  ioUpdate();       // lee entradas (antirrebote) y vigila los MCP23017
  batteryUpdate();  // mide baterias (interna/externa) y avisa si alguna esta baja
  alarmPoll();      // motor de alarmas: evalua las analogicas (sobretension) con histeresis
  alarmDetectPoll();// retardo a la deteccion: confirma alarmas que siguieron activas el tiempo configurado
  alarmNotifyPoll();// anti-rebote por estabilizacion: libera el aviso final de alarmas que rebotaron
  voicePoll();      // motor de alarmas por voz: avanza la campaña de llamadas (no bloquea)
#if FACTORY_BTN_ENABLED
  factoryButtonTask();   // pulsador de "a fabrica"
#endif
  w5500Update();    // vigila cable e IP de Ethernet
  wifiUpdate();     // WiFi y salida a internet (Ethernet primero)
  tbProcess();      // ThingsBoard: cambios de entradas/salidas, estado periodico, pedidos del panel
  apProcess();      // pagina de configuracion (solo si el modo AP esta activo)
  internetCheckTask(modemIsIdle());   // una sola vez, tras la primera sincronizacion de hora: verifica internet y avisa

  // Leer lo escrito en la consola, linea por linea
  // Si el monitor no manda fin de linea, se procesa tras 400 ms sin recibir caracteres
  static unsigned long lastConsoleCharMs = 0;
  static bool dropLine = false;      // true mientras se descarta el resto de una linea demasiado larga
  while (Serial.available()) {
    char c = Serial.read();
    lastConsoleCharMs = millis();
    if (c == '\n' || c == '\r') {
      if (!dropLine && txLine.length() > 0) handleConsoleLine(txLine);
      txLine = "";
      dropLine = false;
    } else if (dropLine) {
      // ignorar hasta el fin de linea
    } else if (txLine.length() < CONSOLE_LINE_MAX) {
      txLine += c;
    } else {
      txLine = "";
      dropLine = true;
      Serial.println("[consola] línea demasiado larga, descartada");
    }
  }
  if (millis() - lastConsoleCharMs > 400) {
    dropLine = false;                // monitor sin fin de linea: se recupera tras 400 ms sin datos
    if (txLine.length() > 0) {
      handleConsoleLine(txLine);
      txLine = "";
    }
  }

  // Reloj del ESP32 en hora: GPS, NTP o red celular (el primero que funcione), cada 12 h
  timeSyncTask(modemIsIdle());

  // Si la SD fue retirada (o no estaba al arrancar), reintenta montarla
  sdLogMaintain();

  // Enviar por SMS los errores pendientes
  alertsProcess();

  delay(1);
}
