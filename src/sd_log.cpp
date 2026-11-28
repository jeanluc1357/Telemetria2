#include "sd_log.h"
#include "config.h"
#include <SPI.h>
#include <FS.h>
#include <SD.h>
#include <strings.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <vector>
#include <algorithm>

#if !defined(SDLOG_MAX_BYTES) || !defined(SDLOG_TRIM_PERCENT) || !defined(SDLOG_TRIM_AT_PERCENT) || !defined(SDLOG_COPY_CHUNK) || !defined(SDLOG_TRIM_RETRY_MS)
#error "Falta la configuracion nueva del log en config.h: copiar tambien el config.h entregado junto con sd_log.cpp (bloque SDLOG_*)"
#endif

// El tope debe caber en un entero de 32 bits con signo (fseek/ftell del ESP32) y el recorte debe tener sentido
static_assert((uint64_t)SDLOG_MAX_BYTES <= 2000000000ULL, "SDLOG_MAX_BYTES: maximo 2 GB");
static_assert(SDLOG_TRIM_PERCENT >= 1 && SDLOG_TRIM_PERCENT <= 90, "SDLOG_TRIM_PERCENT: entre 1 y 90");
static_assert(SDLOG_TRIM_AT_PERCENT >= 10 && SDLOG_TRIM_AT_PERCENT <= 100, "SDLOG_TRIM_AT_PERCENT: entre 10 y 100");

static bool         _ready = false;          // tarjeta montada y utilizable
static bool         _wantSd = false;         // sdBegin() ya fue llamado: si la tarjeta falta, se reintenta montarla
static int8_t       _cs = -1;
static uint32_t     lastRemountMs = 0;
static bool         remountMsgShown = false;
static bool         lostReported = false;    // ya se aviso la perdida de la tarjeta (se rearma al recuperarla)
static bool         lostAlertPending = false;
static SdLogEventFn _evFn = nullptr;

void sdLogSetEventHandler(SdLogEventFn fn) { _evFn = fn; }

static SdLogMirrorFn _mirrorFn = nullptr;
void sdLogSetMirror(SdLogMirrorFn fn) { _mirrorFn = fn; }

static void emit(const String &event, const String &detail, bool isError) {
  if (_evFn) _evFn(event, detail, isError);
}

// Eventos que ocurren mientras la tarjeta no esta (retirada, sin insertar al arrancar): se guardan
// en RAM (los ultimos SDLOG_RAM_LINES) y se vuelcan al log cuando la tarjeta vuelve.
static String   ramBuf[SDLOG_RAM_LINES];
static int      ramHead = 0, ramCount = 0;
static uint32_t ramDropped = 0;             // eventos que no entraron en la memoria (se descartaron los mas viejos)

static void ramPush(const String &line) {
  if (ramCount == SDLOG_RAM_LINES) {         // memoria llena: se descarta el mas viejo
    ramHead = (ramHead + 1) % SDLOG_RAM_LINES;
    ramCount--;
    ramDropped++;
  }
  ramBuf[(ramHead + ramCount) % SDLOG_RAM_LINES] = line;
  ramCount++;
}

static void logInit();      // mas abajo

// Monta la tarjeta. Sirve tanto para el arranque como para volver a montarla tras retirarla y reinsertarla.
static bool mountCard() {
  SD.end();                                  // libera un montaje anterior (no hace nada si no habia)
  bool ok = SD.begin(_cs, SPI, 4000000, SDLOG_MOUNT);
  if (ok && SD.cardType() == CARD_NONE) { SD.end(); ok = false; }
  return ok;
}

bool sdBegin(int8_t sck, int8_t miso, int8_t mosi, int8_t cs) {
  _cs = cs;
  _wantSd = true;                            // desde ahora, si la tarjeta falta se reintenta (ver sdLogMaintain)
  lastRemountMs = millis();
  SPI.begin(sck, miso, mosi, cs);
  _ready = mountCard();
  if (_ready) logInit();
  return _ready;
}

bool sdIsReady() { return _ready; }

// =====================================================================
//  Acceso a archivos (API estandar, con la ruta completa "<montaje>/<ruta>")
// =====================================================================
static void vpath(const char *p, char *buf, size_t n) { snprintf(buf, n, "%s%s", SDLOG_MOUNT, p); }

static bool fexists(const char *p, size_t *size = nullptr) {
  char b[96];
  vpath(p, b, sizeof(b));
  struct stat st;
  if (stat(b, &st) != 0) return false;
  if (size) *size = (size_t)st.st_size;
  return true;
}

static bool fremove(const char *p) {
  char b[96];
  vpath(p, b, sizeof(b));
  return remove(b) == 0;
}

static bool frename(const char *from, const char *to) {
  char a[96], b[96];
  vpath(from, a, sizeof(a));
  vpath(to, b, sizeof(b));
  return rename(a, b) == 0;
}

bool sdAppendLine(const char *path, const String &line) {
  if (!_ready) return false;
  char b[96];
  vpath(path, b, sizeof(b));
  FILE *f = fopen(b, "ab");
  if (!f) {
    Serial.printf("[SD] No se pudo abrir %s para escribir\n", path);
    return false;
  }
  String data = line + "\r\n";
  size_t n = fwrite(data.c_str(), 1, data.length(), f);
  fclose(f);                                 // cerrar = datos realmente guardados
  if (n != data.length()) {
    Serial.printf("[SD] Falló la escritura en %s\n", path);
    return false;
  }
  return true;
}

bool sdWriteFile(const char *path, const String &content) {
  if (!_ready) return false;
  char b[96];
  vpath(path, b, sizeof(b));
  FILE *f = fopen(b, "wb");                  // "wb" trunca el archivo
  if (!f) return false;
  size_t n = fwrite(content.c_str(), 1, content.length(), f);
  fclose(f);
  return n == content.length();
}

// Lee el final de un archivo (hasta maxBytes). coversStart = true si se leyo desde el principio del archivo;
// si no, se descarta la primera linea (queda cortada).
static bool readTailFile(const char *path, size_t maxBytes, String &out, bool &coversStart) {
  out = "";
  coversStart = false;
  char b[96];
  vpath(path, b, sizeof(b));
  FILE *f = fopen(b, "rb");
  if (!f) return false;
  fseek(f, 0, SEEK_END);
  long sz = ftell(f);
  if (sz < 0) { fclose(f); return false; }
  size_t start = ((size_t)sz > maxBytes) ? (size_t)sz - maxBytes : 0;
  coversStart = (start == 0);
  fseek(f, (long)start, SEEK_SET);
  out.reserve((size_t)sz - start);
  char buf[257];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf) - 1, f)) > 0) {
    buf[n] = 0;
    out += buf;
  }
  fclose(f);
  if (!coversStart) {
    int nl = out.indexOf('\n');
    out = (nl >= 0) ? out.substring(nl + 1) : String("");
  }
  return true;
}

bool sdReadFile(const char *path, String &out, size_t maxBytes) {
  out = "";
  if (!_ready) return false;
  bool cs;
  return readTailFile(path, maxBytes, out, cs);
}

bool sdDeleteFile(const char *path) {
  if (!_ready) return false;
  return fremove(path);
}

bool sdFileExists(const char *path) {
  if (!_ready) return false;
  return fexists(path);
}

size_t sdFileSize(const char *path) {
  if (!_ready) return 0;
  size_t n = 0;
  return fexists(path, &n) ? n : 0;
}

size_t sdReadBytes(const char *path, uint8_t *buf, size_t maxLen) {
  if (!_ready || !buf || maxLen == 0) return 0;
  File f = SD.open(path, FILE_READ);
  if (!f) return 0;
  size_t n = f.read(buf, maxLen);
  f.close();
  return n;
}

void sdInfo(uint32_t &totalMB, uint32_t &usedMB) {
  totalMB = usedMB = 0;
  if (!_ready) return;
  totalMB = (uint32_t)(SD.totalBytes() / (1024ULL * 1024ULL));
  usedMB  = (uint32_t)(SD.usedBytes()  / (1024ULL * 1024ULL));
}

void sdInfoBytes(uint64_t &total, uint64_t &used) {
  total = used = 0;
  if (!_ready) return;
  total = SD.totalBytes();
  used = SD.usedBytes();
}

int sdUsedPercent() {
  if (!_ready) return -1;
  uint64_t total = SD.totalBytes();
  if (total == 0) return -1;
  return (int)((SD.usedBytes() * 100ULL) / total);
}

// =====================================================================
//  Hora
// =====================================================================
// El reloj del ESP32 arranca en 1970; se considera valido si es posterior a 2024-01-01
bool sdLogIsTimeSynced() { return time(nullptr) > 1704067200; }

String sdLogTimeAtMs(uint32_t eventMs) {
  if (!sdLogIsTimeSynced()) return "T+" + String((unsigned long)(eventMs / 1000)) + "s";
  uint32_t elapsedS = (uint32_t)(millis() - eventMs) / 1000;      // seguro aunque millis() haya dado la vuelta
  time_t t = time(nullptr) - (time_t)elapsedS;
  struct tm tmv;
  localtime_r(&t, &tmv);
  char buf[24];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
  return String(buf);
}

String sdLogNow() {
  if (!sdLogIsTimeSynced()) {
    return "T+" + String((unsigned long)(millis() / 1000)) + "s";
  }
  time_t now = time(nullptr);
  struct tm tmv;
  localtime_r(&now, &tmv);              // aplica la zona horaria definida con TZ
  char buf[24];
  strftime(buf, sizeof(buf), "%Y-%m-%d %H:%M:%S", &tmv);
  return String(buf);
}

// =====================================================================
//  Log: un solo archivo con recorte por copia
// =====================================================================
#define SEG_HEADER "fecha_hora;evento;detalle"
#define F_MAIN SDLOG_DIR "/eventos.csv"    // el log
#define F_TMP  SDLOG_DIR "/eventos.tmp"    // copia en curso (incompleta: se descarta si se corta la luz)
#define F_NEW  SDLOG_DIR "/eventos.new"    // copia COMPLETA, lista para reemplazar al principal
#define F_PND  SDLOG_DIR "/eventos.pnd"    // eventos que llegaron mientras se copiaba

enum CmpState { CMP_IDLE, CMP_COPY };

static FILE    *curFp = nullptr;           // archivo principal abierto en modo agregar (se mantiene abierto entre eventos)
static size_t   fileBytes = 0;             // tamano del archivo principal
static bool     fileHasHeader = false;     // el principal ya tiene su encabezado
static String   recycleNote;               // aviso pendiente: se hizo un recorte
static String   trimFailNote;              // aviso pendiente: fallo un recorte (error)
static bool     fullAlertPending = false;
static bool     fullReported = false;
static bool     inEvent = false;           // evita recursion cuando el manejador de eventos vuelve a loguear
static uint32_t trims = 0;                 // recortes hechos desde el arranque
static uint32_t nextTrimTryMs = 0;         // no reintentar un recorte fallido antes de este momento
static bool     trimRetryArmed = false;    // hay un reintento pendiente (nextTrimTryMs vale)

// Recorte en curso
static CmpState cmp = CMP_IDLE;
static FILE    *cmpIn = nullptr;           // lee del principal (solo lectura mientras dura la copia)
static FILE    *cmpOut = nullptr;          // escribe la copia (F_TMP)
static FILE    *pndFp = nullptr;           // eventos que llegan durante la copia (F_PND)
static size_t   cmpPos = 0, cmpEnd = 0;    // posicion de lectura y largo del principal al empezar
static size_t   cmpDropped = 0;            // bytes descartados del principio
static size_t   pendBytes = 0;
static uint32_t cmpStartMs = 0;
static uint8_t  copyBuf[SDLOG_COPY_CHUNK];

// El archivo principal se mantiene abierto: en FAT cada open() recorre la carpeta y la cadena de clusters
// hasta el final del archivo, asi que abriendolo una sola vez, escribir cuesta lo mismo siempre.
//
// La escritura usa fwrite/fsync (API estandar), no File::println/flush de Arduino, porque estas ultimas NO
// informan si el dato llego a la tarjeta: con la SD retirada o llena el error pasaba inadvertido. Aqui un
// fallo de fopen, fwrite o fsync se detecta en el acto.
static void closeMain() {
  if (curFp) { fclose(curFp); curFp = nullptr; }
}

static bool openMain() {
  if (curFp) return true;
  char b[96];
  vpath(F_MAIN, b, sizeof(b));
  curFp = fopen(b, "ab");                    // "ab" crea el archivo si no existe
  if (!curFp) return false;
  setvbuf(curFp, NULL, _IONBF, 0);           // sin buffer intermedio: un fallo se ve en la propia escritura
  return true;
}

// Escribe una linea y la confirma en la tarjeta (fsync)
static bool appendRaw(FILE *fp, const String &line) {
  String data = line + "\r\n";
  size_t n = fwrite(data.c_str(), 1, data.length(), fp);
  return n == data.length() && fsync(fileno(fp)) == 0;
}

static bool appendMain(const String &line) {
  if (!openMain()) return false;
  if (!appendRaw(curFp, line)) { closeMain(); return false; }
  return true;
}

// Copia todo 'path' al final de 'out'. skipHeader: si su primera linea es el encabezado del log, no se copia.
static bool appendFileTo(FILE *out, const char *path, bool skipHeader) {
  char b[96];
  vpath(path, b, sizeof(b));
  FILE *in = fopen(b, "rb");
  if (!in) return false;
  if (skipHeader) {
    char first[sizeof(SEG_HEADER) + 8];
    bool isHeader = fgets(first, sizeof(first), in) && strncmp(first, "fecha_hora;", 11) == 0;
    if (!isHeader) fseek(in, 0, SEEK_SET);
  }
  bool ok = true;
  size_t n;
  while ((n = fread(copyBuf, 1, sizeof(copyBuf), in)) > 0) {
    if (fwrite(copyBuf, 1, n, out) != n) { ok = false; break; }
  }
  fclose(in);
  return ok;
}

static uint64_t triggerBytes() {
  return (uint64_t)SDLOG_MAX_BYTES * (uint64_t)SDLOG_TRIM_AT_PERCENT / 100ULL;
}

// ¿Hay que liberar espacio? (uso sobre el limite, o muy poco espacio libre). Solo sirve para decidir si un
// fallo de escritura es "tarjeta llena" o "tarjeta retirada".
static bool needSpace() {
  uint64_t total = SD.totalBytes();
  if (total == 0) return false;               // no se puede calcular
  uint64_t used = SD.usedBytes();
  if (used * 100ULL >= total * (uint64_t)SDLOG_MAX_USED_PERCENT) return true;
  return (total > used) && (total - used) < (uint64_t)SDLOG_MIN_FREE_BYTES;
}

// ---------------------------------------------------------------------
//  Recorte
// ---------------------------------------------------------------------
static void cmpClose() {
  if (cmpIn)  { fclose(cmpIn);  cmpIn = nullptr; }
  if (cmpOut) { fclose(cmpOut); cmpOut = nullptr; }
  if (pndFp)  { fclose(pndFp);  pndFp = nullptr; }
}

// Pone los eventos pendientes al final del principal (si queda alguno) y borra el archivo de pendientes
static bool mergePendingIntoMain() {
  size_t sz = 0;
  if (!fexists(F_PND, &sz)) return true;
  bool ok = true;
  if (sz > 0) {
    closeMain();
    char b[96];
    vpath(F_MAIN, b, sizeof(b));
    FILE *out = fopen(b, "ab");
    if (!out) return false;
    fseek(out, 0, SEEK_END);
    if (ftell(out) == 0) {                                   // el principal no existia: lleva su encabezado
      String h = String(SEG_HEADER) + "\r\n";
      ok = fwrite(h.c_str(), 1, h.length(), out) == h.length();
    }
    if (ok) ok = appendFileTo(out, F_PND, false);
    if (ok) ok = (fflush(out) == 0) && (fsync(fileno(out)) == 0);
    fclose(out);
  }
  if (ok) fremove(F_PND);
  return ok;
}

static void refreshMainSize() {
  size_t sz = 0;
  fileBytes = fexists(F_MAIN, &sz) ? sz : 0;
  fileHasHeader = fileBytes > 0;
}

// El recorte fallo: se vuelve al estado normal (el principal sigue intacto) y se reintenta mas tarde
static void abortCompaction(const String &why) {
  cmpClose();
  fremove(F_TMP);
  cmp = CMP_IDLE;
  mergePendingIntoMain();                    // los eventos guardados aparte vuelven al principal
  refreshMainSize();
  trimFailNote = why;
  nextTrimTryMs = millis() + SDLOG_TRIM_RETRY_MS;
  trimRetryArmed = true;
}

static bool startCompaction() {
  closeMain();
  size_t sz = 0;
  if (!fexists(F_MAIN, &sz) || sz == 0) return false;

  size_t drop = (size_t)((uint64_t)sz * (uint64_t)SDLOG_TRIM_PERCENT / 100ULL);
  size_t keep = sz - drop;

  // Hace falta lugar para la copia (lo que se conserva) mas un margen
  uint64_t total = SD.totalBytes(), used = SD.usedBytes();
  if (total > 0) {
    uint64_t freeB = total > used ? total - used : 0;
    uint64_t needB = (uint64_t)keep + (uint64_t)SDLOG_MIN_FREE_BYTES + 65536ULL;
    if (freeB < needB) {
      trimFailNote = "no hay espacio libre para la copia: se necesitan " + String((unsigned long)(needB / (1024ULL * 1024ULL)) + 1UL) +
                     " MB y hay " + String((unsigned long)(freeB / (1024ULL * 1024ULL))) + " MB";
      nextTrimTryMs = millis() + SDLOG_TRIM_RETRY_MS;
      trimRetryArmed = true;
      return false;
    }
  }

  char pin[96], pout[96], ppnd[96];
  vpath(F_MAIN, pin, sizeof(pin));
  vpath(F_TMP, pout, sizeof(pout));
  vpath(F_PND, ppnd, sizeof(ppnd));
  fremove(F_TMP);                            // restos de un intento anterior
  fremove(F_PND);

  cmpIn = fopen(pin, "rb");
  cmpOut = cmpIn ? fopen(pout, "wb") : nullptr;
  pndFp = cmpOut ? fopen(ppnd, "wb") : nullptr;
  if (!cmpIn || !cmpOut || !pndFp) {
    cmpClose();
    fremove(F_TMP);
    fremove(F_PND);
    trimFailNote = "no se pudieron abrir los archivos para el recorte";
    nextTrimTryMs = millis() + SDLOG_TRIM_RETRY_MS;
    trimRetryArmed = true;
    return false;
  }
  setvbuf(pndFp, NULL, _IONBF, 0);

  // Ir hasta el final de la primera linea que cae dentro de lo descartado: la copia empieza en una linea completa
  fseek(cmpIn, (long)drop, SEEK_SET);
  size_t pos = drop;
  int c;
  while ((c = fgetc(cmpIn)) != EOF) {
    pos++;
    if (c == '\n') break;
  }
  if (c == EOF) {                            // no hay ninguna linea completa mas alla del corte
    cmpClose();
    fremove(F_TMP);
    fremove(F_PND);
    trimFailNote = "el archivo no tiene lineas completas para conservar";
    nextTrimTryMs = millis() + SDLOG_TRIM_RETRY_MS;
    trimRetryArmed = true;
    return false;
  }

  String h = String(SEG_HEADER) + "\r\n";    // el encabezado estaba en lo descartado
  if (fwrite(h.c_str(), 1, h.length(), cmpOut) != h.length()) {
    cmpClose();
    fremove(F_TMP);
    fremove(F_PND);
    trimFailNote = "error de escritura al iniciar el recorte";
    nextTrimTryMs = millis() + SDLOG_TRIM_RETRY_MS;
    trimRetryArmed = true;
    return false;
  }

  cmpPos = pos;
  cmpEnd = sz;
  cmpDropped = pos;
  pendBytes = 0;
  cmpStartMs = millis();
  cmp = CMP_COPY;
  Serial.printf("[SD] Recorte del log: se descartan %lu KB de %lu KB y se copia el resto en segundo plano\n",
                (unsigned long)(cmpDropped / 1024), (unsigned long)(sz / 1024));
  return true;
}

// Termina el reemplazo a partir de una copia COMPLETA (F_NEW). Se usa tambien al arrancar si el corte de luz
// ocurrio en esta etapa: F_NEW ya incluye los eventos pendientes, asi que F_PND se descarta sin agregarlo.
static bool replaceMainWithNew() {
  fremove(F_PND);
  if (fexists(F_MAIN) && !fremove(F_MAIN)) return false;
  return frename(F_NEW, F_MAIN);
}

static void finalizeCompaction() {
  // 1) agregar los eventos pendientes al final de la copia
  if (pndFp) { fclose(pndFp); pndFp = nullptr; }
  if (pendBytes > 0 && !appendFileTo(cmpOut, F_PND, false)) { abortCompaction("error al agregar los eventos pendientes"); return; }
  if (fflush(cmpOut) != 0 || fsync(fileno(cmpOut)) != 0) { abortCompaction("error al confirmar la copia en la tarjeta"); return; }
  fclose(cmpOut); cmpOut = nullptr;
  fclose(cmpIn);  cmpIn = nullptr;

  // 2) la copia completa pasa a llamarse .new: desde aqui es la version valida
  if (!frename(F_TMP, F_NEW)) { abortCompaction("no se pudo renombrar la copia"); return; }

  // 3) reemplazo del principal
  if (!replaceMainWithNew()) {
    cmp = CMP_IDLE;
    trimFailNote = "no se pudo reemplazar el archivo del log (se recupera al reiniciar o al remontar la tarjeta)";
    return;
  }

  size_t before = cmpEnd;
  refreshMainSize();
  cmp = CMP_IDLE;
  trims++;
  trimRetryArmed = false;
  char buf[160];
  snprintf(buf, sizeof(buf), "recorte del log: se descartaron %lu KB de lo más viejo, quedan %lu KB (antes %lu KB), duró %lu s",
           (unsigned long)(cmpDropped / 1024), (unsigned long)(fileBytes / 1024), (unsigned long)(before / 1024),
           (unsigned long)((millis() - cmpStartMs) / 1000));
  recycleNote = String(buf);
}

// Un paso de la copia (SDLOG_COPY_CHUNK bytes). Se llama desde sdLogMaintain() en cada vuelta de loop().
static void compactStep() {
  if (cmp != CMP_COPY) return;
  if (cmpPos < cmpEnd) {
    size_t n = cmpEnd - cmpPos;
    if (n > sizeof(copyBuf)) n = sizeof(copyBuf);
    if (fread(copyBuf, 1, n, cmpIn) != n) { abortCompaction("error de lectura durante el recorte"); return; }
    if (fwrite(copyBuf, 1, n, cmpOut) != n) { abortCompaction("error de escritura durante el recorte (¿tarjeta llena o retirada?)"); return; }
    cmpPos += n;
    return;
  }
  finalizeCompaction();
}

// ---------------------------------------------------------------------
//  Arranque / recuperacion
// ---------------------------------------------------------------------
// "e0000012.csv" (con o sin ruta) -> 12. Es el formato de las versiones anteriores (log por segmentos).
static bool parseSegName(const char *full, uint32_t &seq) {
  const char *name = strrchr(full, '/');
  name = name ? name + 1 : full;
  if (strlen(name) != 12) return false;
  if (name[0] != 'e' && name[0] != 'E') return false;
  uint32_t v = 0;
  for (int i = 1; i <= 7; i++) {
    if (name[i] < '0' || name[i] > '9') return false;
    v = v * 10 + (uint32_t)(name[i] - '0');
  }
  if (strcasecmp(name + 8, ".csv") != 0) return false;
  seq = v;
  return true;
}

// Version anterior: el log estaba repartido en /log/e0000001.csv, e0000002.csv... Se reunen en el archivo
// unico, en orden (el mas viejo se renombra, sin copiarlo, y a continuacion se agregan los demas).
static void migrateOldSegments() {
  char d[96];
  vpath(SDLOG_DIR, d, sizeof(d));
  std::vector<uint32_t> seqs;
  DIR *dir = opendir(d);
  if (!dir) return;
  struct dirent *e;
  while ((e = readdir(dir)) != nullptr) {
    uint32_t s;
    if (parseSegName(e->d_name, s)) seqs.push_back(s);
  }
  closedir(dir);
  if (seqs.empty()) return;
  std::sort(seqs.begin(), seqs.end());

  char seg[40];
  snprintf(seg, sizeof(seg), "%s/e%07lu.csv", SDLOG_DIR, (unsigned long)seqs[0]);
  if (!frename(seg, F_MAIN)) return;
  if (seqs.size() > 1) {
    char b[96];
    vpath(F_MAIN, b, sizeof(b));
    FILE *out = fopen(b, "ab");
    if (out) {
      for (size_t i = 1; i < seqs.size(); i++) {
        snprintf(seg, sizeof(seg), "%s/e%07lu.csv", SDLOG_DIR, (unsigned long)seqs[i]);
        if (appendFileTo(out, seg, true)) fremove(seg);
      }
      fclose(out);
    }
  }
  Serial.printf("[SD] Log por segmentos de versiones anteriores reunido en un solo archivo (%u segmento(s))\n", (unsigned)seqs.size());
}

// Estado en que pudo quedar la tarjeta si se corto la luz (o se retiro) durante un recorte
static void recoverLeftovers() {
  if (fexists(F_NEW)) {                      // copia completa (con los pendientes ya incluidos): es la valida
    if (replaceMainWithNew()) {
      Serial.println("[SD] Recorte interrumpido: se completó el reemplazo del log al arrancar");
      recycleNote = "se completó al arrancar un recorte del log que había quedado interrumpido";
    }
  }
  if (fexists(F_TMP)) fremove(F_TMP);        // copia incompleta: se descarta (el principal esta intacto)
  mergePendingIntoMain();                    // eventos que llegaron durante una copia interrumpida
}

static void logInit() {
  uint32_t t0 = millis();
  closeMain();
  cmpClose();
  cmp = CMP_IDLE;

  char d[96];
  vpath(SDLOG_DIR, d, sizeof(d));
  mkdir(d, 0777);                            // si ya existe, no pasa nada

  if (!fexists(F_MAIN)) {
    migrateOldSegments();
    if (!fexists(F_MAIN) && fexists("/eventos.csv")) {       // archivo unico de las primeras versiones
      if (frename("/eventos.csv", F_MAIN)) Serial.println("[SD] /eventos.csv incorporado como log");
    }
  }
  recoverLeftovers();
  refreshMainSize();
  fullReported = false;
  trimRetryArmed = false;

  Serial.printf("SD: %lu MB, usada %d%% | log: %lu KB de %lu KB de tope (arranque del log: %lu ms)\n",
                (unsigned long)(SD.totalBytes() / (1024ULL * 1024ULL)), sdUsedPercent(),
                (unsigned long)(fileBytes / 1024), (unsigned long)((uint64_t)SDLOG_MAX_BYTES / 1024ULL),
                (unsigned long)(millis() - t0));
}

// Si el archivo llego al umbral, empieza el recorte (una sola vez; si falla, reintenta pasado SDLOG_TRIM_RETRY_MS)
static void maybeStartCompaction() {
  if (cmp != CMP_IDLE || !_ready || fileBytes < triggerBytes()) return;
  if (trimRetryArmed && (int32_t)(millis() - nextTrimTryMs) < 0) return;
  startCompaction();
}

// Escribe una linea en el log. Durante un recorte va al archivo de pendientes.
static bool writeLine(const String &line) {
  size_t need = line.length() + 2;           // + \r\n

  for (int attempt = 0; attempt < 3; attempt++) {
    bool ok = true;
    if (cmp == CMP_COPY) {
      if (!pndFp) {
        char b[96];
        vpath(F_PND, b, sizeof(b));
        pndFp = fopen(b, "ab");
        if (pndFp) setvbuf(pndFp, NULL, _IONBF, 0);
      }
      ok = pndFp && appendRaw(pndFp, line);
      if (ok) { pendBytes += need; fullReported = false; return true; }
      if (pndFp) { fclose(pndFp); pndFp = nullptr; }         // se reabre en el proximo intento
    } else {
      if (!fileHasHeader) {
        ok = appendMain(SEG_HEADER);          // el archivo nuevo empieza con su encabezado
        if (ok) { fileBytes += strlen(SEG_HEADER) + 2; fileHasHeader = true; }
      }
      if (ok) ok = appendMain(line);
      if (ok) {
        fileBytes += need;
        fullReported = false;
        maybeStartCompaction();
        return true;
      }
      closeMain();                            // se reabre en el proximo intento
    }
  }

  Serial.println("[SD] No se pudo escribir en el log");
  if (needSpace() && !fullReported) { fullReported = true; fullAlertPending = true; }
  return false;
}

// Mensaje de error y avisos pendientes; se llaman con el estado del log ya consistente
static void flushNotices() {
  if (recycleNote.length() > 0) {
    String n = recycleNote;
    recycleNote = "";
    String line = sdLogNow() + ";SD_RECORTADO;" + n;
    Serial.println("[LOG] " + line);
    if (_ready) writeLine(line);             // solo queda en el log (no pasa por el manejador de eventos)
  }
  if (trimFailNote.length() > 0) {
    String n = trimFailNote;
    trimFailNote = "";
    emit("SD_RECORTE_FALLO", n + " | se reintenta en " + String((unsigned long)(SDLOG_TRIM_RETRY_MS / 60000UL)) + " min", true);
  }
  if (lostAlertPending) {
    lostAlertPending = false;
    emit("SD_PERDIDA", String("la tarjeta SD dejó de responder (retirada o falla): los eventos se guardan en memoria y se "
                              "reintenta montarla cada ") + String((unsigned long)(SDLOG_REMOUNT_MS / 1000)) + " s", true);
  }
  if (fullAlertPending) {
    fullAlertPending = false;
    char buf[112];
    snprintf(buf, sizeof(buf), "la tarjeta está al %d%% y no se puede escribir el log: liberar espacio", sdUsedPercent());
    emit("SD_LLENA", String(buf), true);
  }
}

// Evita que el texto rompa el formato del CSV
static String sanitize(String s) {
  s.replace('\r', ' ');
  s.replace('\n', ' ');
  s.replace(';', ',');
  return s;
}

// La tarjeta dejo de responder: se cierra todo, se desmonta y se espera a que vuelva.
// Lo que haya quedado a medias de un recorte se resuelve al volver a montarla (recoverLeftovers).
static void markLost() {
  closeMain();
  cmpClose();
  cmp = CMP_IDLE;
  SD.end();
  _ready = false;
  lastRemountMs = millis();
  remountMsgShown = false;
  if (!lostReported) { lostReported = true; lostAlertPending = true; }   // se avisa una sola vez por perdida
}

static void runNotices() {
  if (inEvent) return;
  inEvent = true;              // el manejador puede volver a loguear: se permite, sin repetir los avisos
  flushNotices();
  inEvent = false;
}

bool sdLogEvent(const String &event, const String &detail, bool mirror) {
  String line = sdLogNow() + ";" + sanitize(event) + ";" + sanitize(detail);
  Serial.println("[LOG] " + line);
  if (mirror && _mirrorFn) _mirrorFn(event, detail);

  if (!_wantSd) return false;                // la SD nunca se inicializo
  if (!_ready) {                             // tarjeta ausente: se guarda en memoria hasta recuperarla
    ramPush(line);
    return false;
  }

  bool ok = writeLine(line);
  if (!ok && !needSpace()) {
    // No es falta de espacio: la tarjeta dejo de responder
    ramPush(line);
    markLost();
  }
  runNotices();
  return ok;
}

// Llamar en cada vuelta de loop(): avanza el recorte en curso y, si la tarjeta falta (retirada o no insertada
// al arrancar), intenta volver a montarla cada SDLOG_REMOUNT_MS. Al lograrlo vuelca al log los eventos
// guardados en memoria.
void sdLogMaintain() {
  if (!_wantSd) return;

  if (_ready) {
    maybeStartCompaction();                  // por si el archivo ya estaba sobre el umbral al arrancar
    if (cmp == CMP_COPY) {
      // Normalmente un trozo por vuelta. Si los eventos llegan tan rapido que lo guardado aparte ya pasa
      // del 5% del tope, se copia mas rapido (16 trozos por vuelta) para que el archivo no crezca sin limite.
      int chunks = ((uint64_t)pendBytes * 100ULL > (uint64_t)SDLOG_MAX_BYTES * 5ULL) ? 16 : 1;
      for (int i = 0; i < chunks && cmp == CMP_COPY; i++) compactStep();
      runNotices();                          // avisos del recorte (terminado o fallido)
    } else if (trimFailNote.length() > 0 || recycleNote.length() > 0) {
      runNotices();
    }
    return;
  }

  uint32_t now = millis();
  if (now - lastRemountMs < SDLOG_REMOUNT_MS) return;
  lastRemountMs = now;

  if (!mountCard()) {
    if (!remountMsgShown) {
      remountMsgShown = true;
      Serial.printf("[SD] sin tarjeta: se reintenta montarla cada %lu s\n", (unsigned long)(SDLOG_REMOUNT_MS / 1000));
    }
    return;
  }

  // Volvio: se rearma el estado del log y se vuelcan, en orden, los eventos guardados en memoria
  _ready = true;
  logInit();
  int saved = 0;
  uint32_t dropped = ramDropped;
  while (ramCount > 0) {
    if (!writeLine(ramBuf[ramHead])) {       // fallo de nuevo: se vuelve a esperar (lo pendiente sigue en memoria)
      markLost();
      runNotices();
      return;
    }
    ramHead = (ramHead + 1) % SDLOG_RAM_LINES;
    ramCount--;
    saved++;
  }
  ramDropped = 0;
  lostReported = false;                      // recuperada: la proxima perdida se avisa de nuevo

  char buf[112];
  snprintf(buf, sizeof(buf), "SD de nuevo disponible: %d evento(s) guardados desde memoria, %lu perdidos",
           saved, (unsigned long)dropped);
  String line = sdLogNow() + ";SD_RECUPERADA;" + String(buf);
  Serial.println("[LOG] " + line);
  writeLine(line);
  runNotices();
}

bool sdLogReadTail(String &out, size_t maxBytes) {
  out = "";
  if (!_ready) return false;
  closeMain();                               // se reabre solo en la proxima escritura

  // Lo mas nuevo puede estar en el archivo de pendientes (si hay un recorte en curso)
  size_t pendSz = 0;
  bool hasPnd = fexists(F_PND, &pendSz) && pendSz > 0;
  String pend, mainPart;
  bool any = false;
  if (hasPnd) {
    bool cs2;
    if (readTailFile(F_PND, maxBytes, pend, cs2)) any = true;
  }
  size_t remain = (maxBytes > pendSz) ? (maxBytes - pendSz) : 0;
  if (remain > 0) {
    bool cs = false;
    if (readTailFile(F_MAIN, remain, mainPart, cs)) {
      any = true;
      if (cs && mainPart.startsWith("fecha_hora;")) {        // sin el encabezado
        int nl = mainPart.indexOf('\n');
        mainPart = (nl >= 0) ? mainPart.substring(nl + 1) : String("");
      }
    }
  }
  out = mainPart + pend;
  return any;
}

bool sdLogClear() {
  if (!_ready) return false;
  closeMain();
  cmpClose();
  cmp = CMP_IDLE;
  bool ok = true;
  const char *files[] = { F_MAIN, F_TMP, F_NEW, F_PND, "/eventos.csv" };
  for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
    if (fexists(files[i])) ok &= fremove(files[i]);
  }
  // restos del formato por segmentos
  char d[96];
  vpath(SDLOG_DIR, d, sizeof(d));
  DIR *dir = opendir(d);
  if (dir) {
    std::vector<uint32_t> seqs;
    struct dirent *e;
    while ((e = readdir(dir)) != nullptr) {
      uint32_t s;
      if (parseSegName(e->d_name, s)) seqs.push_back(s);
    }
    closedir(dir);
    for (size_t i = 0; i < seqs.size(); i++) {
      char seg[40];
      snprintf(seg, sizeof(seg), "%s/e%07lu.csv", SDLOG_DIR, (unsigned long)seqs[i]);
      ok &= fremove(seg);
    }
  }
  fileBytes = 0;
  fileHasHeader = false;
  fullReported = false;
  trimRetryArmed = false;
  return ok;
}

void sdLogPrintStatus(Print &out) {
  if (!_ready) {
    out.printf("Log: SD NO DISPONIBLE (se reintenta cada %lu s) | %d evento(s) en memoria, %lu perdidos\n",
               (unsigned long)(SDLOG_REMOUNT_MS / 1000), ramCount, (unsigned long)ramDropped);
    return;
  }
  size_t pendSz = 0;
  if (cmp == CMP_COPY) fexists(F_PND, &pendSz);
  uint64_t cap = (uint64_t)SDLOG_MAX_BYTES;
  out.printf("Log: archivo único %s | %lu KB de %lu KB de tope (%d%%)\n", F_MAIN,
             (unsigned long)(fileBytes / 1024), (unsigned long)(cap / 1024ULL), (int)((uint64_t)(fileBytes + pendSz) * 100ULL / cap));
  out.printf("Recorte: al llegar al %d%% del tope (%lu KB) se descarta el %d%% más viejo | recortes hechos: %lu\n",
             SDLOG_TRIM_AT_PERCENT, (unsigned long)(triggerBytes() / 1024ULL), SDLOG_TRIM_PERCENT, (unsigned long)trims);
  if (cmp == CMP_COPY) {
    out.printf("Recorte EN CURSO: copiado %d%% | eventos guardados aparte: %lu KB\n",
               cmpEnd ? (int)((uint64_t)cmpPos * 100ULL / cmpEnd) : 0, (unsigned long)(pendSz / 1024));
  }
  out.printf("Tarjeta: usada %d%%\n", sdUsedPercent());
}

uint64_t sdLogSize() {
  if (!_ready) return 0;
  size_t pendSz = 0;
  if (cmp == CMP_COPY) fexists(F_PND, &pendSz);
  return (uint64_t)fileBytes + pendSz;
}
