#pragma once
/*
  alarm_engine — motor de alarmas (Fase 2: alarmas simples).

  Evalua cada fuente contra la configuracion del SD (cfg_store) y, al ENTRAR o SALIR
  de alarma, despacha un aviso: log en la SD + ThingsBoard (por el espejo del log) y,
  opcionalmente, SMS. El ruteo por telefono y los medios por destino llegan en fases
  posteriores; por ahora el SMS sale al destino por defecto (alertNotice).

  Reparto con el modulo battery (las dos analogicas son las dos baterias):
    - Lado BAJO (bateria baja): lo sigue avisando battery.cpp (alarma de seguridad,
      con histeresis y umbrales de config.h). El motor NO lo repite.
    - Lado ALTO (sobretension): lo evalua este motor desde analog.txt ([vint]/[vext] alta),
      con histeresis. Es nuevo y no se pisa con battery.

  Las entradas digitales (ent1..ent20) se evaluan por completo aqui (modo sin/alta/baja
  de entradas.txt); hasta Fase 2 el "modo alarma" era pasivo (solo se veia en Estado).

  Uso:
    alarmBegin()                 en setup(), despues de cfgBegin()/ioBegin()/batteryBegin()
    alarmOnDigitalChange(n,st)   en cada cambio de entrada digital (desde onInputChange)
    alarmPoll()                  en loop()  (evalua las analogicas, con ritmo propio)
*/
#include <Arduino.h>

void alarmBegin();                                  // sincroniza el estado actual SIN despachar (no inunda al arrancar)
void alarmBootSummary();                            // al arrancar, si hay alarmas activas: 1 SMS por telefono (segun suscripcion) + 1 llamada generica. Respeta el silencio.
void alarmOnDigitalChange(uint8_t n, bool state);   // transicion de una entrada digital (n = 1..CFG_DIGIN_COUNT)
void alarmPoll();                                   // evalua las analogicas (sobretension) con histeresis
void alarmNotifyPoll();                             // anti-rebote por estabilizacion: libera el aviso final de alarmas que rebotaron
void alarmDetectPoll();                             // retardo a la deteccion: confirma alarmas que siguieron activas el tiempo configurado

bool alarmAnyActive();                              // true si alguna fuente esta en alarma (digital Alarma, analogica, regla)
bool estadoAnyActive();                             // true si alguna entrada "Estado" (informativa) esta activa (amarillo del panel)
int  alarmActiveList(String &labels);               // arma la lista de fuentes en alarma y devuelve cuantas hay
void alarmPrintStatus(Print &out);                  // resumen legible (consola / Estado)
