#pragma once
/*
  Configuracion de cada entrada digital: etiqueta, mensajes para nivel alto y bajo, aviso por SMS al cambiar
  y salida (LED) que refleja su estado. Se guarda en memoria permanente (NVS) y se programa con el comando
  "Entrada" (consola o SMS de administrador con PIN).

  Por defecto:
    - etiqueta "Ent1", "Ent2", ... (se puede cambiar, por ejemplo "Puerta")
    - sin mensajes propios: al cambiar se informa "<etiqueta>: Alta" o "<etiqueta>: Baja"
    - SIN aviso por SMS al cambiar (los cambios siempre quedan en el log de la SD)
    - la salida n es el LED de la entrada n (n = 1..INPUT_LED_DEFAULT_MAX); las demas entradas no tienen LED

  Una salida que es LED de una entrada sigue a esa entrada (se enciende con nivel alto) y no se puede
  mandar a mano; las demas salidas ("libres") son las que se controlan con "Salida n 0|1".
*/
#include <Arduino.h>

#define INPUT_LABEL_MAX 20      // largo maximo de la etiqueta (bytes)
#define INPUT_MSG_MAX   40      // largo maximo de cada mensaje (bytes)

// Carga la configuracion y deja los LED en el estado actual de sus entradas. Llamar despues de ioBegin().
bool inputsBegin();

// Llamar en loop(): si algun LED no coincide con su entrada (por ejemplo tras recuperarse un chip) lo corrige
void inputsUpdate();

// Llamar desde el aviso de cambio de ioSetInputHandler(): actualiza el LED, registra el cambio en el log
// y, si la entrada lo pide, manda el aviso por SMS.
void inputsOnChange(uint8_t input, bool state);

// ---------- Consulta ----------
String  inputLabel(uint8_t n);                       // "Ent3" o la etiqueta programada
String  inputMessage(uint8_t n, bool state);         // mensaje propio para ese nivel ("" si no tiene)
String  inputStateWord(bool state);                  // "Alta" o "Baja" (entrada y salida son femeninas)
String  inputStateText(uint8_t n, bool state);       // mensaje propio, o ALTO/BAJO si no tiene
bool    inputSmsEnabled(uint8_t n);
uint8_t inputLed(uint8_t n);                         // salida (LED) asociada, 0 si no tiene

// NOTA: la alarma por entrada la maneja ahora el motor de alarmas (cfg_store / alarm_engine), no input_cfg.
uint8_t outputOwner(uint8_t out);                    // entrada cuyo LED es esta salida, 0 si es libre
String  outputLabel(uint8_t out);                    // "Sal21" o la etiqueta programada

// ---------- Programacion (msg recibe el resultado o el motivo del rechazo) ----------
bool inputSetLabel(uint8_t n, const String &txt, String &msg);     // txt vacio = etiqueta por defecto
bool inputSetLed(uint8_t n, uint8_t out, String &msg);             // out 0 = sin LED
bool outputSetLabel(uint8_t out, const String &txt, String &msg);  // txt vacio = etiqueta por defecto
bool inputReset(uint8_t n, String &msg);                           // vuelve todo a los valores por defecto

// ---------- Reportes ----------
void inputsPrintReport(Print &out);                  // una linea por entrada: "etiqueta: mensaje" o "etiqueta: Alta/Baja"
void inputPrintConfig(uint8_t n, Print &out);        // configuracion de una entrada
void outputsPrintFree(Print &out);                   // una linea por salida que NO es LED de una entrada: "Sal21: Baja"
