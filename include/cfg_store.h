#pragma once
/*
  cfg_store — almacen de configuracion del motor de alarmas.

  La configuracion vive en archivos de texto key=value en la SD (ver CFG_DIR en config.h):
    /cfg/entradas.txt   una seccion [entN] por entrada digital (etiqueta, mensajes, modo de alarma, aviso SMS)
    /cfg/analog.txt     secciones [vint] y [vext] (umbral bajo/alto, histeresis, modo)
    /cfg/reglas.txt     secciones [R1]..[R8] (expresion SOP, mensajes, habilitada)
    /cfg/telefonos.txt  una seccion por numero (rol, alarmas suscritas, medios)

  Al arrancar:
    - si hay SD y el archivo existe, se lee;
    - si falta el archivo, se genera con valores por defecto y se guarda;
    - si no hay SD, se restaura del espejo en NVS; si tampoco hay, defaults en RAM.
  Cada archivo se refleja en NVS (respaldo). Cada setter reescribe el archivo (SD, atomico) y el espejo (NVS).

  FASE 1: carga/guarda, defaults y modelo de datos. La evaluacion de alarmas (fases 2-3) y el
  ruteo/despacho (fases 4-6) se construyen sobre estas estructuras.
*/
#include <Arduino.h>
#include "config.h"

// medios de notificación por alarma (bitmask): SMS, llamada de voz (audio), ambas o ninguno
#define MEDIO_NONE  0
#define MEDIO_SMS   1
#define MEDIO_AUDIO 2
#define MEDIO_AMBAS 3

// clase de una entrada digital: Alarma (rojo, cuenta como equipo en alarma) o Estado (amarillo, informativa)
#define CFG_CLASE_ALARMA 0
#define CFG_CLASE_ESTADO 1

// ---------- Modelo de datos ----------
struct DigInCfg {
  String  label;       // "" = por defecto "EntN"
  String  msgAlarma;   // mensaje al entrar en alarma
  String  msgNormal;   // mensaje al normalizar
  uint8_t modo;        // CFG_DIG_SIN / CFG_DIG_ALTA / CFG_DIG_BAJA
  uint8_t clase;       // CFG_CLASE_ALARMA (rojo) / CFG_CLASE_ESTADO (amarillo, informativa)
  uint8_t medios;      // a quién se avisa: bitmask MEDIO_SMS|MEDIO_AUDIO (ninguno/sms/audio/ambas)
  uint16_t retardo;    // retardo a la deteccion (0..9999); 0 = sin retardo. Unidad en retUnidad
  uint8_t  retUnidad;  // 0 = segundos, 1 = minutos
  bool     avisoRepo;  // avisar la reposicion (vuelta a normal); false = no avisa el "normal" (igual loguea)
  bool     habilitada; // entrada habilitada; false = ignorada (nunca en alarma)
  bool     reporta;    // reportar al servidor (ThingsBoard): true = su estado y sus alarmas se publican; false = no
  String  audioIn;     // audio (archivo en SD) a reproducir al ENTRAR en alarma ("" = sin voz)
  String  audioOut;    // audio a reproducir al SALIR de alarma ("" = sin voz)
};

struct AnaCfg {
  String  label;
  float   baja;        // umbral bajo (V)
  float   alta;        // umbral alto (V)
  float   hist;        // histeresis (V)
  uint8_t modo;        // CFG_ANA_BAJA / CFG_ANA_ALTA / CFG_ANA_AMBAS
  uint8_t medios;      // bitmask MEDIO_SMS|MEDIO_AUDIO
  String  audioIn;     // audio al ENTRAR (sobretension) ("" = sin voz)
  String  audioOut;    // audio al SALIR ("" = sin voz)
};

struct ReglaCfg {
  String  expr;        // expresion SOP, ej. "ent1=1 & ent3=0 | vext<11.5"
  String  msgAlarma;
  String  msgNormal;
  bool    on;          // habilitada
  uint8_t medios;      // bitmask MEDIO_SMS|MEDIO_AUDIO
  String  audioIn;     // audio al ACTIVARSE la regla ("" = sin voz)
  String  audioOut;    // audio al normalizarse ("" = sin voz)
};

struct TelCfg {
  String  numero;      // "+54911..."
  String  rol;         // "admin" / "user" ...
  String  alarmas;     // lista separada por coma, ej "ent1,ent5,vext,R1" o "*"
  String  medios;      // lista separada por coma, ej "sms,audio,mqtt"
};

// Opciones globales del motor de alarmas por voz (seccion [voz] en /cfg/voz.txt)
struct VozCfg {
  bool     ackReq;         // exigir que el que atiende confirme con una tecla (DTMF)
  char     ackTecla;       // tecla de confirmacion ('0'..'9','*','#')
  uint8_t  reintentos;     // reproducciones extra del audio si no confirman (0..3)
  int8_t   silDesde;       // hora de inicio del horario de silencio (0..23); -1 = sin silencio
  int8_t   silHasta;       // hora de fin del horario de silencio (0..23)
  uint16_t antirreboteSeg; // no repetir la voz de la misma alarma/sentido antes de N seg (0 = sin limite)
  bool     smsFallback;    // si un telefono con medio audio no atiende/confirma, mandarle un SMS
};

// ---------- Ciclo de vida ----------
// Carga todos los archivos (o genera defaults / restaura de NVS). Llamar en setup(), despues de sdBegin().
void cfgBegin();

// ---------- Acceso de solo lectura ----------
const DigInCfg& cfgDigIn(uint8_t n);   // n = 1..CFG_DIGIN_COUNT
const AnaCfg&   cfgAna(uint8_t i);     // i = 0 (vint) / 1 (vext)
const ReglaCfg& cfgRegla(uint8_t i);   // i = 0..CFG_RULE_COUNT-1  (R1 = indice 0)
uint8_t         cfgTelCount();
const TelCfg&   cfgTel(uint8_t i);     // i = 0..cfgTelCount()-1
String          cfgAdminPhone();       // numero del 1er telefono con rol "admin" (o el 1ro, o "" si no hay)
const VozCfg&   cfgVoz();              // opciones globales de la voz

// Etiqueta efectiva ("EntN" / "vint" / "vext" si no hay propia)
String cfgDigInLabel(uint8_t n);
String cfgAnaLabel(uint8_t i);

// id estable de una fuente: "ent1".."ent20", "vint", "vext", "R1".."R8"
String cfgDigInId(uint8_t n);
String cfgAnaId(uint8_t i);
String cfgReglaId(uint8_t i);

// ---------- Estado ----------
bool cfgOnSD();     // true si la config se esta persistiendo en la SD (no solo NVS)
void cfgPrintStatus(Print &out);   // resumen legible (consola / SMS)

// ---------- Modificacion (persisten SD + NVS) ----------
// Devuelven false y cargan 'msg' con el motivo si el valor es invalido.
bool cfgSetDigIn(uint8_t n, const String &key, const String &val, String &msg);   // key: label|alarma|clase|habilitada|reporta|retardo|reposicion|msg_alarma|msg_normal|medios|audio_in|audio_out
bool cfgSetAna(uint8_t i, const String &key, const String &val, String &msg);     // key: label|baja|alta|hist|modo|medios|audio_in|audio_out
bool cfgSetRegla(uint8_t i, const String &key, const String &val, String &msg);   // key: expr|msg_alarma|msg_normal|on|medios|audio_in|audio_out
bool cfgSetTel(const String &numero, const String &rol, const String &alarmas, const String &medios, String &msg);
bool cfgDelTel(const String &numero, String &msg);
bool cfgSetVoz(const String &key, const String &val, String &msg);   // key: ack|tecla|reintentos|sil_desde|sil_hasta|antirrebote|sms_fallback

// medios de notificación: texto <-> bitmask MEDIO_*
uint8_t     cfgMediosParse(const String &v);   // "sms|audio|ambas|ninguno" o 0..3 -> bitmask
const char* cfgMediosWord(uint8_t m);          // bitmask -> "sms|audio|ambas|ninguno"
