#pragma once
/*
  Verificacion de salida a internet, por los dos caminos que tiene el equipo:
    - Ethernet (W5500): conexion TCP a los destinos de INTERNET_TCP_TESTS
    - Datos moviles:    consulta NTP a traves del modem (AT+CNTP)
  Hay internet si alguno de los dos funciona.

  Al arrancar se ejecuta una vez, cuando ya termino la primera ronda de sincronizacion de hora:
    - resultado a la consola y al log de la SD
    - SMS con el resultado (si INTERNET_CHECK_SMS_OK = 1) o, si no hay internet, una alerta de error.
  Despues se repite cada INTERNET_RECHECK_MS y se avisa si el resultado cambia.
  Tambien se puede pedir con el comando INTERNET (consola o SMS); el comando ESTADO muestra el ultimo resultado.
*/
#include <Arduino.h>

struct InternetResult {
  bool anyOk;          // hay internet por alguno de los caminos
  bool ethOk;          // Ethernet: salida a internet comprobada
  bool mobileOk;       // datos moviles: salida a internet comprobada
  bool inconclusive;   // no se pudo comprobar (el modem no respondio) y Ethernet no tiene salida: NO es un "no hay internet"
  String ethText;      // resultado de Ethernet, una linea
  String mobText;      // resultado de datos moviles, una linea
  String summary;      // todo en una sola linea (para el log y el SMS de aviso)
  String lines;        // varias lineas (para la consola y la respuesta a un comando)
};

// BLOQUEANTE: hasta INTERNET_TCP_TIMEOUT_MS por destino (Ethernet) + INTERNET_MOBILE_TIMEOUT_MS (datos moviles).
// Llamar solo con el modem libre (modemIsIdle()).
InternetResult internetCheckRun();

// Llamar en cada vuelta de loop(): hace la verificacion de arranque y despues la repite cada INTERNET_RECHECK_MS.
// Si el resultado cambia, avisa: perdida de internet = alerta de error (log + SMS); restablecido = log + SMS de aviso.
void internetCheckTask(bool portIdle);

// Ultimo resultado conocido (de la ultima verificacion, sea de arranque, periodica o del comando INTERNET).
// No hace ninguna prueba: es inmediato. Ej: "Internet: SÍ por datos móviles (hace 12 min)".
String internetStatusText();
