#pragma once
/*
  Medida de dos baterias por ADC1 (seguro con WiFi), ver config.h:
    - interna (18650) por el divisor de la placa en GPIO35
    - externa de 12V por un divisor externo en GPIO34
  Detecta "bateria baja" con histeresis y lo avisa por el manejador de eventos
  (mismo camino que el resto: va a SMS + log + ThingsBoard).

  Llamar batteryBegin() en setup() y batteryUpdate() en cada vuelta de loop().
*/
#include <Arduino.h>

typedef void (*BatEventFn)(const String &event, const String &detail, bool isError);
void batterySetEventHandler(BatEventFn fn);

void batteryBegin();
void batteryUpdate();

float batInternalV();        // tension bateria interna (V)
float batExternalV();        // tension bateria externa (V)
bool  batExternalPresent();  // true si la externa esta conectada (supera BAT_EXT_PRESENT_V)
bool  batInternalLow();
bool  batExternalLow();

void batteryStatusLine(String &out);   // texto legible para el comando Estado
