#pragma once
/*
  Modulo de tarjeta SD + log de eventos con fecha y hora.
  Usa SD/SPI/FS del framework Arduino-ESP32 (no requiere lib_deps).

  LOG EN UN SOLO ARCHIVO
    Todos los eventos van a un unico archivo CSV: SDLOG_DIR "/eventos.csv" (se abre con Excel o LibreOffice).
    - Los eventos nuevos se agregan siempre al final.
    - Tope configurable: SDLOG_MAX_BYTES (por defecto 100 MB). FAT32 admite hasta 4 GB por archivo, pero
      el ESP32 maneja posiciones de archivo de 32 bits con signo, por eso el maximo permitido es 2 GB.
    - Al llegar al SDLOG_TRIM_AT_PERCENT % del tope (por defecto 90 %) se hace un RECORTE: se descarta el
      SDLOG_TRIM_PERCENT % mas viejo (por defecto 20 %) y se conserva el resto.
        FAT no permite quitar el principio de un archivo, asi que se copia lo que se conserva a un
        archivo temporal y despues se reemplaza el original. La copia se hace en segundo plano, de a
        SDLOG_COPY_CHUNK bytes por vuelta de loop(), sin frenar el resto del programa.
        Los eventos que ocurren durante la copia se guardan aparte (eventos.pnd) y se agregan al final.
    - Si se corta la luz o se retira la tarjeta en medio del recorte, el original sigue intacto y al
      volver a montar se completa o se descarta lo que haya quedado (eventos.tmp / .new / .pnd).
    - Los segmentos de versiones anteriores (e0000001.csv ...) se reunen solos en el archivo unico.

  TARJETA RETIRADA (hot-plug)
    - Un fallo real de escritura (fopen/fwrite/fsync) que no es por falta de espacio se toma como
      tarjeta perdida: se avisa UNA vez con el evento de error "SD_PERDIDA" (llega por SMS) y se
      desmonta.
    - Mientras falta, los eventos se guardan en memoria (los ultimos SDLOG_RAM_LINES).
    - Cada SDLOG_REMOUNT_MS se intenta montarla de nuevo (tambien si no habia tarjeta al arrancar).
      Al volver se vuelcan al log, en orden, los eventos guardados y se registra "SD_RECUPERADA".

  Eventos propios: SD_RECORTADO (nota en el log al terminar un recorte), SD_RECORTE_FALLO (error: no se
  pudo recortar; se reintenta cada SDLOG_TRIM_RETRY_MS), SD_LLENA (error: no se puede escribir).

  Hora: se toma del reloj interno del ESP32 (time/localtime_r), que se pone en hora desde
  time_sync (GPS / NTP / red celular). La zona horaria se define en main.cpp (setenv TZ).
  Hasta que el reloj tenga una fecha valida, los eventos se guardan como "T+123s"
  (segundos desde el arranque).
*/
#include <Arduino.h>
#include <time.h>

// Inicializa SPI + SD y el log. Devuelve false si no hay tarjeta o falla el montaje; en ese
// caso sdLogMaintain() seguira intentando montarla (por ejemplo si se inserta mas tarde).
bool sdBegin(int8_t sck, int8_t miso, int8_t mosi, int8_t cs);

// Llamar en cada vuelta de loop(): avanza el recorte en curso y, si la tarjeta falta, la remonta (hot-plug)
void sdLogMaintain();
bool sdIsReady();

// ---------- Archivos genericos ----------
// Agrega una linea al final del archivo (lo crea si no existe)
bool sdAppendLine(const char *path, const String &line);

// Escribe (reemplaza) el contenido completo del archivo
bool sdWriteFile(const char *path, const String &content);

// Lee el archivo. Si es mas grande que maxBytes devuelve solo el final.
bool sdReadFile(const char *path, String &out, size_t maxBytes = 2048);

// Lee hasta maxLen bytes CRUDOS (binario, admite ceros) a 'buf'. Devuelve cuantos leyo (0 si falla).
size_t sdReadBytes(const char *path, uint8_t *buf, size_t maxLen);

bool   sdDeleteFile(const char *path);
bool   sdFileExists(const char *path);
size_t sdFileSize(const char *path);

// Capacidad y uso en MB
void sdInfo(uint32_t &totalMB, uint32_t &usedMB);

// Capacidad y uso en bytes (para mostrar tamaños chicos sin redondear a 0 MB)
void sdInfoBytes(uint64_t &total, uint64_t &used);

// Tamano actual del archivo del log en bytes (incluye lo guardado aparte durante un recorte)
uint64_t sdLogSize();

// Porcentaje usado de la tarjeta (0..100), o -1 si no se puede calcular
int sdUsedPercent();

// ---------- Log de eventos ----------
// Por aqui se informan los errores "SD_PERDIDA", "SD_LLENA" y "SD_RECORTE_FALLO". El recorte normal
// ("SD_RECORTADO") queda unicamente como una linea mas del log.
typedef void (*SdLogEventFn)(const String &event, const String &detail, bool isError);
void sdLogSetEventHandler(SdLogEventFn fn);

// true si el reloj del ESP32 ya tiene una fecha valida (sincronizado)
bool sdLogIsTimeSynced();

// Fecha y hora de un evento ocurrido cuando millis() valia eventMs. Si el reloj ya esta sincronizado, devuelve
// la fecha real del evento (hora actual menos el tiempo transcurrido); si no, "T+Ns" desde el arranque.
// Sirve para que los errores de antes de la sincronizacion salgan con fecha y hora reales una vez sincronizado.
String sdLogTimeAtMs(uint32_t eventMs);

// Hora actual del log como texto "YYYY-MM-DD HH:MM:SS" o "T+123s"
String sdLogNow();

// Ademas del log, cada evento se puede copiar a otro destino (por ejemplo ThingsBoard)
typedef void (*SdLogMirrorFn)(const String &event, const String &detail);
void sdLogSetMirror(SdLogMirrorFn fn);

// Guarda "fecha_hora;evento;detalle" al final del log (y lo muestra por Serial).
// mirror=false: solo log local (SD/consola), NO se copia al destino espejo (ThingsBoard). Lo usa el
// motor de alarmas para las entradas marcadas "no reporta al servidor".
bool sdLogEvent(const String &event, const String &detail = "", bool mirror = true);

// Lee el final del log (hasta maxBytes) en orden cronologico, incluidos los eventos guardados aparte
// durante un recorte
bool sdLogReadTail(String &out, size_t maxBytes = 2048);

// Borra todo el log
bool sdLogClear();

// Resumen: tamano, tope, recortes y uso de la tarjeta
void sdLogPrintStatus(Print &out);
