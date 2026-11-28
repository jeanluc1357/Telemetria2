# Diseño — Motor de Alarmas Telemetría

Nov 20, 2026 · Gustavo

Dispositivo: LilyGO T-A7670G R2 (ESP32-WROVER-E + A7670G 4G/LTE + GPS). Firmware PlatformIO/Arduino.

## Objetivo y alcance

Motor de alarmas totalmente programable y persistente en SD, que decide, arma el mensaje y elige a quién y cómo enviarlo. Toda la lógica y los textos viven en archivos de texto editables en la SD, con respaldo en NVS.

El sistema debe:

- Generar alarma según el estado de cada **entrada digital** (20 entradas), definible por entrada: alarma en alto, en bajo, o sin alarma.
- Generar alarma según el valor de cada **entrada analógica** (batería interna y externa), por umbral **alto** y **bajo**, con histéresis.
- Evaluar hasta **8 condiciones combinadas** (lógica SOP: OR de grupos AND) que mezclan entradas digitales y analógicas, ej. `(ent1=1 & ent3=0) | vext<11.5`.
- Permitir programar todo lo anterior por **AP, SMS y MQTT**.
- Definir **por teléfono** qué alarmas recibe cada número y por qué medio.
- Cargar mensajes de entrada/salida de alarma, lógica, umbrales, combinaciones y teléfonos desde **archivos de texto en la SD**; generar defaults genéricos si no existen.
- Persistir en la SD cada modificación.

Fuera de alcance en este paso (pero contemplado en el diseño): el envío de **mensajes de audio**, que se agrega como un medio de despacho adicional sin tocar el motor ni los archivos.

## Qué se reutiliza y qué es nuevo

Buena parte de la base ya existe; el trabajo nuevo es la capa de configuración en SD, el motor SOP y exponer todo a AP/MQTT.

| Módulo actual | Qué aporta | Cambio necesario |
| --- | --- | --- |
| `input_cfg` | Alarma por entrada (sin/alta/baja), etiqueta, mensajes alto/bajo, aviso SMS | Mover config de NVS a SD; exponer a AP y MQTT |
| `phonebook` | Números con roles | Cargar desde SD; agregar suscripción a alarmas |
| `battery` | Umbral bajo con histéresis y eventos | Agregar umbral alto; hacerlos programables |
| `alerts` | Despacho de alarmas por SMS | Generalizar a {texto, destinos, medios} |
| `sd_log` | Acceso a la SD | Base del nuevo almacén de configuración |

**Nuevo:** `cfg_store` (carga/guarda los archivos SD + espejo NVS), `alarm_engine` (evalúa entradas, analógicas y reglas) y el evaluador/parser SOP.

## Arquitectura (de un vistazo)

> Diagrama en el documento online: **Programación (AP · SMS/Consola · MQTT) → `cfg_store` (RAM) ↔ SD `/cfg/*.txt` + NVS**, y **Fuentes (`io_expander`, `battery`) → `alarm_engine` → `despacho` → {SMS · MQTT · Audio\*}**, con `cfg_store` proveyendo la config al motor. (\* audio = paso siguiente.)

Las tres vías de programación (AP, SMS, MQTT) usan los mismos setters de `cfg_store`; el motor evalúa y el despacho elige el medio de envío.

## Modelo de datos

Todo vive en RAM (hay 8 MB de PSRAM, no es limitante) y se sincroniza con la SD. Cada fuente de alarma tiene un **identificador estable** (`ent1`…`ent20`, `vint`, `vext`, `R1`…`R8`) que se usa igual en los archivos, los comandos y el ruteo.

- **Entrada digital** (×20): etiqueta, mensaje de alarma, mensaje de normalización, modo (`SIN` / `ALTA` / `BAJA`), habilitación de aviso.
- **Entrada analógica** (×2: `vint`, `vext`): etiqueta, umbral bajo, umbral alto, histéresis, modo (`baja` / `alta` / `ambas`).
- **Regla combinada** (×8): id, expresión SOP, mensaje de alarma, mensaje de salida, habilitada.
- **Teléfono** (×N): número, rol, lista de alarmas suscritas, medios de envío (`SMS` / `audio` / `MQTT`).
- **Estado de runtime**: estado vigente de cada fuente para detectar los flancos de entrada y salida de alarma.

## Motor de condiciones (SOP)

Las combinaciones usan **suma de productos**: una OR de grupos AND, sin paréntesis, con AND de mayor precedencia. Cubre el ejemplo pedido y es robusta ante texto editado a mano.

```
regla   = grupo ( "|" grupo )*
grupo   = termino ( "&" termino )*
termino = entN ("="|"!=") (0|1)
        | (vint|vext) ("<"|">"|"<="|">=") valor
```

Ejemplo: `ent1=1 & ent3=0 | vext<11.5` equivale a `(ent1=1 AND ent3=0) OR (vext < 11.5)`.

- **Evaluación:** cada ciclo se evalúan las 8 reglas; la alarma se dispara en el flanco a verdadero y se normaliza en el flanco a falso.
- **Límites:** hasta 8 reglas, hasta 8 términos por regla (acotado, sin recursión).
- **Robustez:** parser tolerante; un término mal escrito se descarta, se registra en el log y no invalida el resto.
- **Costo:** unas pocas comparaciones por regla; despreciable frente al ciclo principal.

## Archivos SD (formato `key=value`)

Configuración en texto legible bajo `/cfg/`, una clave por línea, secciones con `[...]`, comentarios con `#`. Si un archivo falta, se genera con defaults genéricos.

**`/cfg/entradas.txt`** — una sección por entrada:

```
[ent1]
label=Entrada 1
alarma=alta          # sin | alta | baja
msg_alarma=Ent1 en alarma
msg_normal=Ent1 normal
sms=1
```

**`/cfg/analog.txt`**:

```
[vint]
label=Bateria interna
baja=3.40
alta=4.30
hist=0.05
modo=baja            # baja | alta | ambas
```

**`/cfg/reglas.txt`**:

```
[R1]
expr=ent1=1 & ent3=0 | vext<11.5
msg_alarma=Condicion R1 activa
msg_normal=Condicion R1 normal
on=1
```

**`/cfg/telefonos.txt`**:

```
[+5491100000001]
rol=admin
alarmas=ent1,ent5,vext,R1
medios=sms
```

Defaults autogenerados: `ent1..ent20` con `label=Entrada N`, `alarma=alta`, mensajes `EntN alta` / `EntN normal`; `vint`/`vext` con los umbrales actuales; `R1..R8` deshabilitadas; teléfonos de ejemplo.

## Persistencia (SD + respaldo NVS)

La SD es la fuente de verdad; cada cambio reescribe el archivo afectado. El NVS es respaldo de lo crítico.

- **Escritura atómica:** escribir a `archivo.tmp` y renombrar, para no corromper ante corte de energía.
- **Espejo NVS** de lo crítico (teléfonos, reglas, modos de alarma, umbrales) como respaldo si la SD falta o falla.
- **Orden de carga en el arranque:** 1) leer SD si está presente; 2) si falta un archivo, generar su default y guardarlo; 3) si no hay SD, cargar del espejo NVS; 4) si tampoco hay NVS, defaults en RAM.
- **Sin SD presente:** una modificación actualiza RAM + NVS y se avisa que no se pudo persistir en SD (se reintenta al reinsertarla).

## Programable por AP, SMS y MQTT

Una **única API de configuración** (los setters de `cfg_store`) que valida, actualiza RAM, espejo NVS y reescribe la SD. Las tres vías llaman a los mismos setters — no se triplica la lógica.

- **SMS / consola:** extender el intérprete de `commands` con comandos para entradas, analógicas, reglas y teléfonos.
- **AP:** formularios nuevos en `ap_config` que postean a los mismos setters.
- **MQTT:** comandos/atributos en `mqtt_tb` que invocan los mismos setters; además publica el estado de alarmas como telemetría.

Cualquier edición, por cualquier vía, dispara la persistencia (SD + NVS) de forma automática.

## Ruteo de alarmas por teléfono

El destino se define **por teléfono**: cada número lista qué alarmas recibe y por qué medios. Es lo más natural de editar en `telefonos.txt`.

- Cada teléfono: `alarmas=` lista de ids (`ent1`, `vext`, `R1`…) o `*` para todas; `medios=` lista (`sms`, `audio`, `mqtt`).
- Una alarma puede ir a varios teléfonos; un teléfono puede suscribir varias alarmas.
- El `rol` (admin, etc.) sigue controlando quién puede **programar** por SMS.
- Al dispararse una alarma, el motor recorre los teléfonos y arma `{texto, destinos, medios}` para el despacho.

## Despacho y compatibilidad con audio

El despacho recibe `{texto, destinos, medios}` y es **agnóstico del medio**. Esto es clave para que el audio del paso siguiente no toque el motor ni los archivos.

- **Hoy:** medio `sms` (y `mqtt` como publicación al panel).
- **Audio (paso siguiente):** el **texto es la única fuente**; el audio es TTS de ese mismo texto, enviado como llamada de voz del A7670 (soporta voz). Se agrega como un **backend de despacho** nuevo.
- Lo único que se suma es el flag `audio` por teléfono/alarma en `telefonos.txt`.
- El motor de alarmas, los archivos SD y el ruteo **no cambian** al agregar audio.

## Flujo en runtime

1. **Arranque:** `cfg_store` carga la SD (o default / espejo NVS) y arma las estructuras en RAM.
2. **Loop:** lee entradas digitales (`io_expander`) y analógicas (`battery`); evalúa alarmas por entrada, umbrales analógicos y las 8 reglas SOP; detecta flancos de entrada y salida.
3. **Al flanco de alarma:** arma `{texto (desde SD), teléfonos suscritos, medios}`, lo pasa al despacho y lo registra en el log.
4. **Al modificar config** (AP / SMS / MQTT): valida → RAM → espejo NVS → reescribe la SD (atómico).

## Plan de implementación por fases

1. **Base de config:** `cfg_store` + lectura/escritura de los archivos SD + espejo NVS + generación de defaults.
2. **Alarmas simples:** por entrada digital y por umbral analógico (alto/bajo con histéresis), leídas de la SD.
3. **Motor SOP:** parser + evaluación de las 8 reglas combinadas.
4. **Ruteo + despacho:** ruteo por teléfono y despacho generalizado `{texto, destinos, medios}`.
5. **Programabilidad:** AP y MQTT sobre los setters comunes (SMS/consola ya existe y se extiende).
6. **Gancho de audio:** backend de despacho de voz — paso siguiente, sin tocar el resto.

Cada fase es entregable y testeable por separado; las fases 1–2 ya reutilizan mucho de `input_cfg` y `battery`.

## Riesgos, límites y decisiones

- **SD ausente o corrupta:** mitigado con espejo NVS, escritura atómica (`tmp`+rename) y defaults en RAM.
- **Corte de energía durante la escritura:** cubierto por `tmp`+rename; igual conviene versionar/validar al leer.
- **Audio (paso siguiente):** falta confirmar la capacidad de **voz** del A7670G R2 y cómo se genera el audio (TTS local en el ESP32 vs. servicio externo). No bloquea este diseño.
- **Formato de valores:** separador decimal punto, tensiones en V, y validación de rangos al cargar.

**Decisiones tomadas:**

- Los mensajes van **embebidos** en `entradas.txt` y `reglas.txt` (sin `mensajes.txt` aparte).
- **MQTT publica todas las alarmas** por defecto.
