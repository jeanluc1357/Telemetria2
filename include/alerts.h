#pragma once
/*
  Alertas de error por SMS.

  - alertError(msg): registra el error en el log (SD) y lo encola para SMS.
  - alertFatal(msg): igual, pero ademas reinicia el ESP32 tras unos segundos.
  - alertsProcess(): llamar en loop(); envia la cola cuando el modem esta listo.

  Limites para no inundar de SMS (ver config.h):
   * minimo ALERT_MIN_INTERVAL_MS entre SMS; los errores pendientes viajan juntos
   * el mismo error no se repite durante ALERT_DEDUP_MS

  Si el error impide enviar SMS (modem sin AT, SIM, sin red), queda pendiente
  en memoria RTC (sobrevive al reinicio, NO a un corte de energia) y se envia
  apenas el modem se registra en la red, como "Reinicio previo: ...".
*/
#include <Arduino.h>

void alertsBegin(const String &destination);
void alertsSetDestination(const String &destination);   // cambia el destino de los avisos de sistema (ej. admin de telefonos.txt)
void alertError(const String &msg);
void alertFatal(const String &msg);   // no retorna: reinicia el ESP32

// Aviso informativo por SMS (cambio de una entrada): NO es un error, no se registra aqui (quien llama lo registra),
// no se filtra por repetido y sale rapido (ALERT_NOTICE_INTERVAL_MS). Viaja como "AVISO: [fecha hora] texto".
void alertNotice(const String &msg);                         // al destino por defecto (ALERT_DESTINATION)
void alertNoticeTo(const String &dest, const String &msg);   // a un numero especifico (ruteo de alarmas por telefono)

// Anota el motivo del proximo reinicio y guarda los avisos aun no enviados (memoria RTC). Llamarla antes de ESP.restart().
// Al arrancar, alertsBegin() envia "AVISO: Equipo iniciado. Motivo: ..." y lo registra en el log.
void alertsSetRestartReason(const char *reason);
void alertsProcess();
