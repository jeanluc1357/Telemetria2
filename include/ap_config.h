#pragma once
/*
  Modo AP: el equipo crea su propia red WiFi y muestra una pagina para configurarlo desde el celular.

  - Se activa con el comando "Ap On" (consola, o SMS de administrador con PIN) y se apaga con "Ap Off",
    desde la propia pagina, o solo despues de AP_TIMEOUT_MS sin uso.
  - Cada vez que se activa se genera una clave nueva (WPA2). La respuesta del comando dice la red, la clave
    y la direccion: http://192.168.4.1 (en muchos celulares la pagina se abre sola al conectarse).
  - La pagina solo responde a quien esta conectado a esta red del equipo: aunque el servidor web quede
    activo, desde Ethernet o desde el WiFi de la oficina no se puede entrar.
  - Desde la pagina se configura: WiFi (con busqueda de redes), ThingsBoard, numeros autorizados, entradas
    (etiqueta, mensajes, aviso por SMS, LED), salidas (etiqueta y encender/apagar), y se puede reiniciar,
    volver a valores de fabrica y ejecutar cualquier comando. Todo pasa por los mismos comandos que la consola
    y los SMS, con permiso de administrador (y queda en el log como "pagina web").
  - El cliente WiFi y Ethernet siguen funcionando mientras el modo AP esta activo.
*/
#include <Arduino.h>

typedef void (*ApEventFn)(const String &event, const String &detail, bool isError);
void apSetEventHandler(ApEventFn fn);

bool apStart(const String &who, String &msg);   // activa el AP (msg: red, clave, direccion)
void apRequestStop(const String &why);          // lo apaga un instante despues (deja salir la respuesta)
bool apActive();
void apProcess();                               // llamar en cada vuelta de loop()
void apPrintStatus(Print &out);
