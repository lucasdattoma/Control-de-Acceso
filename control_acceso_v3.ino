/*
 * ============================================================
 *  SISTEMA DE CONTROL DE ACCESO CON CERRADURA ELECTROMAGNETICA  (v3)
 *  Materia: Integracion Tecnologica - Final
 *  Placa: ESP32 DevKit (30 pines)
 *
 *  Novedades de la v3 (sobre la v2):
 *  - El ESP32 crea su propia red WiFi y una pagina web de administrador
 *    (192.168.4.1) protegida con PIN: muestra las credenciales guardadas,
 *    el registro de accesos (con hora real, tomada del celular) y tiene un
 *    boton para abrir la puerta a distancia.
 *
 *  Novedades de la v2:
 *  - Abre con tarjeta NFC *o* con el celular (app Android con HCE).
 *  - La lista de credenciales se guarda en la memoria flash del ESP32
 *    (Preferences/NVS): sobrevive a cortes de luz y se edita SIN
 *    conectar la placa a la computadora.
 *  - El celular tiene dos identificadores:
 *      * ID de ACCESO: solo abre la puerta.
 *      * ID de ADMIN : solo se envia en modo "Registrar" o "Borrar"
 *                      (se eligen desde la app). Permite agregar y
 *                      borrar tarjetas/celulares guiado por la pantalla.
 *  - Respaldo sin celular: mantener el pulsador interior 3 s entra en
 *    modo REGISTRAR; un toque corto dentro de un modo alterna
 *    REGISTRAR <-> BORRAR; mantener 3 s de nuevo sale.
 *
 *  Funcionamiento que se mantiene de la v1:
 *  - Acceso permitido: rele activo 5 s con cuenta regresiva y LED verde.
 *  - Acceso denegado: mensaje + LED rojo parpadeando.
 *  - Pulsador interior abre desde adentro.
 *  - 10 s sin actividad apaga la luz de la pantalla.
 *
 *  Protocolo con la app (APDU sobre NFC):
 *    El lector envia SELECT con el AID F04C5543415301.
 *    El celular responde texto "X:<id>" + 90 00, donde X es
 *      A = acceso, R = registrar, B = borrar.
 * ============================================================
 */

// ------------------------------------------------------------
// LIBRERIAS
// ------------------------------------------------------------
#include <Arduino.h>
#include <Wire.h>                // I2C (pines 21 SDA y 22 SCL)
#include <SPI.h>
#include <Adafruit_I2CDevice.h>  // Se incluyen antes del truco de abajo
#include <Adafruit_SPIDevice.h>

// Truco: la libreria del PN532 guarda en una variable privada el numero
// de tarjeta "enlistada" (_inListedTag) y la necesitamos para hablarle
// al celular. Se hace publica solo mientras se incluye ESA libreria.
#define private public
#include <Adafruit_PN532.h>      // Lector NFC PN532
#undef private

#include <LiquidCrystal_I2C.h>   // Pantalla LCD 20x4 por I2C
#include <Preferences.h>         // Memoria flash (NVS) del ESP32
#include <WiFi.h>                // WiFi del ESP32 (modo punto de acceso)
#include <WebServer.h>           // Servidor web simple

// ------------------------------------------------------------
// PINES DEL ESP32
// ------------------------------------------------------------
const int RELE      = 26;  // Salida al IN del rele (HIGH = abre la cerradura)
const int LED_ROJO  = 25;  // Pata roja del LED bicolor (con 220 ohm)
const int LED_VERDE = 33;  // Pata verde del LED bicolor (con 220 ohm)
const int BOTON     = 32;  // Pulsador interior (la otra pata a GND)

// ------------------------------------------------------------
// TIEMPOS
// ------------------------------------------------------------
const int SEGUNDOS_ABIERTO = 5;                    // Tiempo con la cerradura abierta
const unsigned long TIEMPO_INACTIVIDAD = 15000;    // 15 s sin actividad -> luz del LCD apagada
const unsigned long TIEMPO_MODO        = 15000;    // Modo registrar/borrar: se cierra solo a los 15 s
const unsigned long PULSACION_LARGA    = 3000;     // Pulsador: 3 s = pulsacion larga

// ------------------------------------------------------------
// WIFI Y PAGINA DE ADMINISTRADOR
// La placa crea su propia red (no necesita router). El celular se
// conecta a ella y abre http://192.168.4.1 en el navegador.
// IMPORTANTE: cambiar estos datos antes de subir el codigo al GitHub publico.
// ------------------------------------------------------------
const char* WIFI_SSID  = "ControlAcceso";   // Nombre de la red
const char* WIFI_CLAVE = "acceso2026";      // Clave (minimo 8 caracteres)
const char* PIN_WEB    = "6666";            // PIN de la pagina de admin

// ------------------------------------------------------------
// CREDENCIALES (lo que guarda la lista)
// ------------------------------------------------------------
// id     : UID de la tarjeta (ej. "2FD4034D") o UUID del celular
// nombre : lo que se muestra en pantalla
// admin  : true = es el celular administrador (NO se puede borrar y
//          solo sirve para entrar a los modos registrar/borrar)
struct Credencial {
  char id[40];
  char nombre[14];
  bool admin;
};

const int MAX_CRED = 20;           // Maximo de credenciales guardadas
Credencial lista[MAX_CRED];        // Lista en RAM (copia de la flash)
int cantidad = 0;                  // Cuantas hay cargadas

// Si se cambia este numero, al arrancar se BORRA la lista de la flash
// y se vuelve a cargar con las semillas de abajo (reinicio de fabrica).
const int VERSION_LISTA = 1;

// Credenciales iniciales (se cargan solo la primera vez).
// IMPORTANTE: el ID de admin es como una llave maestra. No subirlo al
// GitHub publico: antes de hacer commit reemplazarlo por un texto de
// ejemplo (la placa ya lo guardo en su flash y no lo vuelve a leer
// mientras VERSION_LISTA no cambie).
const char* SEMILLA_TARJETA = "2FD4034D";
const char* SEMILLA_CELULAR = "4d38d008-93ab-40aa-806a-40b56fbb9942";
const char* SEMILLA_ADMIN   = "d19b926b-e513-4848-bced-a958c745d171";

// ------------------------------------------------------------
// COMUNICACION CON EL CELULAR
// ------------------------------------------------------------
// APDU SELECT: 00 A4 04 00 07 + AID de nuestra app (F0 4C 55 43 41 53 01)
uint8_t SELECT_APDU[] = {0x00, 0xA4, 0x04, 0x00, 0x07,
                         0xF0, 0x4C, 0x55, 0x43, 0x41, 0x53, 0x01};

// ------------------------------------------------------------
// OBJETOS
// ------------------------------------------------------------
Adafruit_PN532 nfc(-1, -1);  // PN532 por I2C (sin pines IRQ ni RESET)
LiquidCrystal_I2C* lcd;      // Se crea en setup() cuando se conoce la direccion
Preferences memoria;         // Acceso a la flash
WebServer servidor(80);      // Servidor web en el puerto 80

// ------------------------------------------------------------
// VARIABLES GLOBALES
// ------------------------------------------------------------
enum Modo { REPOSO, REGISTRAR, BORRAR };
Modo modo = REPOSO;                 // Modo actual
unsigned long modoHasta = 0;        // Momento (ms) en que el modo se cierra solo
int ultimoSeg = -1;                 // Ultimo numero mostrado en la cuenta del modo

unsigned long ultimaActividad = 0;  // Ultima accion del usuario (para la luz del LCD)
bool luzPrendida = true;

// "libre" = ya se retiro la tarjeta/celular de la lectura anterior.
// Evita leer lo mismo dos veces (por ejemplo, registrar y enseguida
// decir "ya registrada"). Se vuelve true cuando el lector no ve nada.
bool libre = true;

// ============================================================
// REGISTRO DE ACCESOS (en RAM, los ultimos MAX_LOG)
// La placa no tiene reloj: cada evento guarda "segundos desde que
// arranco". Cuando se abre la pagina, el navegador del celular conoce
// la hora real y calcula la hora de cada evento restando.
// ============================================================
struct Evento {
  uint32_t seg;     // Segundos desde el arranque en que ocurrio
  char tipo;        // A=acceso, D=denegado, P=pulsador, W=web, R=registrada, B=borrada, M=modo admin
  char detalle[22]; // Nombre o identificador
};

const int MAX_LOG = 30;
Evento registro[MAX_LOG];
int totalEventos = 0;      // Cuantos eventos hubo en total (puede superar MAX_LOG)
bool abrirPorWeb = false;  // La pagina pide abrir: lo hace el loop()

// registrarEvento(): agrega un evento al registro circular
// (cuando se llena, pisa el mas viejo).
void registrarEvento(char tipo, String detalle) {
  Evento &e = registro[totalEventos % MAX_LOG];
  e.seg = millis() / 1000;
  e.tipo = tipo;
  snprintf(e.detalle, sizeof(e.detalle), "%s", detalle.c_str());
  totalEventos++;
}

// ============================================================
// FUNCIONES DE PANTALLA
// ============================================================

// pantalla(): escribe hasta 4 lineas (se cortan a 20 caracteres
// para que no se pasen a otra fila del LCD).
void pantalla(String l1, String l2 = "", String l3 = "", String l4 = "") {
  lcd->clear();
  lcd->setCursor(0, 0); lcd->print(l1.substring(0, 20));
  lcd->setCursor(0, 1); lcd->print(l2.substring(0, 20));
  lcd->setCursor(0, 2); lcd->print(l3.substring(0, 20));
  lcd->setCursor(0, 3); lcd->print(l4.substring(0, 20));
}

// esperarLectura(): pausa el tiempo necesario para poder LEER un mensaje.
// El tiempo depende de cuantos caracteres tiene (1,5 s + 60 ms por letra),
// con un minimo de 3 s y un maximo de 7 s.
void esperarLectura(String l1, String l2 = "", String l3 = "", String l4 = "") {
  unsigned long ms = 1500UL + 60UL * (l1.length() + l2.length() + l3.length() + l4.length());
  if (ms < 3000) ms = 3000;
  if (ms > 7000) ms = 7000;
  delay(ms);
}

// despertar(): prende la luz del LCD y reinicia el contador de inactividad.
void despertar() {
  if (!luzPrendida) {
    lcd->backlight();
    luzPrendida = true;
  }
  ultimaActividad = millis();
}

// reposo(): estado normal. Cerradura cerrada, LED rojo, "Acerque tarjeta".
void reposo() {
  modo = REPOSO;
  digitalWrite(RELE, LOW);        // Rele apagado -> cerradura alimentada (cerrada)
  digitalWrite(LED_VERDE, LOW);
  digitalWrite(LED_ROJO, HIGH);
  pantalla("  CONTROL DE ACCESO", "", "  Acerque tarjeta", "  o celular");
  ultimaActividad = millis();
}

// lineaCuenta(): reescribe solo la 4ta linea con los segundos que quedan
// del modo (sin borrar toda la pantalla, para que no parpadee).
void lineaCuenta(int seg) {
  String t = "Sale en " + String(seg) + " s";
  while (t.length() < 20) t += " ";
  lcd->setCursor(0, 3);
  lcd->print(t);
}

// pintarModo(): dibuja la pantalla del modo actual (registrar o borrar).
void pintarModo() {
  // Ambos LED prendidos = color naranja: indica "modo administrador"
  digitalWrite(LED_ROJO, HIGH);
  digitalWrite(LED_VERDE, HIGH);
  if (modo == REGISTRAR) {
    pantalla("  MODO REGISTRAR", "Acerque tarjeta o", "celular a agregar");
  } else {
    pantalla("   MODO BORRAR", "Acerque tarjeta o", "celular a borrar");
  }
  ultimoSeg = -1;  // Fuerza a redibujar la cuenta
}

// entrarModo(): activa REGISTRAR o BORRAR por TIEMPO_MODO.
void entrarModo(Modo m) {
  modo = m;
  modoHasta = millis() + TIEMPO_MODO;
  libre = false;   // Obliga a retirar el celular antes de aceptar la siguiente lectura
  despertar();
  pintarModo();
}

// avisoModo(): muestra un mensaje (el tiempo depende del largo) y vuelve a la pantalla del modo.
// Cada accion renueva el tiempo del modo para poder cargar varias seguidas.
void avisoModo(String l1, String l2, String l3 = "") {
  pantalla(l1, l2, l3);
  esperarLectura(l1, l2, l3);
  modoHasta = millis() + TIEMPO_MODO;
  pintarModo();
}

// ============================================================
// FUNCIONES DE ACCESO
// ============================================================

// abrir(): abre la cerradura SEGUNDOS_ABIERTO con cuenta regresiva.
void abrir(String titulo, String mensaje) {
  digitalWrite(LED_ROJO, LOW);
  digitalWrite(LED_VERDE, HIGH);
  digitalWrite(RELE, HIGH);       // Rele activado -> puerta abierta

  for (int s = SEGUNDOS_ABIERTO; s > 0; s--) {
    pantalla(titulo, mensaje, "", "Cerrando en " + String(s) + " s");
    delay(1000);
  }
  reposo();
}

// denegar(): muestra acceso denegado. "que" = "Tarjeta" o "Celular",
// id = identificador (se muestran solo los primeros 8 caracteres).
void denegar(String que, String id) {
  registrarEvento('D', que + " " + id.substring(0, 8));
  digitalWrite(LED_VERDE, LOW);
  pantalla("  ACCESO DENEGADO", "", que + ": " + id.substring(0, 8));

  for (int i = 0; i < 6; i++) {                       // 3 parpadeos del rojo
    digitalWrite(LED_ROJO, i % 2 == 0 ? LOW : HIGH);
    delay(250);
  }
  esperarLectura("  ACCESO DENEGADO", "", que + ": " + id.substring(0, 8));
  reposo();
}

// ============================================================
// LISTA DE CREDENCIALES (flash)
// ============================================================

// agregar(): suma una credencial a la lista en RAM. Devuelve false si esta llena.
bool agregar(const char* id, const char* nombre, bool admin) {
  if (cantidad >= MAX_CRED) return false;
  snprintf(lista[cantidad].id, sizeof(lista[cantidad].id), "%s", id);
  snprintf(lista[cantidad].nombre, sizeof(lista[cantidad].nombre), "%s", nombre);
  lista[cantidad].admin = admin;
  cantidad++;
  return true;
}

// guardarLista(): copia la lista de la RAM a la flash.
void guardarLista() {
  memoria.begin("acceso", false);                    // false = lectura y escritura
  memoria.putInt("ver", VERSION_LISTA);
  memoria.putInt("n", cantidad);
  memoria.putBytes("lista", lista, sizeof(lista));
  memoria.end();
}

// cargarLista(): lee la lista de la flash. Si es la primera vez (o cambio
// VERSION_LISTA) carga las semillas y las guarda.
void cargarLista() {
  memoria.begin("acceso", false);
  int ver = memoria.getInt("ver", 0);
  if (ver != VERSION_LISTA) {
    memoria.end();
    cantidad = 0;
    agregar(SEMILLA_TARJETA, "Lucas", false);
    agregar(SEMILLA_CELULAR, "Cel Lucas", false);
    agregar(SEMILLA_ADMIN,   "ADMIN", true);
    guardarLista();
    Serial.println("Lista inicial cargada en flash");
    return;
  }
  cantidad = memoria.getInt("n", 0);
  memoria.getBytes("lista", lista, sizeof(lista));
  memoria.end();
  if (cantidad < 0 || cantidad > MAX_CRED) cantidad = 0;  // Proteccion
  Serial.println("Lista cargada: " + String(cantidad) + " credenciales");
}

// buscar(): devuelve la posicion de un ID en la lista, o -1 si no esta.
int buscar(String id) {
  for (int i = 0; i < cantidad; i++) {
    if (id == lista[i].id) return i;
  }
  return -1;
}

// borrar(): saca la posicion i de la lista corriendo las demas.
void borrar(int i) {
  for (int j = i; j < cantidad - 1; j++) lista[j] = lista[j + 1];
  cantidad--;
}

// ============================================================
// LECTURA DE TARJETAS Y CELULARES
// ============================================================

// aHex(): convierte el UID (bytes) a texto hexadecimal, ej. "2FD4034D".
String aHex(uint8_t* uid, uint8_t largo) {
  String s = "";
  for (int i = 0; i < largo; i++) {
    if (uid[i] < 0x10) s += "0";
    s += String(uid[i], HEX);
  }
  s.toUpperCase();
  return s;
}

// consultarCelular(): le manda el SELECT a lo que esta apoyado. Si es un
// celular con la app, responde "X:<id>" + 90 00.
// Devuelve true si respondio la app; tipo = 'A','R' o 'B'; idCel = UUID.
bool consultarCelular(char &tipo, String &idCel) {
  nfc._inListedTag = 1;                    // El PN532 le da el numero 1 al primer objetivo
  uint8_t resp[60];
  uint8_t largoResp = sizeof(resp);
  if (!nfc.inDataExchange(SELECT_APDU, sizeof(SELECT_APDU), resp, &largoResp)) return false;
  if (largoResp < 5) return false;
  if (resp[largoResp - 2] != 0x90 || resp[largoResp - 1] != 0x00) return false;  // Estado OK
  if (resp[1] != ':') return false;
  tipo = (char)resp[0];
  idCel = "";
  for (int i = 2; i < largoResp - 2; i++) idCel += (char)resp[i];
  return true;
}

// procesar(): decide que hacer con una credencial leida segun el modo.
// que = "Tarjeta"/"Celular", tipo = 'A' acceso, 'R' registrar, 'B' borrar.
void procesar(String que, char tipo, String id) {
  int pos = buscar(id);

  // --- Comandos del administrador (solo vienen del celular admin) ---
  if (tipo == 'R' || tipo == 'B') {
    if (pos >= 0 && lista[pos].admin) {
      registrarEvento('M', tipo == 'R' ? "Modo registrar" : "Modo borrar");
      entrarModo(tipo == 'R' ? REGISTRAR : BORRAR);
    } else {
      denegar(que, id);   // Alguien intento usar un ID de admin falso
    }
    return;
  }

  // --- Modo normal: abrir o denegar ---
  if (modo == REPOSO) {
    if (pos >= 0 && !lista[pos].admin) {
      registrarEvento('A', String(lista[pos].nombre));
      abrir(" ACCESO PERMITIDO", "Bienvenido " + String(lista[pos].nombre));
    } else {
      denegar(que, id);
    }
    return;
  }

  // --- Modo REGISTRAR: agrega lo que se apoye ---
  if (modo == REGISTRAR) {
    if (pos >= 0) {
      avisoModo("  YA REGISTRADA", String(lista[pos].nombre));
    } else if (cantidad >= MAX_CRED) {
      avisoModo("  LISTA LLENA", "Borre alguna antes");
    } else {
      String nombre = que + " " + String(cantidad);   // Ej. "Tarjeta 3"
      agregar(id.c_str(), nombre.c_str(), false);
      guardarLista();
      registrarEvento('R', nombre);
      avisoModo("   REGISTRADA", nombre, "Ya puede abrir");
    }
    return;
  }

  // --- Modo BORRAR: elimina lo que se apoye ---
  if (pos < 0) {
    avisoModo(" NO ESTABA", " REGISTRADA");
  } else if (lista[pos].admin) {
    avisoModo(" ADMIN: NO SE", " PUEDE BORRAR");
  } else {
    String nombre = String(lista[pos].nombre);
    borrar(pos);
    guardarLista();
    registrarEvento('B', nombre);
    avisoModo("   BORRADA", nombre);
  }
}

// ============================================================
// PULSADOR INTERIOR
// ============================================================
// Toque corto : en reposo abre la puerta; dentro de un modo alterna
//               REGISTRAR <-> BORRAR.
// Mantener 3 s: en reposo entra en REGISTRAR; dentro de un modo, sale.
void revisarBoton() {
  if (digitalRead(BOTON) != LOW) return;
  delay(30);                                   // Anti-rebote
  if (digitalRead(BOTON) != LOW) return;

  despertar();
  unsigned long inicio = millis();
  bool largo = false;

  while (digitalRead(BOTON) == LOW) {          // Mientras siga apretado
    if (!largo && millis() - inicio >= PULSACION_LARGA) {
      largo = true;
      if (modo == REPOSO) entrarModo(REGISTRAR);
      else reposo();
    }
    delay(10);
  }
  if (largo) return;

  // Toque corto
  if (modo == REPOSO) {
    registrarEvento('P', "Boton interior");
    abrir("CERRADURA ABIERTA", "Por boton interior");
  } else {
    entrarModo(modo == REGISTRAR ? BORRAR : REGISTRAR);
  }
}

// ============================================================
// PAGINA WEB DE ADMINISTRADOR
// ============================================================

// La pagina completa (HTML + JavaScript). El JavaScript corre en el
// celular: pide los datos a la placa y arma las tablas.
const char PAGINA[] PROGMEM = R"rawliteral(
<!DOCTYPE html>
<html lang="es"><head><meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>Control de Acceso</title>
<style>
 body{font-family:sans-serif;margin:0;padding:16px;background:#222;color:#eee}
 h1{font-size:22px} h2{font-size:17px;margin-top:24px}
 input,button{font-size:18px;padding:10px;margin:4px 0;width:100%;box-sizing:border-box}
 button{background:#3b7;border:0;color:#fff;border-radius:6px}
 button.abrir{background:#d83}
 table{width:100%;border-collapse:collapse;font-size:15px}
 td,th{border-bottom:1px solid #444;padding:6px;text-align:left}
 .ok{color:#6d6}.mal{color:#f66}.msg{color:#fc6;min-height:22px}
</style></head><body>
<h1>Control de Acceso</h1>
<div id="login">
 <input id="pin" type="password" inputmode="numeric" placeholder="PIN de admin">
 <button onclick="entrar()">Entrar</button>
</div>
<div id="panel" style="display:none">
 <button class="abrir" onclick="abrir()">ABRIR PUERTA</button>
 <div class="msg" id="msg"></div>
 <h2>Credenciales guardadas</h2>
 <table id="cred"></table>
 <h2>Ultimos accesos</h2>
 <table id="log"></table>
</div>
<script>
let pin='';
const TIPOS={A:['Abrio','ok'],D:['DENEGADO','mal'],P:['Boton interior','ok'],
 W:['Abierto desde web','ok'],R:['Registrada',''],B:['Borrada',''],M:['Modo admin','']};
function esc(t){return String(t).replace(/[&<>"]/g,c=>({'&':'&amp;','<':'&lt;','>':'&gt;','"':'&quot;'}[c]));}
function mostrar(t){document.getElementById('msg').textContent=t;}
async function entrar(){
 pin=document.getElementById('pin').value;
 document.getElementById('pin').value='';
 await cargar(true);
}
async function cargar(primera){
 try{
  const r=await fetch('/api/datos?pin='+encodeURIComponent(pin));
  if(r.status==401){pin='';alert('PIN incorrecto');return;}
  const d=await r.json();
  document.getElementById('login').style.display='none';
  document.getElementById('panel').style.display='block';
  let h='<tr><th>Nombre</th><th>Tipo</th><th>ID</th></tr>';
  d.cred.forEach(c=>{h+='<tr><td>'+esc(c.n)+(c.a?' (admin)':'')+'</td><td>'+esc(c.t)+'</td><td>'+esc(c.id)+'</td></tr>';});
  document.getElementById('cred').innerHTML=h;
  let l='<tr><th>Hora</th><th>Evento</th><th>Detalle</th></tr>';
  d.log.forEach(e=>{
   const hora=new Date(Date.now()-(d.ahora-e.s)*1000).toLocaleTimeString('es-AR');
   const t=TIPOS[e.t]||[e.t,''];
   l+='<tr><td>'+hora+'</td><td class="'+t[1]+'">'+t[0]+'</td><td>'+esc(e.d)+'</td></tr>';
  });
  document.getElementById('log').innerHTML=l;
 }catch(x){mostrar('Sin conexion con la placa');}
}
async function abrir(){
 if(!confirm('Abrir la puerta?'))return;
 const r=await fetch('/api/abrir?pin='+encodeURIComponent(pin));
 mostrar(r.ok?'Puerta abierta 5 segundos':'No autorizado');
 setTimeout(()=>cargar(),1500);
}
setInterval(()=>{if(pin)cargar();},3000);
</script></body></html>
)rawliteral";

// pinWebOk(): verifica el PIN que viene en la direccion (?pin=1234)
bool pinWebOk() {
  return servidor.arg("pin") == String(PIN_WEB);
}

// webPagina(): entrega la pagina (el PIN se pide dentro de la pagina)
void webPagina() {
  servidor.send_P(200, "text/html", PAGINA);
}

// webDatos(): devuelve en formato JSON las credenciales y el registro
// (del mas nuevo al mas viejo). Los IDs se acortan a 8 caracteres y el
// ID del admin NO se muestra.
void webDatos() {
  if (!pinWebOk()) { servidor.send(401, "text/plain", "PIN"); return; }

  String j = "{\"ahora\":" + String(millis() / 1000) + ",\"cred\":[";
  for (int i = 0; i < cantidad; i++) {
    if (i > 0) j += ",";
    String id = lista[i].admin ? String("--------") : String(lista[i].id).substring(0, 8);
    String tipo = strlen(lista[i].id) <= 14 ? "Tarjeta" : "Celular";
    j += "{\"n\":\"" + String(lista[i].nombre) + "\",\"t\":\"" + tipo +
         "\",\"id\":\"" + id + "\",\"a\":" + String(lista[i].admin ? 1 : 0) + "}";
  }
  j += "],\"log\":[";
  int mostrar = totalEventos < MAX_LOG ? totalEventos : MAX_LOG;
  for (int k = 0; k < mostrar; k++) {
    Evento &e = registro[(totalEventos - 1 - k) % MAX_LOG];  // Del mas nuevo al mas viejo
    if (k > 0) j += ",";
    j += "{\"s\":" + String(e.seg) + ",\"t\":\"" + String(e.tipo) +
         "\",\"d\":\"" + String(e.detalle) + "\"}";
  }
  j += "]}";
  servidor.send(200, "application/json", j);
}

// webAbrir(): la pagina pide abrir. No se abre aca (abrir() espera 5 s y
// frenaria el servidor): se deja una marca y la atiende loop().
void webAbrir() {
  if (!pinWebOk()) { servidor.send(401, "text/plain", "PIN"); return; }
  abrirPorWeb = true;
  servidor.send(200, "text/plain", "ok");
}

// ============================================================
// SETUP
// ============================================================
void setup() {
  pinMode(RELE, OUTPUT);
  digitalWrite(RELE, LOW);           // Arranca cerrada (seguridad)
  pinMode(LED_ROJO, OUTPUT);
  pinMode(LED_VERDE, OUTPUT);
  pinMode(BOTON, INPUT_PULLUP);

  Serial.begin(115200);
  Wire.begin(21, 22);

  // Pantalla: direccion 0x27 o 0x3F, se prueba cual responde
  byte dir = 0x27;
  Wire.beginTransmission(0x3F);
  if (Wire.endTransmission() == 0) dir = 0x3F;
  lcd = new LiquidCrystal_I2C(dir, 20, 4);
  lcd->init();
  lcd->backlight();

  // Lector NFC
  nfc.begin();
  if (!nfc.getFirmwareVersion()) {
    pantalla("ERROR:", "Lector NFC no", "detectado");
    while (true) delay(10);
  }
  nfc.SAMConfig();

  cargarLista();   // Lee las credenciales guardadas en la flash

  // --- WiFi propio + servidor web ---
  WiFi.mode(WIFI_AP);
  WiFi.softAP(WIFI_SSID, WIFI_CLAVE);          // Crea la red
  servidor.on("/", webPagina);
  servidor.on("/api/datos", webDatos);
  servidor.on("/api/abrir", webAbrir);
  servidor.begin();
  Serial.println("WiFi activo (red: " + String(WIFI_SSID) + ")");
  // Los datos de la red NO se muestran en el LCD: solo los ve el admin en la app.

  reposo();
}

// ============================================================
// LOOP
// ============================================================
void loop() {
  // --- 0) Atender la pagina web y el pedido de apertura remota ---
  servidor.handleClient();
  if (abrirPorWeb) {
    abrirPorWeb = false;
    despertar();
    registrarEvento('W', "Admin web");
    abrir("ABIERTO POR WEB", "Administrador");
  }

  // --- 1) Luz del LCD (no se apaga mientras hay un modo activo) ---
  if (modo == REPOSO && luzPrendida && millis() - ultimaActividad > TIEMPO_INACTIVIDAD) {
    lcd->noBacklight();
    luzPrendida = false;
  }

  // --- 2) Tiempo del modo registrar/borrar ---
  if (modo != REPOSO) {
    if ((long)(millis() - modoHasta) >= 0) {
      pantalla("  TIEMPO AGOTADO");
      esperarLectura("  TIEMPO AGOTADO");
      reposo();
    } else {
      int seg = (modoHasta - millis()) / 1000 + 1;
      if (seg != ultimoSeg) {
        ultimoSeg = seg;
        lineaCuenta(seg);
      }
    }
  }

  // --- 3) Pulsador interior ---
  revisarBoton();

  // --- 4) Lectura NFC (maximo 200 ms para que el boton responda rapido) ---
  uint8_t uid[7];
  uint8_t largo;
  bool hay = nfc.readPassiveTargetID(PN532_MIFARE_ISO14443A, uid, &largo, 200);

  if (!hay) {          // No hay nada apoyado: ya se puede leer otra cosa
    libre = true;
    return;
  }
  if (!libre) return;  // Sigue apoyada la lectura anterior: se ignora

  despertar();
  libre = false;

  String uidHex = aHex(uid, largo);
  String que = "Tarjeta";
  char tipo = 'A';
  String id = uidHex;

  // Si el UID no es una tarjeta conocida, se le pregunta a la app del celular
  if (buscar(uidHex) < 0) {
    char t;
    String idCel;
    if (consultarCelular(t, idCel)) {
      que = "Celular";
      tipo = t;
      id = idCel;
    } else if (largo == 4 && uid[0] == 0x08) {
      // UID que empieza con 08 = numero aleatorio = celular sin la app activa
      Serial.println("Celular sin respuesta de la app");
      pantalla("  CELULAR SIN APP", "Desbloquee, abra la", "app y reintente");
      esperarLectura("  CELULAR SIN APP", "Desbloquee, abra la", "app y reintente");
      if (modo == REPOSO) reposo(); else pintarModo();
      return;
    }
  }

  Serial.println(que + " " + String(tipo) + ": " + id);
  procesar(que, tipo, id);
}