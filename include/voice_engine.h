#pragma once
/*
  voice_engine — motor de alarmas por LLAMADA DE VOZ (no bloqueante).

  Cuando una alarma entra o sale, alarm_engine encola aqui un "trabajo": reproducir un
  audio pregrabado de la SD a TODOS los telefonos suscriptos (medio "audio"). El motor:
    - sube el audio al modem UNA vez (lo cachea; solo re-sube si cambia el archivo);
    - llama a cada numero EN SECUENCIA (no se corta con el primero que atiende);
    - si no atienden / ocupado, reintenta ese numero (VOICE_ATTEMPTS) y sigue con el que falta;
    - reproduce el audio tras atender y cuelga prolijo.
  Todo se avanza desde loop() con voicePoll(): nunca bloquea mas que un comando AT corto.
  Mientras hay una llamada, modemIsIdle()==false, asi SMS/MQTT/watchdog esperan su turno.

  El SMS de la alarma lo sigue mandando alarm_engine por su cuenta (en paralelo): la voz es
  un medio mas, no reemplaza al SMS.

  Audio: archivos AMR o WAV (8 kHz, 16 bits, mono) en la SD, carpeta /audio por defecto.
*/
#include <Arduino.h>

void voiceBegin();                 // en setup(), despues de sdBegin()/modemInit()
void voicePoll();                  // en loop(): avanza la campaña de llamadas

// Encola una llamada de voz. 'sdAudioFile' = nombre o ruta del audio en la SD (si no empieza con '/',
// se busca en /audio). 'destsCsv' = numeros a llamar (coma). 'fallbackCsv' = subconjunto elegible para
// SMS de respaldo (telefonos con medio audio pero SIN sms, para no duplicar). 'smsText' = texto de la
// alarma (para el respaldo por SMS). 'alarmId' + 'entering' identifican la alarma/sentido (anti-rebote).
void voiceEnqueue(const String &sdAudioFile, const String &destsCsv, const String &fallbackCsv,
                  const String &smsText, const String &alarmId, bool entering);

bool voiceBusy();                  // true si hay una campaña en curso o trabajos en cola
void voicePrintStatus(Print &out); // resumen legible (consola / Estado)
