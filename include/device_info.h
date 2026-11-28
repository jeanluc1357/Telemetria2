#pragma once
/*
  Datos del equipo, editables y guardados en memoria permanente (NVS):
    - numero de serie   (por defecto: derivado del identificador unico del ESP32)
    - modelo            (por defecto: DEVICE_MODEL_DEFAULT de config.h)
    - ubicacion         (por defecto: vacio)
  Se ven y se cambian con el comando "Equipo" (consola, SMS de administrador con PIN o pagina del modo AP)
  y se informan a ThingsBoard como atributos (serie, modelo, ubicacion).
*/
#include <Arduino.h>

#define DEV_SERIE_MAX     24
#define DEV_MODELO_MAX    24
#define DEV_UBIC_MAX      40
#define DEV_SIM_MAX       20

void   devInfoBegin();
String devSerial();
String devModel();
String devLocation();

// Numero de telefono de la SIM del equipo. Se puede cargar a mano o autocompletar desde el modem (AT+CNUM).
String devSim();
void   devSetSim(const String &num);        // limpia, guarda en NVS (vacio = borra)

// Habilitacion global del Telealarma. Si esta deshabilitado, el equipo sigue monitoreando y registrando,
// pero NO envia SMS ni llamadas de alarma (ni el resumen de arranque). Se persiste en NVS.
bool   devEnabled();
void   devSetEnabled(bool on);

// Habilitacion de los AVISOS DEL SISTEMA (equipo iniciado, internet, cambio de canal, IO_CHIP_FALLO, etc.).
// Independiente del Telealarma: si esta deshabilitado, esos avisos no salen por SMS (si se siguen registrando).
// No afecta a las alarmas (las controla devEnabled) ni a las consultas on-demand (Estado siempre responde). Se persiste en NVS.
bool   devSysNotices();
void   devSetSysNotices(bool on);

// Habilitacion de la Ethernet (W5500). Si esta deshabilitada, el chip no se levanta (ni reintenta) y el equipo
// usa WiFi o datos moviles para ThingsBoard. Se persiste en NVS. El cambio se aplica en vivo (levanta/baja la interfaz).
bool   devEth();
void   devSetEth(bool on);

// Habilitacion de los DATOS MOVILES para ThingsBoard (cliente MQTT por celular del A7670). Si esta deshabilitada,
// ThingsBoard solo sale por Ethernet/WiFi (el modem sigue andando para SMS, voz y GPS). Se persiste en NVS. Se aplica en vivo.
bool   devCell();
void   devSetCell(bool on);

// field: "serie" | "modelo" | "ubicacion". Guarda y devuelve el resultado en msg.
bool   devInfoSet(const String &field, const String &value, String &msg);
void   devInfoPrint(Print &out);            // varias lineas
String devInfoOneLine();                    // "Modelo @ Ubicacion (S/N serie)" para el encabezado de Estado
