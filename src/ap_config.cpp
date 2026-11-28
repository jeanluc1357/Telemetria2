#include "ap_config.h"
#include "config.h"
#include "commands.h"
#include "wifi_sta.h"
#include "mqtt_tb.h"
#include "modem.h"
#include "io_expander.h"
#include "input_cfg.h"
#include "cfg_store.h"
#include "alarm_engine.h"
#include "phonebook.h"
#include "device_info.h"
#include "battery.h"
#include <esp_random.h>

#ifndef AP_TIMEOUT_MS
#define AP_TIMEOUT_MS 900000UL          // sin usar la pagina este tiempo (15 min), el modo AP se apaga solo
#endif

#if WIFI_ENABLED
#include <WiFi.h>
#include <WebServer.h>
#include <DNSServer.h>

static ApEventFn _evFn = nullptr;
void apSetEventHandler(ApEventFn fn) { _evFn = fn; }
static void emit(const String &event, const String &detail, bool isError) {
  if (_evFn) _evFn(event, detail, isError);
}

static WebServer server(80);
static DNSServer dns;
static bool      active = false;
static bool      routesSet = false;
static String    apSsid, apPass;
static uint32_t  lastUse = 0;
static bool      stopPending = false;
static uint32_t  stopAt = 0;
static String    stopWhy;

// =====================================================================
//  Pagina (HTML + JS en un solo bloque, en flash)
// =====================================================================
static const char PAGE[] = R"HTML(<!doctype html><html lang="es"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width,initial-scale=1"><title>Configuración</title>
<style>
body{font-family:system-ui,sans-serif;margin:0;background:#f3f4f6;color:#111}
header{background:#1f2937;color:#fff;padding:12px 16px;font-size:18px}
main{max-width:900px;margin:auto;padding:8px 12px 40px}
section{background:#fff;border-radius:8px;padding:12px;margin:12px 0;box-shadow:0 1px 2px #0002}
h2{font-size:16px;margin:0 0 8px}label{display:block;font-size:13px;margin-top:6px;color:#444}
input,select,button{font-size:15px;padding:6px;border:1px solid #bbb;border-radius:5px;box-sizing:border-box}
input[type=text],input[type=password],input[type=number],select{width:100%}
select.msel{width:auto;min-width:92px}
#aent td input[type=text],#areg td input[type=text]{min-width:120px}
#aent td,#aana td,#areg td,#atel td{white-space:nowrap}
#aana input[type=number]{width:84px}
button{background:#2563eb;color:#fff;border:0;margin:6px 4px 0 0;cursor:pointer}
button.sec{background:#6b7280}button.dng{background:#dc2626}button:disabled{background:#ccc}
table{width:100%;border-collapse:collapse;font-size:14px}td,th{padding:4px;border-bottom:1px solid #eee;text-align:left;vertical-align:middle}
td input[type=text]{min-width:90px}.on{color:#16a34a;font-weight:bold}.off{color:#6b7280}
pre{background:#111;color:#e5e7eb;padding:8px;border-radius:6px;white-space:pre-wrap;font-size:13px;min-height:2em}
.row{display:flex;gap:8px;flex-wrap:wrap}.row>*{flex:1;min-width:140px}.small{font-size:12px;color:#666}
.scroll{overflow-x:auto}
#toast{position:fixed;left:50%;top:16px;transform:translateX(-50%);max-width:90%;padding:12px 18px;border-radius:8px;color:#fff;font-size:15px;font-weight:bold;text-align:center;box-shadow:0 2px 10px #0004;opacity:0;pointer-events:none;transition:opacity .25s;z-index:9999}
#toast.show{opacity:1}#toast.ok{background:#16a34a}#toast.err{background:#dc2626}#toast.info{background:#2563eb}
#offline{display:none;position:fixed;top:0;left:0;right:0;background:#b91c1c;color:#fff;padding:10px 14px;font-size:14px;font-weight:bold;text-align:center;z-index:100;box-shadow:0 2px 8px #0005}
</style></head><body>
<div id="offline">⚠ Sin conexión con el equipo — puede haberse reiniciado, salido del modo AP, o te alejaste de su red WiFi. Reconectate a la red del equipo y recargá.</div>
<header>Configuración del equipo</header><main>
<section><h2>Estado</h2><div id="alrm"></div><div id="bat" class="small"></div><div id="sig" class="small"></div><div id="chan" class="small"></div><pre id="log">Cargando...</pre>
<button onclick="run(['Estado'])">Ver estado</button><button class="sec" onclick="load()">Recargar datos</button>
<button class="sec" onclick="document.getElementById('help').style.display=document.getElementById('help').style.display=='none'?'block':'none'">Ayuda</button>
<div id="help" style="display:none" class="small"><hr>
<b>Cómo usar esta página</b><br>
Estás conectado al equipo por su propia red WiFi. Todo lo que cambies acá se guarda en el equipo.
<ul>
<li><b>WiFi:</b> la red a la que el equipo se conecta para salir a internet (Buscar redes, elegir, poner la clave, Guardar).</li>
<li><b>ThingsBoard:</b> pegá el token del dispositivo para que mande los datos al panel.</li>
<li><b>Datos del equipo:</b> modelo, número de serie y ubicación.</li>
<li><b>Números:</b> teléfonos que pueden mandar comandos por SMS (Administrador puede configurar).</li>
<li><b>Entradas:</b> etiqueta, mensajes, aviso por SMS y LED. Guardar guarda esa fila. (La <i>alarma</i> por entrada está en "Alarmas · Entradas".)</li>
<li><b>Salidas:</b> estado (solo lectura); las que son LED de una entrada toman su etiqueta; a las demás les podés poner etiqueta.</li>
<li><b>Alarmas · Entradas:</b> por cada entrada, cuándo es alarma (Alta/Baja/No) y los mensajes de alarma y de normalización.</li>
<li><b>Alarmas · Analógicas:</b> umbrales bajo/alto e histéresis de cada batería, y el modo.</li>
<li><b>Alarmas · Reglas:</b> hasta 8 condiciones combinadas (ej. <i>ent1=1 &amp; vext&lt;11.5</i>). Marcá "Activa".</li>
<li><b>Alarmas · Teléfonos:</b> quién recibe cada alarma y por qué medio (distinto de "Números autorizados").</li>
<li><b>Comando:</b> cualquier comando (los mismos del SMS), por ejemplo <i>Hora Sync</i>.</li>
</ul>
El modo AP se apaga solo tras unos minutos sin uso.</div></section>

<section><h2>WiFi (red a la que se conecta el equipo)</h2><div id="wst" class="small"></div>
<div class="row"><div><label>Redes encontradas</label><select id="wlist" onchange="if(this.value)$('#wssid').value=this.value"><option value="">(buscar)</option></select></div>
<div><label>&nbsp;</label><button class="sec" onclick="scan()">Buscar redes</button></div></div>
<label>Nombre de la red</label><input type="text" id="wssid" maxlength="32">
<label>Clave</label><input type="password" id="wpass" maxlength="63">
<button onclick="saveWifi()">Guardar y conectar</button><button class="dng" onclick="if(confirm('¿Borrar la red WiFi?'))run(['Wifi Borrar'],'Red WiFi borrada ✔')">Borrar red</button></section>

<section><h2>ThingsBoard</h2><div id="tst" class="small"></div>
<div class="row"><div><label>Servidor</label><input type="text" id="thost" maxlength="64"></div>
<div style="max-width:120px"><label>Puerto</label><input type="number" id="tport" min="1" max="65535"></div></div>
<label>Token del dispositivo</label><input type="password" id="ttok" maxlength="64">
<label>Intervalo de reporte (min, 0 = desactivado)</label><input type="number" id="tper" min="0" max="9999">
<button onclick="saveTb()">Guardar</button></section>

<section><h2>Datos del equipo</h2>
<label style="font-weight:normal"><input type="checkbox" id="dhab" onchange="toggleHab()"> <b>Telealarma habilitado</b></label>
<p class="small" style="margin-top:2px">Si se desactiva, el equipo sigue monitoreando y registrando, pero <b>no envía SMS ni llamadas de alarma</b>.</p>
<label style="font-weight:normal"><input type="checkbox" id="dsav" onchange="toggleAvisos()"> <b>Avisos del sistema habilitados</b></label>
<p class="small" style="margin-top:2px">Si se desactiva, no salen por SMS los avisos de <b>equipo iniciado, internet, cambio de canal, fallos de expansor</b>, etc. No afecta a las alarmas.</p>
<label style="font-weight:normal"><input type="checkbox" id="deth" onchange="toggleEth()"> <b>Ethernet habilitada</b></label>
<p class="small" style="margin-top:2px">Red cableada (W5500). Si se desactiva, el equipo usa WiFi o datos móviles. Se aplica al instante.</p>
<label style="font-weight:normal"><input type="checkbox" id="dcel" onchange="toggleDatos()"> <b>Datos móviles para ThingsBoard</b></label>
<p class="small" style="margin-top:2px">Si se desactiva, ThingsBoard sale solo por Ethernet/WiFi. El módem sigue para SMS, voz y GPS. Se aplica al instante.</p>
<label>Modelo</label><input type="text" id="dmod" maxlength="24">
<label>Número de serie</label><input type="text" id="dser" maxlength="24">
<label>Ubicación</label><input type="text" id="dubi" maxlength="40">
<label>Número de la SIM</label><input type="text" id="dsim" maxlength="20" placeholder="(se autocompleta desde la red)">
<button onclick="saveDev()">Guardar</button></section>

<section><h2>Números autorizados (SMS)</h2><table id="ph"></table>
<div class="row"><div><label>Número</label><input type="text" id="pnum" placeholder="+5491100000000"></div>
<div style="max-width:150px"><label>&nbsp;</label><label style="margin:0"><input type="checkbox" id="padm"> Administrador</label></div></div>
<button onclick="addPhone()">Agregar</button></section>

<section><h2>Entradas · Etiquetas</h2><p class="small">Nombre y estado actual de cada entrada. Las alarmas, mensajes, SMS, audio y LED se configuran abajo, en "Alarmas · Entradas digitales".</p>
<div class="scroll"><table id="ins"></table></div></section>

<section><h2>Salidas</h2><div class="scroll"><table id="outs"></table></div></section>

<section><h2>Alarmas · Entradas digitales</h2><p class="small">Modo de alarma por entrada y el mensaje que se envía al entrar/salir de alarma. Se guarda en la SD. <b>Audio entra/sale</b>: nombre del archivo de voz en la carpeta <i>/audio</i> de la SD (ej. <i>sirena.wav</i>); vacío = sin llamada. El teléfono destinatario debe tener el medio <b>audio</b>. <b>LED</b>: salida asociada a la entrada (0 = sin LED). <b>Rep.srv</b>: si se destilda, el estado y las alarmas de esa entrada <b>no se publican al servidor</b> (ThingsBoard); igual se registran en la SD y avisan por SMS/voz.</p>
<div class="scroll"><table id="aent"></table></div></section>

<section><h2>Alarmas · Analógicas (baterías)</h2><p class="small">Umbrales y modo de cada tensión (vint = interna 18650, vext = externa 12V). La batería baja también la vigila el sistema; acá definís además la sobretensión (alta) y los umbrales.</p>
<div class="scroll"><table id="aana"></table></div></section>

<section><h2>Alarmas · Reglas combinadas (SOP)</h2><p class="small">Expresión tipo <i>ent1=1 &amp; ent3=0 | vext&lt;11.5</i> &nbsp;(&amp; = Y, | = O). Marcá "Activa" para que funcione. ids: ent1..ent20, vint, vext. Usá <i>pres(vext)</i> para exigir que la externa esté conectada (ej. <i>pres(vext) &amp; vext&lt;11.5</i>).</p>
<div class="scroll"><table id="areg"></table></div></section>

<section><h2>Alarmas · Teléfonos (destinatarios)</h2><p class="small">Quién <b>recibe</b> las alarmas (distinto de "Números autorizados", que es quién puede <b>mandar</b> comandos). alarmas: ids separados por coma o <b>*</b> · medios: sms,audio (<b>audio</b> = llamada de voz con el archivo configurado en cada alarma)</p>
<table id="atel"></table>
<div class="row"><div><label>Número</label><input type="text" id="tnum" placeholder="+5491100000000"></div>
<div><label>Alarmas</label><input type="text" id="tala" placeholder="* (o ent1,R1,vext)" value="*"></div>
<div><label>Medios</label><div style="padding-top:6px"><label style="margin-right:12px;font-weight:normal"><input type="checkbox" id="tmsms" checked> SMS</label><label style="font-weight:normal"><input type="checkbox" id="tmaud"> Audio (voz)</label></div></div></div>
<button onclick="addTel()">Agregar / actualizar</button></section>

<section><h2>Alarmas · Voz (global)</h2><p class="small">Opciones de las llamadas de voz. <b>Confirmación</b>: pide marcar una tecla para confirmar (si no, repite el audio). <b>Silencio</b>: no llama en ese rango horario (los SMS igual salen; -1 = sin silencio). <b>Anti-rebote</b>: si la alarma vuelve a cambiar dentro de esos segundos, espera a que se estabilice y avisa una sola vez el estado final; aplica <b>tanto al SMS como a la voz</b> (0 = avisa cada cambio al instante). <b>Respaldo SMS</b>: a los teléfonos de solo-audio que no atienden/confirman.</p>
<div class="row">
<div style="max-width:190px"><label style="margin-top:0"><input type="checkbox" id="vack"> Pedir confirmación (tecla)</label></div>
<div style="max-width:80px"><label>Tecla</label><input type="text" id="vtec" maxlength="1"></div>
<div style="max-width:130px"><label>Reintentos (0-3)</label><input type="number" id="vrei" min="0" max="3"></div></div>
<div class="row">
<div style="max-width:150px"><label>Silencio desde (h)</label><input type="number" id="vsd" min="-1" max="23"></div>
<div style="max-width:150px"><label>Silencio hasta (h)</label><input type="number" id="vsh" min="-1" max="23"></div>
<div style="max-width:150px"><label>Anti-rebote (seg)</label><input type="number" id="vanti" min="0" max="65535"></div>
<div style="max-width:170px"><label style="margin-top:22px"><input type="checkbox" id="vfb"> Respaldo por SMS</label></div></div>
<button onclick="saveVoz()">Guardar</button></section>

<section><h2>Comando</h2><input type="text" id="cline" placeholder="Ej.: Hora Sync" onkeydown="if(event.key=='Enter')run([this.value])">
<button onclick="run([$('#cline').value])">Ejecutar</button></section>

<section><h2>Sistema</h2>
<button class="sec" onclick="if(confirm('¿Reiniciar el equipo?'))run(['Reiniciar'])">Reiniciar</button>
<button class="dng" onclick="if(confirm('Se borra TODA la configuración (WiFi, ThingsBoard, números, entradas y salidas) y se reinicia. El log de la SD se conserva. ¿Seguro?'))run(['Fabrica','Fabrica Confirmar'])">Valores de fábrica</button>
<button class="sec" onclick="run(['Ap Off'])">Salir del modo AP</button></section>
</main><script>
const $=s=>document.querySelector(s);
let C=null;
function esc(t){return String(t).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]))}
function hide(c){return c.replace(/^(wifi\s+(".*?"|\S+)\s+).*$/i,'$1****').replace(/^(mqtt\s+token\s+).*/i,'$1****')}
async function cmd(c){const r=await fetch('/api/cmd',{method:'POST',headers:{'Content-Type':'application/x-www-form-urlencoded'},body:'c='+encodeURIComponent(c)});return await r.text()}
let _toastT=null;
function toast(msg,kind){let t=$('#toast');if(!t){t=document.createElement('div');t.id='toast';document.body.appendChild(t)}
 t.textContent=msg;t.className='show '+(kind||'ok');clearTimeout(_toastT);_toastT=setTimeout(()=>{t.className=t.className.replace('show','').trim()},kind=='err'?6000:2800)}
async function run(list,okMsg){let out='';let did=0,failed=false,errored=false,errMsg='';
 for(const c of list){if(!c)continue;did++;out+='> '+hide(c)+'\n';$('#log').textContent=out+'...';
  try{const rsp=(await cmd(c)).trim();out+=rsp+'\n\n';if(/error|inv[aá]lid|no se pudo|ya es el led/i.test(rsp)){errored=true;if(!errMsg)errMsg=rsp.split('\n')[0].replace(/^error:\s*/i,'')}}catch(e){failed=true;setOnline(false);out+='(sin respuesta: el equipo se reinicia o salió del modo AP)\n'}}
 $('#log').textContent=out||'(nada para hacer)';
 if(okMsg){if(failed)toast('Enviado (el equipo se reinicia o salió del modo AP)','info');
  else if(errored)toast('⚠ '+(errMsg||'Hubo un problema al guardar'),'err');
  else if(did)toast(okMsg,'ok');else toast('No había cambios para guardar','info')}
 setTimeout(load,1500)}
function setOnline(ok){const b=$('#offline');if(b)b.style.display=ok?'none':'block'}
async function ping(){try{const r=await fetch('/api/ping',{cache:'no-store'});setOnline(r.ok)}catch(e){setOnline(false)}}
async function load(){try{C=await(await fetch('/api/cfg')).json();setOnline(true);render()}catch(e){setOnline(false)}}
function render(){
 $('#wst').textContent=C.wifi.ssid?('Red guardada: "'+C.wifi.ssid+'" - '+(C.wifi.ok?'conectado, IP '+C.wifi.ip:'sin conexión')):'Sin red guardada';
 if(!$('#wssid').value)$('#wssid').value=C.wifi.ssid;
 $('#tst').textContent=(C.tb.ok?'Conectado':'Sin conexión')+' | token '+(C.tb.token?'cargado':'NO cargado')+' | datos por: '+C.canal;
 $('#thost').value=C.tb.host;$('#tport').value=C.tb.port;$('#ttok').placeholder=C.tb.token?'(cargado: dejar vacío para no cambiarlo)':'';
 if(document.activeElement.id!='tper')$('#tper').value=C.tb.pm;
 if(document.activeElement.id!='dhab')$('#dhab').checked=!!C.dev.hab;
 if(document.activeElement.id!='dsav')$('#dsav').checked=!!C.dev.sav;
 if(document.activeElement.id!='deth')$('#deth').checked=!!C.dev.eth;
 if(document.activeElement.id!='dcel')$('#dcel').checked=!!C.dev.cel;
 if(document.activeElement.id!='dmod')$('#dmod').value=C.dev.modelo;
 if(document.activeElement.id!='dser')$('#dser').value=C.dev.serie;
 if(document.activeElement.id!='dubi')$('#dubi').value=C.dev.ubic;
 if(document.activeElement.id!='dsim')$('#dsim').value=C.dev.sim;
 $('#chan').textContent='Datos a ThingsBoard por: '+C.canal;
 if(C.csq>=0&&C.csq<=31)$('#sig').textContent='Señal móvil: '+C.csq+'/31 ('+C.sdbm+' dBm)';else $('#sig').textContent='Señal móvil: sin señal';
 if(C.bat){var b='Batería interna: '+C.bat.int+' V'+(C.bat.intLow?' ⚠ BAJA':'');b+=C.bat.extOk?(' · externa: '+C.bat.ext+' V'+(C.bat.extLow?' ⚠ BAJA':'')):' · externa: no conectada';$('#bat').innerHTML=(C.bat.intLow||C.bat.extLow)?('<span style="color:#991b1b;font-weight:bold">'+b+'</span>'):b;}
 $('#alrm').innerHTML=C.alarma?('<div style="background:#fee2e2;color:#991b1b;padding:8px;border-radius:6px;font-weight:bold">⚠ ALARMA: '+esc(C.alarmas)+'</div>'):('<div style="color:#16a34a">✔ Sin alarmas</div>');
 let h='<tr><th>#</th><th>Número</th><th>Rol</th><th></th></tr>';
 C.phones.forEach((p,i)=>{h+='<tr><td>'+(i+1)+'</td><td>'+esc(p.n)+'</td><td>'+(p.admin?'Administrador':'Usuario')+'</td><td><button class="dng" onclick="if(confirm(\'¿Borrar '+esc(p.n)+'?\'))run([\'Num Borrar '+(i+1)+'\'],\'Número borrado ✔\')">Borrar</button></td></tr>'});
 $('#ph').innerHTML=h;
 h='<tr><th>#</th><th>Estado</th><th>Etiqueta</th><th></th></tr>';
 C.ins.forEach((e,i)=>{const n=i+1;h+='<tr><td>'+n+'</td><td class="'+(e.v?'on':'off')+'">'+(e.v?'Alta':'Baja')+'</td>'+
  '<td><input type="text" id="il'+n+'" maxlength="20" placeholder="Ent'+n+'" value="'+esc(e.l=='Ent'+n?'':e.l)+'"></td>'+
  '<td><button onclick="saveIn('+n+')">Guardar</button></td></tr>'});
 $('#ins').innerHTML=h;
 h='<tr><th>#</th><th>Etiqueta</th><th>Estado</th><th></th></tr>';
 C.outs.forEach((o,i)=>{const n=i+1,esp=o.own>0;
  const lc=esp?'<td>'+esc(C.ins[o.own-1].l)+' <span class="small">(LED de entrada)</span></td>'
              :'<td><input type="text" id="ol'+n+'" maxlength="20" placeholder="Sal'+n+'" value="'+esc(o.l=='Sal'+n?'':o.l)+'"></td>';
  const ac=esp?'<td></td>':'<td><button onclick="saveOut('+n+')">Guardar</button></td>';
  h+='<tr><td>'+n+'</td>'+lc+'<td class="'+(o.v?'on':'off')+'">'+(o.v?'Alta':'Baja')+'</td>'+ac+'</tr>'});
 $('#outs').innerHTML=h;renderAlm()}
function renderAlm(){if(!C.alm)return;
 let h='<tr><th>#</th><th>Modo alarma</th><th>Clase</th><th>Mensaje alarma</th><th>Mensaje normal</th><th>Medios</th><th>Audio entra</th><th>Audio sale</th><th>LED</th><th>Hab.</th><th title="Reportar al servidor (ThingsBoard)">Rep.srv</th><th>Retardo</th><th>Repos.</th><th></th></tr>';
 C.alm.ent.forEach((e,i)=>{const n=i+1;h+='<tr><td>'+n+' '+esc(e.lbl)+'</td>'+
  '<td><select class="msel" id="ae'+n+'"><option value="no"'+(e.modo==0?' selected':'')+'>No</option><option value="alta"'+(e.modo==1?' selected':'')+'>Alta</option><option value="baja"'+(e.modo==2?' selected':'')+'>Baja</option></select></td>'+
  '<td><select class="msel" id="aeC'+n+'"><option value="alarma"'+(e.cl==1?'':' selected')+'>Alarma</option><option value="estado"'+(e.cl==1?' selected':'')+'>Estado</option></select></td>'+
  '<td><input type="text" id="aeA'+n+'" maxlength="48" value="'+esc(e.mA)+'"></td>'+
  '<td><input type="text" id="aeN'+n+'" maxlength="48" value="'+esc(e.mN)+'"></td>'+
  '<td><select class="msel" id="aeM'+n+'">'+medOpts(e.med)+'</select></td>'+
  '<td><input type="text" autocapitalize="off" autocorrect="off" spellcheck="false" id="aeI'+n+'" maxlength="24" placeholder="sin voz" value="'+esc(e.aIn||'')+'" style="min-width:100px"></td>'+
  '<td><input type="text" autocapitalize="off" autocorrect="off" spellcheck="false" id="aeO'+n+'" maxlength="24" placeholder="sin voz" value="'+esc(e.aOut||'')+'" style="min-width:100px"></td>'+
  '<td><input type="number" id="aeL'+n+'" min="0" max="255" value="'+(e.led||0)+'" style="width:64px" title="salida asociada (0 = sin LED)"></td>'+
  '<td style="text-align:center"><input type="checkbox" id="aeH'+n+'"'+(e.hab==0?'':' checked')+'></td>'+
  '<td style="text-align:center"><input type="checkbox" id="aeS'+n+'"'+(e.rpt==0?'':' checked')+' title="Reportar al servidor (ThingsBoard)"></td>'+
  '<td><input type="number" id="aeR'+n+'" min="0" max="9999" value="'+(e.ret||0)+'" style="width:60px"><select class="msel" id="aeRU'+n+'"><option value="seg"'+(e.ru==1?'':' selected')+'>seg</option><option value="min"'+(e.ru==1?' selected':'')+'>min</option></select></td>'+
  '<td style="text-align:center"><input type="checkbox" id="aeP'+n+'"'+(e.rep==0?'':' checked')+'></td>'+
  '<td><button onclick="saveAent('+n+')">Guardar</button></td></tr>'});
 $('#aent').innerHTML=h;
 h='<tr><th>Fuente</th><th>Modo</th><th>Baja (V)</th><th>Alta (V)</th><th>Hist (V)</th><th>Audio entra</th><th>Audio sale</th><th>Medios</th><th></th></tr>';
 C.alm.ana.forEach(a=>{const id=a.id;h+='<tr><td>'+esc(a.lbl)+' ('+id+')</td>'+
  '<td><select class="msel" id="an_'+id+'"><option value="baja"'+(a.modo==0?' selected':'')+'>Baja</option><option value="alta"'+(a.modo==1?' selected':'')+'>Alta</option><option value="ambas"'+(a.modo==2?' selected':'')+'>Ambas</option></select></td>'+
  '<td><input type="number" step="0.01" id="anB_'+id+'" value="'+a.baja+'" style="width:80px"></td>'+
  '<td><input type="number" step="0.01" id="anA_'+id+'" value="'+a.alta+'" style="width:80px"></td>'+
  '<td><input type="number" step="0.01" id="anH_'+id+'" value="'+a.hist+'" style="width:80px"></td>'+
  '<td><input type="text" autocapitalize="off" autocorrect="off" spellcheck="false" id="anI_'+id+'" maxlength="24" placeholder="sin voz" value="'+esc(a.aIn||'')+'" style="min-width:100px"></td>'+
  '<td><input type="text" autocapitalize="off" autocorrect="off" spellcheck="false" id="anO_'+id+'" maxlength="24" placeholder="sin voz" value="'+esc(a.aOut||'')+'" style="min-width:100px"></td>'+
  '<td><select class="msel" id="anM_'+id+'">'+medOpts(a.med)+'</select></td>'+
  '<td><button onclick="saveAana(\''+id+'\')">Guardar</button></td></tr>'});
 $('#aana').innerHTML=h;
 h='<tr><th>#</th><th>Activa</th><th>Expresión</th><th>Msg alarma</th><th>Msg normal</th><th>Audio entra</th><th>Audio sale</th><th>Medios</th><th></th></tr>';
 C.alm.reg.forEach((r,i)=>{const n=i+1;h+='<tr><td>R'+n+'</td>'+
  '<td style="text-align:center"><input type="checkbox" id="rgO'+n+'"'+(r.on?' checked':'')+'></td>'+
  '<td><input type="text" id="rgE'+n+'" maxlength="96" value="'+esc(r.expr)+'" style="min-width:180px"></td>'+
  '<td><input type="text" id="rgA'+n+'" maxlength="48" value="'+esc(r.mA)+'"></td>'+
  '<td><input type="text" id="rgN'+n+'" maxlength="48" value="'+esc(r.mN)+'"></td>'+
  '<td><input type="text" autocapitalize="off" autocorrect="off" spellcheck="false" id="rgI'+n+'" maxlength="24" placeholder="sin voz" value="'+esc(r.aIn||'')+'" style="min-width:100px"></td>'+
  '<td><input type="text" autocapitalize="off" autocorrect="off" spellcheck="false" id="rgD'+n+'" maxlength="24" placeholder="sin voz" value="'+esc(r.aOut||'')+'" style="min-width:100px"></td>'+
  '<td><select class="msel" id="rgM'+n+'">'+medOpts(r.med)+'</select></td>'+
  '<td><button onclick="saveAreg('+n+')">Guardar</button></td></tr>'});
 $('#areg').innerHTML=h;
 h='<tr><th>Número</th><th>Rol</th><th>Alarmas</th><th>Medios</th><th></th></tr>';
 C.alm.tel.forEach(t=>{h+='<tr><td>'+esc(t.n)+'</td><td>'+esc(t.rol)+'</td><td>'+esc(t.alarmas)+'</td><td>'+esc(t.medios)+'</td>'+
  '<td><button onclick="editTel(\''+esc(t.n)+'\',\''+esc(t.alarmas)+'\',\''+esc(t.medios)+'\')">Editar</button> <button class="dng" onclick="if(confirm(\'¿Borrar '+esc(t.n)+'?\'))run([\'Tel Borrar '+esc(t.n)+'\'],\'Teléfono borrado ✔\')">Borrar</button></td></tr>'});
 $('#atel').innerHTML=h;
 if(C.alm.voz){const z=C.alm.voz,g=id=>document.activeElement.id!=id;
  if(g('vack'))$('#vack').checked=!!z.ack; if(g('vtec'))$('#vtec').value=z.tecla;
  if(g('vrei'))$('#vrei').value=z.reint; if(g('vsd'))$('#vsd').value=z.sdes;
  if(g('vsh'))$('#vsh').value=z.shas; if(g('vanti'))$('#vanti').value=z.anti; if(g('vfb'))$('#vfb').checked=!!z.fb}}
function v(id){return $(id).value.trim()}
function medWord(m){return m==0?'ninguno':m==1?'sms':m==2?'audio':'ambas'}
function medOpts(m){m=(m==null?3:m);let o='';[['ninguno','Ninguno'],['sms','SMS'],['audio','Audio'],['ambas','Ambas']].forEach((p,i)=>{o+='<option value="'+p[0]+'"'+(m==i?' selected':'')+'>'+p[1]+'</option>'});return o}
function saveAent(n){const e=C.alm.ent[n-1],l=[];const m=$('#ae'+n).value,cl=$('#aeC'+n).value,hab=$('#aeH'+n).checked?1:0,srv=$('#aeS'+n).checked?1:0,ret=parseInt(v('#aeR'+n)||'0'),ru=$('#aeRU'+n).value,rep=$('#aeP'+n).checked?1:0,mA=v('#aeA'+n),mN=v('#aeN'+n),med=$('#aeM'+n).value,aI=v('#aeI'+n),aO=v('#aeO'+n),led=parseInt(v('#aeL'+n)||'0');
 const cur=e.modo==1?'alta':e.modo==2?'baja':'no';
 if(m!=cur)l.push('Ent '+n+' Alarma '+m);
 if(cl!=(e.cl==1?'estado':'alarma'))l.push('Ent '+n+' Clase '+cl);
 if(hab!=(e.hab==0?0:1))l.push('Ent '+n+' Habilitada '+hab);
 if(srv!=(e.rpt==0?0:1))l.push('Ent '+n+' Reporta '+srv);
 if(ret!=(e.ret||0)||ru!=(e.ru==1?'min':'seg'))l.push('Ent '+n+' Retardo '+ret+' '+ru);
 if(rep!=(e.rep==0?0:1))l.push('Ent '+n+' Reposicion '+rep);
 if(mA!=e.mA)l.push('Ent '+n+' Msgalarma '+mA);
 if(mN!=e.mN)l.push('Ent '+n+' Msgnormal '+mN);
 if(med!=medWord(e.med))l.push('Ent '+n+' Medios '+med);
 if(aI!=(e.aIn||''))l.push('Ent '+n+' Audioin '+aI);
 if(aO!=(e.aOut||''))l.push('Ent '+n+' Audioout '+aO);
 if(led!=(e.led||0))l.push('Entrada '+n+' Led '+led);
 run(l,'Entrada '+n+' (alarma) guardada ✔')}
function saveAana(id){const a=C.alm.ana.find(x=>x.id==id),l=[];
 const m=$('#an_'+id).value,b=v('#anB_'+id),al=v('#anA_'+id),hi=v('#anH_'+id),aI=v('#anI_'+id),aO=v('#anO_'+id),aM=$('#anM_'+id).value;
 const cur=a.modo==1?'alta':a.modo==2?'ambas':'baja';
 if(m!=cur)l.push('Ana '+id+' Modo '+m);
 if(b!=String(a.baja))l.push('Ana '+id+' Baja '+b);
 if(al!=String(a.alta))l.push('Ana '+id+' Alta '+al);
 if(hi!=String(a.hist))l.push('Ana '+id+' Hist '+hi);
 if(aI!=(a.aIn||''))l.push('Ana '+id+' Audioin '+aI);
 if(aO!=(a.aOut||''))l.push('Ana '+id+' Audioout '+aO);
 if(aM!=medWord(a.med))l.push('Ana '+id+' Medios '+aM);
 run(l,id+' guardada ✔')}
function saveAreg(n){const r=C.alm.reg[n-1],l=[];const o=$('#rgO'+n).checked,e=v('#rgE'+n),mA=v('#rgA'+n),mN=v('#rgN'+n),aI=v('#rgI'+n),aO=v('#rgD'+n),rM=$('#rgM'+n).value;
 if(e!=r.expr)l.push('Regla '+n+' Expr '+e);
 if(o!=!!r.on)l.push('Regla '+n+' '+(o?'On':'Off'));
 if(mA!=r.mA)l.push('Regla '+n+' Msgalarma '+mA);
 if(mN!=r.mN)l.push('Regla '+n+' Msgnormal '+mN);
 if(aI!=(r.aIn||''))l.push('Regla '+n+' Audioin '+aI);
 if(aO!=(r.aOut||''))l.push('Regla '+n+' Audioout '+aO);
 if(rM!=medWord(r.med))l.push('Regla '+n+' Medios '+rM);
 run(l,'Regla R'+n+' guardada ✔')}
function addTel(){const n=v('#tnum');if(!n){alert('Falta el número');return}
 const a=v('#tala')||'*';let mm=[];if($('#tmsms').checked)mm.push('sms');if($('#tmaud').checked)mm.push('audio');
 if(!mm.length){alert('Elegí al menos un medio (SMS o Audio)');return}
 run(['Tel Agregar '+n+' '+a+' '+mm.join(',')],'Teléfono de alarmas guardado ✔');$('#tnum').value=''}
function editTel(n,a,m){$('#tnum').value=n;$('#tala').value=a;const s=(m||'').split(',').map(x=>x.trim());
 $('#tmsms').checked=s.indexOf('sms')>=0;$('#tmaud').checked=s.indexOf('audio')>=0;
 $('#tnum').scrollIntoView({block:'center'});$('#tnum').focus()}
function saveVoz(){const z=C.alm.voz,l=[];if(!z)return;
 const ack=$('#vack').checked,tec=v('#vtec'),rei=v('#vrei'),sd=v('#vsd'),sh=v('#vsh'),an=v('#vanti'),fb=$('#vfb').checked;
 if(ack!=!!z.ack)l.push('Voz Ack '+(ack?'1':'0'));
 if(tec&&tec!=String(z.tecla))l.push('Voz Tecla '+tec);
 if(rei!=String(z.reint))l.push('Voz Reintentos '+rei);
 if(sd!=String(z.sdes))l.push('Voz Sildesde '+sd);
 if(sh!=String(z.shas))l.push('Voz Silhasta '+sh);
 if(an!=String(z.anti))l.push('Voz Antirrebote '+an);
 if(fb!=!!z.fb)l.push('Voz Smsfallback '+(fb?'1':'0'));
 run(l,'Voz guardada ✔')}
function saveIn(n){const e=C.ins[n-1],l=[];const lab=v('#il'+n);
 if(lab!=(e.l=='Ent'+n?'':e.l))l.push('Entrada '+n+' Etiqueta '+(lab||'-'));
 run(l,'Entrada '+n+' guardada ✔')}
function toggleHab(){run(['Telealarma '+($('#dhab').checked?'On':'Off')],'Telealarma '+($('#dhab').checked?'habilitado':'deshabilitado')+' ✔')}
function toggleAvisos(){run(['Avisos '+($('#dsav').checked?'On':'Off')],'Avisos del sistema '+($('#dsav').checked?'habilitados':'deshabilitados')+' ✔')}
function toggleEth(){run(['Ethernet '+($('#deth').checked?'On':'Off')],'Ethernet '+($('#deth').checked?'habilitada':'deshabilitada')+' ✔')}
function toggleDatos(){run(['Datos '+($('#dcel').checked?'On':'Off')],'Datos móviles '+($('#dcel').checked?'habilitados':'deshabilitados')+' ✔')}
function saveDev(){const l=[];if(v('#dmod')!=C.dev.modelo)l.push('Equipo Modelo '+(v('#dmod')||'-'));
 if(v('#dser')!=C.dev.serie)l.push('Equipo Serie '+(v('#dser')||'-'));
 if(v('#dubi')!=C.dev.ubic)l.push('Equipo Ubicacion '+(v('#dubi')||'-'));
 if(v('#dsim')!=C.dev.sim)l.push('Equipo Sim '+(v('#dsim')||'-'));run(l,'Datos del equipo guardados ✔')}
function saveOut(n){const o=C.outs[n-1],lab=v('#ol'+n);if(lab!=(o.l=='Sal'+n?'':o.l))run(['Salida '+n+' Etiqueta '+(lab||'-')],'Salida '+n+' guardada ✔');else run([],'Salida '+n+' guardada ✔')}
function saveWifi(){const s=v('#wssid'),p=$('#wpass').value;if(!s){alert('Falta el nombre de la red');return}
 run(['Wifi '+(/\s/.test(s)?'"'+s+'"':s)+(p?' '+p:'')],'WiFi guardado, probando conexión…')}
function saveTb(){const l=[],h=v('#thost'),p=v('#tport'),t=v('#ttok');
 if(h&&(h!=C.tb.host||p!=String(C.tb.port)))l.push('Mqtt Host '+h+' '+p);if(t)l.push('Mqtt Token '+t);
 const pm=v('#tper');if(pm!=''&&pm!=String(C.tb.pm))l.push('Mqtt Intervalo '+pm);
 $('#ttok').value='';run(l,'ThingsBoard guardado ✔')}
function addPhone(){const n=v('#pnum');if(!n)return;run(['Num Agregar '+n+' '+($('#padm').checked?'Admin':'Usuario')],'Número agregado ✔');$('#pnum').value=''}
async function scan(){$('#wlist').innerHTML='<option>Buscando...</option>';try{const r=await(await fetch('/api/scan')).json();
 let h='<option value="">('+r.length+' redes)</option>';r.forEach(w=>{h+='<option value="'+esc(w.s)+'">'+esc(w.s)+' ('+w.r+' dBm'+(w.e?'':', abierta')+')</option>'});$('#wlist').innerHTML=h}catch(e){$('#wlist').innerHTML='<option value="">(error)</option>'}}
load().then(()=>run(['Estado']));setInterval(ping,7000);
</script></body></html>)HTML";

// =====================================================================
//  Utilidades
// =====================================================================
static String jesc(const String &s) {
  String o;
  o.reserve(s.length() + 4);
  for (size_t i = 0; i < s.length(); i++) {
    char c = s[i];
    if (c == '"' || c == '\\') { o += '\\'; o += c; }
    else if ((unsigned char)c < 0x20) o += ' ';
    else o += c;
  }
  return o;
}

// Solo se atiende a quien esta conectado a la red del modo AP (no desde Ethernet ni desde el WiFi cliente)
static bool fromAp() {
  if (server.client().localIP() == WiFi.softAPIP()) { lastUse = millis(); return true; }
  server.send(403, "text/plain", "Solo desde la red del modo AP");
  return false;
}

static String randomPass(size_t n) {
  static const char A[] = "abcdefghjkmnpqrstuvwxyz23456789";   // sin letras/numeros que se confunden (l, 1, o, 0, i)
  String p;
  for (size_t i = 0; i < n; i++) p += A[esp_random() % (sizeof(A) - 1)];
  return p;
}

// =====================================================================
//  Respuestas HTTP
// =====================================================================
static void hPage() {
  if (!fromAp()) return;
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/html; charset=utf-8", PAGE);
}

static void hCmd() {
  if (!fromAp()) return;
  String c = server.arg("c");
  c.trim();
  StringPrint out;
  if (c.length() > 0 && c.length() <= 200) {
    CmdContext ctx;
    ctx.source = CMD_FROM_WEB;
    ctx.role = PHONE_ADMIN;
    ctx.pinOk = true;
    ctx.sender = "página web (AP)";
    cmdExecute(c, out, ctx);
  } else {
    out.print("Comando vacío o demasiado largo\n");
  }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain; charset=utf-8", out.text.length() ? out.text : String("OK"));
}

static void hCfg() {
  if (!fromAp()) return;
  String alist;
  int nAlarm = alarmActiveList(alist);   // estado del motor de alarmas (lo que realmente avisa), no de input_cfg
  String j = "{\"fw\":\"" FW_VERSION "\",\"red\":\"" + String(netActiveName()) + "\",\"canal\":\"" + jesc(tbChannelName()) + "\"";
  { int sq = modemSignalQuality();
    j += ",\"csq\":" + String(sq) + ",\"sdbm\":" + String((sq >= 0 && sq <= 31) ? csqToDbm(sq) : 0); }
  j += ",\"alarma\":" + String(nAlarm ? 1 : 0) + ",\"alarmas\":\"" + jesc(alist) + "\"";
#if BAT_ENABLED
  j += ",\"bat\":{\"int\":" + String(batInternalV(), 2) + ",\"intLow\":" + (batInternalLow() ? "true" : "false") +
       ",\"ext\":" + String(batExternalV(), 1) + ",\"extOk\":" + (batExternalPresent() ? "true" : "false") +
       ",\"extLow\":" + (batExternalLow() ? "true" : "false") + "}";
#endif
  j += ",\"dev\":{\"modelo\":\"" + jesc(devModel()) + "\",\"serie\":\"" + jesc(devSerial()) + "\",\"ubic\":\"" + jesc(devLocation()) + "\",\"sim\":\"" + jesc(devSim()) + "\",\"hab\":" + (devEnabled() ? "true" : "false") + ",\"sav\":" + (devSysNotices() ? "true" : "false") + ",\"eth\":" + (devEth() ? "true" : "false") + ",\"cel\":" + (devCell() ? "true" : "false") + "}";
  j += ",\"wifi\":{\"ssid\":\"" + jesc(wifiSsid()) + "\",\"ok\":" + (wifiConnected() ? "true" : "false") +
       ",\"ip\":\"" + (wifiConnected() ? WiFi.localIP().toString() : String("")) + "\"}";
  j += ",\"tb\":{\"host\":\"" + jesc(tbHost()) + "\",\"port\":" + String((unsigned)tbPort()) +
       ",\"token\":" + (tbHasToken() ? "true" : "false") + ",\"ok\":" + (tbConnected() ? "true" : "false") +
       ",\"pm\":" + String((unsigned)tbPeriodMin()) + "}";
  j += ",\"phones\":[";
  for (int i = 0; i < phoneCount(); i++) {
    String n;
    PhoneRole r;
    if (!phoneGet(i, n, r)) continue;
    if (i) j += ',';
    j += "{\"n\":\"" + jesc(n) + "\",\"admin\":" + (r == PHONE_ADMIN ? "true" : "false") + "}";
  }
  j += "],\"ins\":[";
  for (uint8_t n = 1; n <= ioInputCount(); n++) {
    if (n > 1) j += ',';
    j += "{\"l\":\"" + jesc(inputLabel(n)) + "\",\"h\":\"" + jesc(inputMessage(n, true)) + "\",\"o\":\"" + jesc(inputMessage(n, false)) +
         "\",\"s\":" + (inputSmsEnabled(n) ? "true" : "false") + ",\"d\":" + String((unsigned)inputLed(n)) +
         ",\"v\":" + (ioReadInput(n) ? "1" : "0") + "}";
  }
  j += "],\"outs\":[";
  for (uint8_t n = 1; n <= ioOutputCount(); n++) {
    if (n > 1) j += ',';
    j += "{\"l\":\"" + jesc(outputLabel(n)) + "\",\"v\":" + (ioReadOutput(n) ? "1" : "0") +
         ",\"own\":" + String((unsigned)outputOwner(n)) + "}";
  }
  j += "]";

  // ---------- Motor de alarmas (cfg_store) ----------
  j += ",\"alm\":{\"ent\":[";
  for (uint8_t n = 1; n <= CFG_DIGIN_COUNT; n++) {
    const DigInCfg &d = cfgDigIn(n);
    if (n > 1) j += ',';
    j += "{\"lbl\":\"" + jesc(cfgDigInLabel(n)) + "\",\"modo\":" + String((unsigned)d.modo) + ",\"cl\":" + String((unsigned)d.clase) + ",\"hab\":" + String(d.habilitada ? 1 : 0) + ",\"rpt\":" + String(d.reporta ? 1 : 0) + ",\"ret\":" + String((unsigned)d.retardo) + ",\"ru\":" + String((unsigned)d.retUnidad) + ",\"rep\":" + String(d.avisoRepo ? 1 : 0) +
         ",\"mA\":\"" + jesc(d.msgAlarma) + "\",\"mN\":\"" + jesc(d.msgNormal) + "\",\"med\":" + String((unsigned)d.medios) +
         ",\"aIn\":\"" + jesc(d.audioIn) + "\",\"aOut\":\"" + jesc(d.audioOut) + "\",\"led\":" + String((unsigned)inputLed(n)) + "}";
  }
  j += "],\"ana\":[";
  for (uint8_t i = 0; i < CFG_ANA_COUNT; i++) {
    const AnaCfg &a = cfgAna(i);
    if (i) j += ',';
    j += "{\"id\":\"" + cfgAnaId(i) + "\",\"lbl\":\"" + jesc(cfgAnaLabel(i)) + "\",\"baja\":" + String(a.baja, 2) +
         ",\"alta\":" + String(a.alta, 2) + ",\"hist\":" + String(a.hist, 2) + ",\"modo\":" + String((unsigned)a.modo) +
         ",\"aIn\":\"" + jesc(a.audioIn) + "\",\"aOut\":\"" + jesc(a.audioOut) + "\",\"med\":" + String((unsigned)a.medios) + "}";
  }
  j += "],\"reg\":[";
  for (uint8_t i = 0; i < CFG_RULE_COUNT; i++) {
    const ReglaCfg &r = cfgRegla(i);
    if (i) j += ',';
    j += "{\"expr\":\"" + jesc(r.expr) + "\",\"on\":" + (r.on ? "1" : "0") +
         ",\"mA\":\"" + jesc(r.msgAlarma) + "\",\"mN\":\"" + jesc(r.msgNormal) + "\"" +
         ",\"aIn\":\"" + jesc(r.audioIn) + "\",\"aOut\":\"" + jesc(r.audioOut) + "\",\"med\":" + String((unsigned)r.medios) + "}";
  }
  j += "],\"tel\":[";
  for (uint8_t i = 0; i < cfgTelCount(); i++) {
    const TelCfg &t = cfgTel(i);
    if (i) j += ',';
    j += "{\"n\":\"" + jesc(t.numero) + "\",\"rol\":\"" + jesc(t.rol) + "\",\"alarmas\":\"" + jesc(t.alarmas) +
         "\",\"medios\":\"" + jesc(t.medios) + "\"}";
  }
  j += "]";
  const VozCfg &vz = cfgVoz();
  j += ",\"voz\":{\"ack\":" + String(vz.ackReq ? 1 : 0) + ",\"tecla\":\"" + jesc(String(vz.ackTecla)) +
       "\",\"reint\":" + String((unsigned)vz.reintentos) + ",\"sdes\":" + String((int)vz.silDesde) +
       ",\"shas\":" + String((int)vz.silHasta) + ",\"anti\":" + String((unsigned)vz.antirreboteSeg) +
       ",\"fb\":" + String(vz.smsFallback ? 1 : 0) + "}";
  j += "}}";
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "application/json; charset=utf-8", j);
}

static void hScan() {
  if (!fromAp()) return;
  int n = WiFi.scanNetworks(false, false);          // bloquea unos 2-3 s
  String j = "[";
  int added = 0;
  for (int i = 0; i < n && added < 25; i++) {
    String s = WiFi.SSID(i);
    if (s.length() == 0) continue;
    bool dup = false;                               // la misma red puede verse en varios puntos de acceso
    for (int k = 0; k < i && !dup; k++) if (WiFi.SSID(k) == s) dup = true;
    if (dup) continue;
    if (added++) j += ',';
    j += "{\"s\":\"" + jesc(s) + "\",\"r\":" + String(WiFi.RSSI(i)) + ",\"e\":" + (WiFi.encryptionType(i) == WIFI_AUTH_OPEN ? "false" : "true") + "}";
  }
  j += "]";
  WiFi.scanDelete();
  server.send(200, "application/json; charset=utf-8", j);
}

// Latido para que la pagina detecte si el equipo sigue accesible (reinicio, salida del modo AP, alejarse de la red).
// A proposito NO renueva lastUse (no usa fromAp): asi el modo AP se sigue apagando solo por inactividad real.
static void hPing() {
  if (server.client().localIP() != WiFi.softAPIP()) { server.send(403, "text/plain", "x"); return; }
  server.sendHeader("Cache-Control", "no-store");
  server.send(200, "text/plain", "1");
}

// Cualquier otra direccion lleva a la pagina: asi los celulares la abren solos al conectarse ("portal cautivo")
static void hOther() {
  if (server.client().localIP() != WiFi.softAPIP()) { server.send(404, "text/plain", ""); return; }
  server.sendHeader("Location", "http://" + WiFi.softAPIP().toString() + "/");
  server.send(302, "text/plain", "");
}

// =====================================================================
//  API
// =====================================================================
bool apStart(const String &who, String &msg) {
  if (!active) {
    uint64_t mac = ESP.getEfuseMac();
    char ss[32];
    snprintf(ss, sizeof(ss), "Telemetria-%04X", (unsigned)((mac >> 32) & 0xFFFF));
    apSsid = ss;
    apPass = randomPass(10);
    if (!wifiApOn(apSsid, apPass)) { msg = "No se pudo activar el modo AP"; return false; }
    if (!routesSet) {
      routesSet = true;
      server.on("/", HTTP_GET, hPage);
      server.on("/api/cmd", HTTP_POST, hCmd);
      server.on("/api/cfg", HTTP_GET, hCfg);
      server.on("/api/scan", HTTP_GET, hScan);
      server.on("/api/ping", HTTP_GET, hPing);
      server.onNotFound(hOther);
    }
    server.begin();
    dns.start(53, "*", WiFi.softAPIP());
    active = true;
    emit("AP_ACTIVADO", "red " + apSsid + " (pedido por " + who + ")", false);
  }
  stopPending = false;
  lastUse = millis();
  msg = "Modo AP activo (se apaga solo tras " + String((unsigned long)(AP_TIMEOUT_MS / 60000UL)) + " min sin uso)\n" +
        "Red: " + apSsid + "\nClave: " + apPass + "\nEntrar a http://" + WiFi.softAPIP().toString();
  return true;
}

static void doStop(const String &why) {
  if (!active) return;
  server.stop();
  dns.stop();
  wifiApOff();
  active = false;
  stopPending = false;
  emit("AP_DESACTIVADO", why, false);
}

void apRequestStop(const String &why) {
  if (!active) return;
  stopPending = true;
  stopAt = millis() + 1500;
  stopWhy = why;
}

bool apActive() { return active; }

void apProcess() {
  if (!active) return;
  dns.processNextRequest();
  server.handleClient();
  if (stopPending && (int32_t)(millis() - stopAt) >= 0) { doStop(stopWhy); return; }
  if (millis() - lastUse >= AP_TIMEOUT_MS) doStop("sin uso durante " + String((unsigned long)(AP_TIMEOUT_MS / 60000UL)) + " min");
}

void apPrintStatus(Print &out) {
  if (!active) { out.print("Modo AP: apagado (Ap On para activarlo)\n"); return; }
  out.printf("Modo AP: activo | Red: %s | %d equipo(s) conectado(s)\n", apSsid.c_str(), (int)WiFi.softAPgetStationNum());
  out.printf("Página: http://%s | se apaga en %lu min sin uso\n", WiFi.softAPIP().toString().c_str(),
             (unsigned long)((AP_TIMEOUT_MS - (millis() - lastUse)) / 60000UL));
}

#else   // sin WiFi no hay modo AP
void apSetEventHandler(ApEventFn) {}
bool apStart(const String &, String &msg) { msg = "WiFi deshabilitado en config.h (WIFI_ENABLED 0)"; return false; }
void apRequestStop(const String &) {}
bool apActive() { return false; }
void apProcess() {}
void apPrintStatus(Print &out) { out.print("Modo AP: no disponible (WiFi deshabilitado)\n"); }
#endif
