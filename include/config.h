#pragma once
/*
  Configuracion central del proyecto (LilyGO T-A7670)
  Todo lo que se suele querer cambiar esta en este archivo.
*/

// ---------- Operador ----------
#define SIM_PIN         ""                      // PIN de la SIM, si tiene
#define NETWORK_APN     "datos.personal.com"    // APN (Personal Argentina)

// ---------- SMS ----------
// Largo maximo (en bytes) del texto de un SMS que se copia al log; si es mas largo se corta y termina en "..."
#define SMS_LOG_TEXT_MAX 320
#define SMS_DESTINATION "+5491162752157"
// Un SMS lleva 160 caracteres en el alfabeto GSM (que tiene ñ, é, ü, ¿, ¡ pero NO á, í, ó, ú). Con una sola de
// esas letras el mensaje completo pasa a UCS2 y lleva solo 70: la misma respuesta cuesta mas del doble de SMS.
//   0 = se respetan todos los acentos (como hasta ahora)
//   1 = si con quitar los acentos de á, í, ó, ú el texto entra en el alfabeto GSM, se envia sin ellos (menos SMS)
#define SMS_PREFER_GSM7 0
#define ALERT_DESTINATION SMS_DESTINATION       // a quien se le avisan los errores

// ---------- Verificacion de internet (al arrancar y con el comando INTERNET) ----------
// Red IP (Ethernet o WiFi, la que este activa): se prueba una conexion TCP a cada destino hasta que uno responda (los dos primeros son IP: no usan DNS;
// el tercero es un nombre, asi que tambien comprueba la resolucion DNS).
// Datos moviles: se pide la hora por NTP a traves del modem (la misma consulta AT+CNTP de la sincronizacion de hora).
#define INTERNET_CHECK_SMS_OK      1            // 1 = avisar por SMS tambien cuando hay internet; 0 = solo si NO hay
#define INTERNET_TCP_TESTS         { {"1.1.1.1", 443}, {"8.8.8.8", 443}, {"google.com", 443} }
#define INTERNET_TCP_TIMEOUT_MS    2000UL       // por destino (en total, hasta 3 x este tiempo, bloqueante)
#define INTERNET_MOBILE_NTP        "pool.ntp.org"
#define INTERNET_MOBILE_TIMEOUT_MS 8000UL
#define INTERNET_INCONCLUSIVE_RETRY_MS 30000UL  // si el modem no respondio (no se pudo comprobar), reintenta a los 30 s (hasta 3 veces)
#define INTERNET_RECHECK_MS        3600000UL    // repetir la verificacion cada 1 h (0 = solo al arrancar); avisa si el resultado cambia

// ---------- Control por SMS ----------
// Los numeros autorizados se guardan en memoria permanente (NVS) y se administran con el comando
// NUM (por consola o por SMS). Solo estos numeros pueden mandar comandos; el resto se ignora.
#define PHONE_MAX                8                   // cantidad maxima de numeros autorizados
#define PHONE_MATCH_DIGITS       10                  // se comparan los ultimos N digitos (tolera +549 11..., +54 11... y 11...)
#define PHONE_DEFAULT_ADMIN      SMS_DESTINATION     // administrador de la agenda: si cambia este numero, al arrancar reemplaza al anterior (ver phonebookBegin)
// PIN para comandos de administracion por SMS: se escribe al inicio del mensaje ("1234 LOGDEL").
// ¡CAMBIARLO! Viaja en texto claro por la red celular. "" = sin PIN (solo importa que el numero sea administrador).
#define SMSCMD_PIN               "1234"
#define SMSCMD_PIN_MAX_FAILS     5                   // PIN incorrectos seguidos...
#define SMSCMD_PIN_WINDOW_MS     600000UL            // ...dentro de esta ventana (10 min)...
#define SMSCMD_PIN_LOCK_MS       900000UL            // ...bloquean la administracion por SMS durante 15 min
#define SMSCMD_REPLY_MAX_CHARS   480                 // largo maximo de una respuesta (el resto se corta): 3 SMS en GSM, 7 con acentos
#define SMSCMD_MAX_REPLIES_HOUR  30                  // tope de respuestas por hora (frena bucles y gastos)
#define SMSCMD_QUEUE             4                   // mensajes pendientes de procesar

// ---------- Zona horaria ----------
// Argentina = UTC-3. TZ_POSIX usa el signo invertido: "<-03>3" = UTC-3
#define TZ_POSIX        "<-03>3"
#define TZ_OFFSET_SEC   (-3 * 3600)             // solo para mostrar hora local en el comando GPS

// ---------- Limites de arranque del modem ----------
#define MODEM_START_ROUNDS   3          // rondas de 10 intentos de AT (con pulso de PWRKEY entre rondas)
#define SIM_TIMEOUT_MS       30000UL
#define REG_TIMEOUT_MS       180000UL
// Envio de SMS. Justo despues de registrarse, la red (que activa las conexiones de datos/IMS) todavia no deja
// enviar SMS: un envio en ese momento puede quedar colgado. Se espera este tiempo tras el registro antes del primero.
#define MODEM_SMS_SETTLE_MS  10000UL
#define SMS_SEND_TIMEOUT_MS  60000UL    // espera maxima de la confirmacion de la red (+CMGS) de cada parte
#define SMS_CMTI_READ_DELAY_MS 1000UL   // espera entre el aviso de SMS nuevo (+CMTI) y su lectura
#define SMS_STORED_POLL_MS   15000UL    // ademas, cada cuanto se revisa la memoria de SMS del modem por si se perdio un aviso
#define MODEM_WATCHDOG_MS    20000UL    // cada cuanto se comprueba que el modem contesta AT (si esta libre)
#define MODEM_DEAD_RESTART_MS 120000UL  // si no contesta durante este tiempo seguido, se reinicia el ESP32 (reset por hardware del modem)
#define MODEM_RECOVER_MS     60000UL    // si el envio se cuelga: espera maxima a que el modem vuelva a responder AT
#define RESTART_WAIT_SEC     15         // espera antes de reiniciar ante un error fatal

// ---------- Alertas por SMS ----------
#define ALERT_MIN_INTERVAL_MS  60000UL      // minimo entre dos SMS de alerta
#define ALERT_NOTICE_INTERVAL_MS 5000UL     // minimo entre dos SMS de aviso de entradas (los errores usan ALERT_MIN_INTERVAL_MS)
#define ALERT_DEDUP_MS         600000UL     // no repetir el mismo error durante 10 min
#define ALERT_MAX_SMS_CHARS    150          // largo maximo de un SMS de alerta (1 SMS = 160)
#define ALERT_QUEUE_MAX        8            // errores pendientes en cola
// Aviso "Equipo iniciado. Motivo: ...": si el equipo se reinicia muchas veces seguidas (ciclo de reinicios), solo se
// avisan los primeros ALERT_BOOT_MAX_NOTICES; los demas quedan en el log. El contador vuelve a cero al encender o
// cuando el equipo funciona ALERT_BOOT_STABLE_MS sin reiniciarse.
#define ALERT_BOOT_MAX_NOTICES 3
#define ALERT_BOOT_STABLE_MS   600000UL

// Resumen de alarmas activas al arrancar: si al encender ya hay alarmas activas (el firmware sincroniza el
// estado sin avisar, para no inundar en cada reinicio), manda UN SMS con la lista a cada telefono (solo las
// alarmas a las que ESE telefono esta suscripto, si tiene medio sms) y UNA sola llamada con un audio generico
// "hay alarmas activas" a los telefonos con medio audio. Respeta el silencio horario de la voz y, si el audio
// no esta en la SD, no llama (el SMS igual sale). 0 = no hace nada al arrancar (como antes).
#define ALARM_BOOT_SUMMARY     1
#define BOOT_ALARM_AUDIO       "alarmas_activas.wav"   // audio generico en /audio/ para la llamada del arranque

// ---------- Sincronizacion de fecha y hora (NTP por modem, GPS, NTP por Ethernet, red celular) ----------
// Orden en que se prueban los metodos (se pasa al siguiente si uno falla):
//   M = NTP por los DATOS MOVILES del modem (AT+CNTP): no depende del firewall de la red Ethernet
//   G = GPS   N = NTP por la red IP (Ethernet o WiFi)   C = hora de la red celular (NITZ, AT+CCLK)
// Precision: NTP ~ decenas de ms; GPS y red celular ~ 1 s.
#define TIMESYNC_ORDER          "MGNC"
#define TIMESYNC_PERIOD_MS      43200000UL   // 12 h: con el cristal del ESP32 (~10-40 ppm) el desvio es < 2 s
#define TIMESYNC_RETRY_MIN_MS   60000UL      // si fallan los tres metodos: reintento a 1 min...
#define TIMESYNC_RETRY_MAX_MS   900000UL     // ...duplicando el intervalo hasta un maximo de 15 min
#define TIMESYNC_ALERT_AFTER_MS 1800000UL    // avisar (SMS) si pasan 30 min de retraso sin lograr sincronizar
// Servidores NTP por Ethernet: se prueban hasta TIMESYNC_NTP_MAX_TRIES por ronda, y la proxima ronda
// arranca por otros (asi, aunque algunos esten bloqueados, se van recorriendo todos sin demorar de mas).
#define TIMESYNC_NTP_SERVERS    { "ar.pool.ntp.org", "time.google.com", "pool.ntp.org", "time.cloudflare.com" }
#define TIMESYNC_NTP_MAX_TRIES  2
// Servidores NTP para el modem (AT+CNTP): mismo esquema de rotacion. Cada intento fallido bloquea hasta
// TIMESYNC_MODEM_NTP_TIMEOUT_MS.
#define TIMESYNC_MODEM_NTP_SERVERS  { "pool.ntp.org", "time.google.com", "time.cloudflare.com", \
                                      "ar.pool.ntp.org", "time.windows.com", "time.nist.gov" }
#define TIMESYNC_MODEM_NTP_MAX_TRIES  2
#define TIMESYNC_MODEM_NTP_TIMEOUT_MS 8000UL
// El modem guarda la hora con la zona horaria que se le da en AT+CNTP (en cuartos de hora). Con 0 su reloj queda
// en UTC, que es lo que se espera (si usaras -12, el reloj del modem quedaria en hora de Argentina).
#define TIMESYNC_CNTP_TZ_QUARTERS     0
// Codigo "+CNTP: <codigo>" que indica exito. En la familia SIMCom A76xx es 0 (en SIM800 es 1: ajustar si hace falta).
#define TIMESYNC_CNTP_OK_CODE         0

// ---------- Log de eventos en la SD (un solo archivo con recorte) ----------
// Todos los eventos van a UN archivo CSV (/log/eventos.csv) al que solo se le agrega al final.
// Cuando llega al SDLOG_TRIM_AT_PERCENT % del tope SDLOG_MAX_BYTES se "recorta": se copia el archivo
// SIN su SDLOG_TRIM_PERCENT % mas viejo a un archivo temporal (de a poco, entre vueltas de loop(), sin frenar
// el equipo) y despues se reemplaza el original. Los eventos que llegan durante la copia se guardan aparte
// y se agregan al final. El archivo original no se toca hasta que la copia esta completa: si se corta la
// luz a mitad de camino no se pierde nada (al arrancar se recupera solo).
//
// Para PROBAR el recorte, bajar los limites, por ejemplo:
//   SDLOG_MAX_BYTES (200UL * 1024UL)   SDLOG_COPY_CHUNK 512
// y generar eventos con el comando EVENTO <texto> (o un bucle). Volver a los valores normales despues.
//
// SDLOG_MAX_BYTES: tope del archivo. Excel abre como maximo 1.048.576 filas (~100 MB de este log).
// Maximo admitido: 2 GB (el sistema de archivos FAT32 llega a 4 GB, pero la API estandar del ESP32
// usa desplazamientos de 32 bits con signo y por eso se limita a 2 GB).
#define SDLOG_DIR               "/log"
#define SDLOG_MAX_BYTES         (100UL * 1024UL * 1024UL)   // tope del archivo de eventos
#define SDLOG_TRIM_AT_PERCENT   90                     // al llegar a este % del tope empieza el recorte
#define SDLOG_TRIM_PERCENT      20                     // % del archivo (lo mas viejo) que se descarta en cada recorte
#define SDLOG_COPY_CHUNK        4096                   // bytes que se copian por vuelta de loop() durante un recorte
#define SDLOG_TRIM_RETRY_MS     300000UL               // si el recorte falla (sin espacio, error), reintento a los 5 min
#define SDLOG_MAX_USED_PERCENT  90                     // uso de la tarjeta a partir del cual una falla de escritura se toma como "tarjeta llena"
#define SDLOG_MIN_FREE_BYTES    (64UL * 1024UL)        // ademas, menos libre que esto tambien se toma como "tarjeta llena"
#define SDLOG_MOUNT             "/sd"                  // punto de montaje de la SD en el sistema de archivos del ESP32
#define SDLOG_REMOUNT_MS        30000UL                // reintento de montaje si la tarjeta falta (cada intento puede tardar ~1 s)
#define SDLOG_RAM_LINES         32                     // eventos que se guardan en memoria mientras la tarjeta no esta

// ---------- Expansores I2C MCP23017 ----------
#define IO_I2C_SDA            21            // verificar que 21 y 22 esten libres en tu placa
#define IO_I2C_SCL            22
#define IO_I2C_FREQ           400000UL
#define IO_RESET_PIN          19            // GPIO al /RESET de TODOS los MCP (-1 = no usado, RESET a 3.3V). IO19 libre

#define IO_CHIPS              4
#define IO_I2C_ADDRS          { 0x20, 0x21, 0x22, 0x23 }   // A2 A1 A0 de cada chip

/*
  Mapa de pines: una fila por chip, 16 caracteres por fila.
  Posicion 0-7 = GPA0..GPA7, posicion 8-15 = GPB0..GPB7.
    'I' = entrada (1 = nivel alto)
    'L' = entrada activa en bajo, con pull-up interno (contacto a GND: 1 = cerrado)
    'O' = salida
    '-' = libre / a definir (queda como entrada con pull-up, sin uso)
  Las entradas y salidas se numeran (desde 1) en el orden: chip 0..3, pin 0..15.
*/
#define IO_MAP { \
  /* 0x20 */ "LLLLLLLLLLLLLLLL", \
  /* 0x21 */ "LLLL------------", \
  /* 0x22 */ "OOOOOOOOOOOOOOOO", \
  /* 0x23 */ "OOOOOOOOOOOO---L"  \
}
//  Entradas (tipo L, pull-up interno + logica invertida):
//    ent1..ent16  = 0x20 GPA0..GPB7   (entradas de campo)
//    ent17..ent20 = 0x21 GPA0..GPA3   (entradas de campo)
//    ent21        = 0x23 GPB7         (pulsador "a fabrica", ver FACTORY_BTN_IO_INPUT; antes 0x21 GPA4)
//  Salidas:
//    sal1..sal16  = 0x22 GPA0..GPB7
//    sal17..sal28 = 0x23 GPA0..GPB3
//    (uso previsto: sal1..sal20 espejo de ent1..ent20; sal21..sal28 estatus, por ahora genericas)
#define IO_EXPECTED_INPUTS    21            // el modulo avisa si el mapa no coincide
#define IO_EXPECTED_OUTPUTS   28

// Salida (LED) que indica el estado del Telealarma: ENCENDIDA = habilitado, APAGADA = deshabilitado.
// Es una salida de estatus (sal21 = chip 0x23, GPA4). La maneja el firmware: no usarla como salida generica.
// 0 = sin LED de estado del Telealarma.
#define TELEALARMA_LED_OUT    21

#define IO_POLL_MS            5             // cada cuanto se leen las entradas
#define IO_DEBOUNCE_SAMPLES   4             // lecturas iguales seguidas para aceptar un cambio (4 x 5 ms = 20 ms)
#define IO_VERIFY_MS          1000          // cada cuanto se verifica que cada chip no se haya reseteado
#define IO_RETRY_MS           2000          // reintento de conexion con un chip caido
#define IO_FAIL_LIMIT         3             // errores I2C seguidos para dar un chip por caido
#define IO_I2C_TIMEOUT_MS     20
#define IO_BUS_RECOVER_MS     15000         // si hay chips caidos, cada tanto: despega el bus I2C (pulsos de SCL) y
                                            // resetea los MCP por hardware (IO_RESET_PIN), para salir de un bus trabado
// Aviso por SMS cuando un MCP23017 no responde:
//   1 = avisa por SMS (uso normal, con los chips conectados)
//   0 = solo lo anota en el log, sin SMS (para probar en el banco SIN los expansores: evita la tormenta de SMS
//       que mantiene ocupado al modem). Volver a 1 cuando los chips esten conectados.
#define IO_CHIP_FAIL_SMS      1

// ---------- Baterias (ADC) ----------
// Dos medidas de tension por ADC1 (seguro con WiFi): la bateria interna (18650) que ya trae la placa en GPIO35,
// y una bateria EXTERNA de 12V en GPIO34 (entrada solo-lectura) a traves de un divisor resistor externo.
#define BAT_ENABLED           1
#define BAT_READ_MS           5000          // cada cuanto se mide
#define BAT_SAMPLES           16            // lecturas ADC que se promedian por medida
#define BAT_EMA_NUM           1             // filtro suave: salida = (ANT*(DEN-NUM) + nueva*NUM)/DEN
#define BAT_EMA_DEN           4

// Bateria INTERNA (18650) — divisor en placa a GPIO35 (relacion 2:1 => Vbat = 2 * Vadc)
#define BAT_INT_ENABLED       1
#define BAT_INT_ADC_PIN       35
#define BAT_INT_RATIO         2.00f         // factor del divisor de la placa (ajustar si hace falta)
#define BAT_INT_LOW_V         3.40f         // por debajo de esto: BATERIA BAJA
#define BAT_INT_OK_V          3.60f         // histeresis: se considera normal al superar esto

// Bateria EXTERNA 12V — en GPIO34 con divisor EXTERNO. Ejemplo: R_arriba=100k, R_abajo=22k =>
// Vadc = Vbat * 22/(100+22). Factor = (100+22)/22 = 5.545. AJUSTAR a tu divisor real.
#define BAT_EXT_ENABLED       1
#define BAT_EXT_ADC_PIN       34
#define BAT_EXT_RATIO         5.545f
#define BAT_EXT_LOW_V         11.0f         // 12V plomo-acido descargada
#define BAT_EXT_OK_V          11.8f         // histeresis
#define BAT_EXT_PRESENT_V     5.0f          // por debajo de esto se asume "no conectada" (no alarma)

// ---------- Boton "a fabrica" ----------
// El pulsador es una ENTRADA del expansor MCP (numero logico, no un GPIO del ESP32).
// Es la entrada 21 = GPB7 del chip 0x23, tipo 'L': el firmware activa el pull-up interno
// e invierte la lectura, asi que ioReadInput(21) devuelve true cuando el boton esta pulsado
// (contacto a GND o foto-transistor conduciendo). Si 0x23 esta offline, devuelve false (fail-safe).
#define FACTORY_BTN_ENABLED    1
#define FACTORY_BTN_IO_INPUT   21            // numero logico de entrada en el MCP (ent21 = 0x23 GPB7; antes 0x21 GPA4)
#define FACTORY_BTN_HOLD_MS    5000          // hay que mantenerlo presionado este tiempo
#define FACTORY_BLINK_TIMES    6             // parpadeos de los LED para avisar que se leyo el comando
#define FACTORY_BLINK_MS       150

// ---------- Configuracion de alarmas en SD (cfg_store) ----------
// Toda la config del motor de alarmas vive en archivos de texto key=value en la SD, bajo CFG_DIR.
// Si un archivo no existe se genera con valores por defecto. Se mantiene un espejo en NVS (respaldo
// si la SD falta o falla). Ver docs/DISENO_Alarmas.md.
#define CFG_DIR               "/cfg"
#define CFG_FILE_ENTRADAS     CFG_DIR "/entradas.txt"
#define CFG_FILE_ANALOG       CFG_DIR "/analog.txt"
#define CFG_FILE_REGLAS       CFG_DIR "/reglas.txt"
#define CFG_FILE_TELEFONOS    CFG_DIR "/telefonos.txt"

#define CFG_DIGIN_COUNT       20              // entradas digitales con config de alarma (ent1..ent20)
#define CFG_ANA_COUNT         2               // analogicas: 0 = vint (interna), 1 = vext (externa)
#define CFG_RULE_COUNT        8               // reglas combinadas R1..R8
#define CFG_RULE_TERMS        8               // terminos maximos por regla
#define CFG_TEL_MAX           16              // telefonos en la agenda de alarmas

#define CFG_LABEL_MAX         24              // largo maximo de etiquetas
#define CFG_MSG_MAX           48              // largo maximo de mensajes de alarma/normal
#define CFG_EXPR_MAX          96              // largo maximo de una expresion SOP
#define CFG_FILE_MAX          6144            // tope de lectura/espejo por archivo (bytes)

// Modos de alarma de una entrada digital
#define CFG_DIG_SIN           0
#define CFG_DIG_ALTA          1
#define CFG_DIG_BAJA          2
// Modos de alarma de una analogica
#define CFG_ANA_BAJA          0
#define CFG_ANA_ALTA          1
#define CFG_ANA_AMBAS         2

// ---------- Firmware ----------
#define FW_VERSION            "2026.11.13"  // se informa a ThingsBoard (atributo "fw")

// ---------- WiFi (cliente) ----------
// La red se cambia con el comando "Wifi <red> <clave>" (queda guardada). Estos valores son solo los iniciales.
#define WIFI_ENABLED          1             // 0 = sin WiFi (ahorra flash)
#define WIFI_SSID             ""
#define WIFI_PASS             ""
#define WIFI_ALERT_MS         120000UL      // sin WiFi este tiempo, y sin Ethernet: aviso por SMS

// ---------- Modo AP (pagina de configuracion) ----------
// "Ap On" (consola o SMS de administrador con PIN) crea la red "Telemetria-XXXX" con una clave nueva cada vez.
#define AP_TIMEOUT_MS         900000UL      // sin usar la pagina 15 min, el modo AP se apaga solo

// ---------- ThingsBoard (MQTT) ----------
// El token del dispositivo se carga con el comando "Mqtt Token <token>" (queda guardado). Sale por Ethernet o WiFi.
#define TB_HOST               "mqtt.thingsboard.cloud"   // ThingsBoard Cloud; con servidor propio: su nombre o IP
#define TB_PORT               8883          // 8883 = MQTT con TLS (1883 sin cifrar)
#define TB_TLS                1             // 1 = conexion cifrada (recomendado)
#define TB_TOKEN              ""
// Estado completo (entradas, salidas, senal...): ~50 datos por envio. Los cambios de entradas/salidas salen en el acto
// igual. Cada 10 min son ~220.000 datos/mes; el plan gratis de ThingsBoard Cloud admite 1.000.000 por mes en total
// (cada 1 min serian ~2.200.000: se pasaria del limite).
#define TB_PERIOD_MS          600000UL
#define TB_GPS_PERIOD_MS      300000UL      // posicion GPS (si hay fix)
#define TB_ALERT_MS           600000UL      // con red pero sin llegar a ThingsBoard este tiempo: aviso por SMS
#define TB_RPC_MAX_LEN        256           // largo maximo de un pedido RPC del panel

// Salida de datos: se usa Ethernet si tiene IP; si no, WiFi; si no, los DATOS MOVILES del modem (celular).
// Importante para el caso del firewall de la empresa: si hay IP (Ethernet/WiFi) pero NO se logra conectar a
// ThingsBoard por ese camino durante TB_LAN_FALLBACK_MS, se pasa a datos moviles. Cada TB_LAN_REPROBE_MS se
// vuelve a probar la red local (por si el firewall se habilito o se cambio de lugar).
#define TB_LAN_FALLBACK_MS    90000UL       // 90 s sin conectar por Ethernet/WiFi -> probar por datos moviles
#define TB_LAN_REPROBE_MS     1800000UL     // cada 30 min se reintenta la red local aunque este saliendo por celular

// ThingsBoard por los DATOS MOVILES del modem (cliente MQTT propio del A7670, comandos AT+CMQTT).
// Comparte el puerto del modem con los SMS; se usa solo cuando no hay Ethernet ni WiFi.
#define MQTT_CELL_ENABLED     1             // 0 = nunca usar datos moviles para ThingsBoard
#define MQTT_CELL_TLS         1             // 1 = conexion cifrada (puerto 8883, recomendado). 0 = sin cifrar (1883, solo para diagnostico)
#define MQTT_CELL_PORT        0             // 0 = usar el mismo puerto que TB (8883 con TLS). Un valor >0 fuerza ese puerto (p. ej. 1883 para diagnostico)
// Verificacion del certificado del servidor por celular:
//   0 = canal cifrado pero SIN verificar el certificado (mas simple y robusto; es lo habitual por celular)
//   1 = verifica el certificado (requiere cargar el certificado raiz en el modem; todavia no implementado)
#define MQTT_CELL_TLS_VERIFY  0
#define MQTT_CELL_KEEPALIVE   120           // segundos (MQTT keepalive de la sesion por celular)
#define MQTT_CELL_PUB_TIMEOUT 20            // segundos de espera de la confirmacion de publicacion

// ---------- Ethernet W5500 (modulo USR-ES1 / Starware, por SPI) ----------
// Comparte el bus SPI con la SD (BOARD_SCK_PIN / MISO / MOSI), cada uno con su propio CS.
#define W5500_CS_PIN          32            // verificar que este libre en tu placa
#define W5500_RST_PIN         18            // -1 si no esta conectado
// Aviso por SMS cuando el W5500 no responde / se cae el cable / falla el DHCP:
//   1 = avisa por SMS (uso normal, con la placa Ethernet conectada)
//   0 = solo lo anota en el log, sin SMS (para probar en el banco SIN la placa Ethernet: evita el SMS de
//       "W5500 no detectado"). Los avisos de RECONEXION siguen saliendo. Volver a 1 con la placa conectada.
#define ETH_FAIL_SMS          0
// Bus SPI propio para el W5500 (opcional). Sin estas lineas comparte el bus de la SD (pines 14/2/15).
// Con ellas usa el segundo SPI del ESP32 (HSPI) y la SD queda sola en el suyo. Requiere recablear SCK/MISO/MOSI
// del modulo a estos pines. En la T-A7670 (ESP32-WROVER) quedan libres 19 y 23 salvo en la version con GPS
// externo (A7670G-GPS), que los usa; 34 y 39 son solo de entrada, sirven para MISO.
// #define W5500_SPI_SCK      19
// #define W5500_SPI_MOSI     23
// #define W5500_SPI_MISO     34
// El pin INT del modulo no se usa (se hace polling): se puede dejar sin conectar

#define W5500_USE_DHCP        1             // 1 = DHCP, 0 = IP fija (usar los valores de abajo)
#define W5500_STATIC_IP       192,168,1,50
#define W5500_GATEWAY         192,168,1,1
#define W5500_SUBNET          255,255,255,0
#define W5500_DNS             8,8,8,8

#define W5500_LINK_WAIT_MS    3000UL        // espera de la autonegociacion al iniciar
#define W5500_LINK_ALERT_MS   10000UL       // el cable debe estar desconectado este tiempo seguido para avisar por SMS
#define W5500_POLL_MS         500UL         // cada cuanto se revisan enlace e IP
#define W5500_HW_RETRY_MS     300000UL      // reintento si el chip no fue detectado (5 min: evita ruido en banco sin Ethernet)
#define W5500_NTP_TIMEOUT_MS  1500UL        // espera de la respuesta NTP (bloqueante)
#define ETH_SPI_MHZ           14            // reloj SPI del W5500
#define ETH_POLL_MS           10            // el pin INT no se usa: el driver consulta el chip cada 10 ms
#define ETH_DHCP_ALERT_MS     30000UL       // con cable y sin IP este tiempo: aviso de DHCP

// ---------- TinyGSM / placa ----------
#define TINY_GSM_RX_BUFFER 1024
#define LILYGO_T_A7670

#if defined(LILYGO_T_A7670)
  #define MODEM_BAUDRATE                      (115200)
  #define MODEM_DTR_PIN                       (25)
  #define MODEM_TX_PIN                        (26)
  #define MODEM_RX_PIN                        (27)
  #define BOARD_PWRKEY_PIN                    (4)
  #define BOARD_ADC_PIN                       (35)
  #define BOARD_POWERON_PIN                   (12)
  #define MODEM_RING_PIN                      (33)
  #define MODEM_RESET_PIN                     (5)
  #define BOARD_MISO_PIN                      (2)
  #define BOARD_MOSI_PIN                      (15)
  #define BOARD_SCK_PIN                       (14)
  #define BOARD_SD_CS_PIN                     (13)
  #define BOARD_BAT_ADC_PIN                   (35)
  #define MODEM_RESET_LEVEL                   HIGH
  #define SerialAT                            Serial1
  #define MODEM_GPS_ENABLE_GPIO               (-1)
  #define MODEM_GPS_ENABLE_LEVEL              (-1)
  #ifndef TINY_GSM_MODEM_A7670
    #define TINY_GSM_MODEM_A7670
  #endif
#endif
