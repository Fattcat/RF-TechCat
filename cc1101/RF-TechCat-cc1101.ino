/*
 * ╔═══════════════════════════════════════════════════════╗
 * ║   ESP32 + CC1101 — Plná podpora RF signálov           ║
 * ║   Modulácie: 2-FSK, GFSK, ASK/OOK, 4-FSK, MSK         ║
 * ║   Freq: 300–928 MHz | Prijatie, uloženie, vysielanie  ║
 * ╚═══════════════════════════════════════════════════════╝
 * Potrebné knižnice (Arduino Library Manager):
 *   1. SmartRC-CC1101-Driver-Lib  (autor: LSatan)
 *   2. rc-switch                  (autor: sui77)
 *   3. ESPAsyncWebServer          (autor: lacamera / me-no-dev)
 *   4. AsyncTCP                   (autor: dvarrel)
 *
 * Zapojenie CC1101 → ESP32:
 *   VCC  → 3.3V  (!)
 *   GND  → GND
 *   SCK  → GPIO 18
 *   MISO → GPIO 19
 *   MOSI → GPIO 23
 *   CSN  → GPIO 5
 *   GDO0 → GPIO 2   ← interrupt / RCSwitch príjem
 *   GDO2 → GPIO 4   ← RCSwitch vysielanie
 */

#include <SPI.h>
#include <ELECHOUSE_CC1101_SRC_DRV.h>
#include <RCSwitch.h>
#include <WiFi.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <EEPROM.h>

// ─── Piny ──────────────────────────────────────────────────────────────────
#define PIN_SCK   18
#define PIN_MISO  19
#define PIN_MOSI  23
#define PIN_CS     5
#define PIN_GDO0   2    // RX interrupt & RCSwitch RX
#define PIN_GDO2   4    // RCSwitch TX

// ─── WiFi ──────────────────────────────────────────────────────────────────
const char* AP_SSID = "CC1101-RF";
const char* AP_PASS = "rfcontrol";

// ─── Konštanty ─────────────────────────────────────────────────────────────
#define MAX_CODES        20
#define RAW_DATA_MAX     58     // max bajtov raw paketu
#define RECEIVE_TIMEOUT  6000   // ms
#define ITEM_SLOT_SIZE   128    // bytes per slot in EEPROM (zarovnanie)
#define EEPROM_SIZE      (MAX_CODES * ITEM_SLOT_SIZE + 4)

// ─── Typy signálov ─────────────────────────────────────────────────────────
#define SIG_OOK     0   // RCSwitch kód (garážové brány, zásuvky...)
#define SIG_FSK     1   // FSK/GFSK/MSK raw paket

// ─── Modulácie ─────────────────────────────────────────────────────────────
#define MOD_2FSK    0
#define MOD_GFSK    1
#define MOD_OOK     2
#define MOD_4FSK    4
#define MOD_MSK     7

// ─────────────────────────────────────────────────────────────────────────
// Štruktúra záznamu — packed aby EEPROM.get/put fungovalo bez paddingu
// ─────────────────────────────────────────────────────────────────────────
struct __attribute__((packed)) CodeItem {
    char     name[32];          // meno záznamu (null-terminated)
    float    frequency;         // MHz (300.0 – 928.0)
    uint8_t  modulation;        // MOD_* konštanta
    float    dataRate;          // kBaud
    float    bandwidth;         // kHz (napr. 58.0, 101.5, 203.0, 325.0, 650.0...)
    int8_t   txPower;           // dBm (-30, -20, -15, -10, 0, 5, 7, 10, 12)
    uint8_t  syncMode;          // 0=žiadny, 2=16-bit, 3=30/32bit
    uint8_t  syncWordH;         // horný bajt sync slova
    uint8_t  syncWordL;         // dolný bajt sync slova
    uint8_t  pktLen;            // dĺžka paketu v bajtoch (pre FSK)
    uint8_t  sigType;           // SIG_OOK alebo SIG_FSK

    // OOK / RCSwitch polia
    uint32_t rcCode;            // dekódovaný kód
    uint8_t  rcProtocol;        // RCSwitch protokol (1–12)
    uint16_t rcPulseLen;        // dĺžka pulzu µs
    uint8_t  rcBits;            // počet bitov

    // FSK raw paket
    uint8_t  rawData[RAW_DATA_MAX];
    uint8_t  rawLen;            // platný počet bajtov v rawData

    int8_t   lastRssi;          // RSSI pri zachytení (dBm)
    uint8_t  _pad[3];           // zarovnanie na 128B
    // Skutočná veľkosť: 32+4+1+4+4+1+1+1+1+1+1+4+1+2+1+58+1+1+3 = 122 → s _pad = 125
    // Slot je 128, zvyšných 3B nepoužité — OK
};

static_assert(sizeof(CodeItem) <= ITEM_SLOT_SIZE,
              "CodeItem sa nevojde do slotu! Znížte RAW_DATA_MAX.");

// ─────────────────────────────────────────────────────────────────────────
// Globálne premenné
// ─────────────────────────────────────────────────────────────────────────
CodeItem     store[MAX_CODES];
int          storeCount = 0;

RCSwitch     rcRX;
RCSwitch     rcTX;

AsyncWebServer server(80);
AsyncWebSocket ws("/ws");

// Stav zachytávania
volatile bool rxActive       = false;
unsigned long rxStartMs      = 0;
String        rxPendingName  = "Signal";
uint8_t       rxModulation   = MOD_OOK;
float         rxFrequency    = 433.92f;
float         rxDataRate     = 3.79f;
float         rxBandwidth    = 812.5f;
int8_t        rxTxPower      = 12;
uint8_t       rxSyncMode     = 2;
uint8_t       rxSyncH        = 0xD3;
uint8_t       rxSyncL        = 0x91;
uint8_t       rxPktLen       = 10;

// ─────────────────────────────────────────────────────────────────────────
// EEPROM
// ─────────────────────────────────────────────────────────────────────────
void eepromLoad() {
    storeCount = 0;
    uint32_t magic = 0;
    EEPROM.get(0, magic);
    if (magic != 0xCC1101AA) {
        Serial.println("EEPROM: nový / vymazaný");
        return;
    }
    for (int i = 0; i < MAX_CODES; i++) {
        CodeItem item;
        EEPROM.get(4 + i * ITEM_SLOT_SIZE, item);
        if (item.name[0] == '\0' || item.name[0] == (char)0xFF) break;
        item.name[31] = '\0';
        if (item.frequency < 300.0f || item.frequency > 928.0f) item.frequency = 433.92f;
        if (item.rawLen > RAW_DATA_MAX) item.rawLen = 0;
        store[storeCount++] = item;
    }
    Serial.printf("EEPROM: načítaných %d kódov\n", storeCount);
}

void eepromFlush() {
    uint32_t magic = 0xCC1101AA;
    EEPROM.put(0, magic);
    for (int i = 0; i < MAX_CODES; i++) {
        if (i < storeCount) {
            EEPROM.put(4 + i * ITEM_SLOT_SIZE, store[i]);
        } else {
            CodeItem empty;
            memset(&empty, 0, sizeof(empty));
            EEPROM.put(4 + i * ITEM_SLOT_SIZE, empty);
        }
    }
    EEPROM.commit();
}

bool eepromSave(const CodeItem& item) {
    if (storeCount >= MAX_CODES) return false;
    store[storeCount++] = item;
    eepromFlush();
    return true;
}

bool eepromDelete(int idx) {
    if (idx < 0 || idx >= storeCount) return false;
    for (int i = idx; i < storeCount - 1; i++) store[i] = store[i+1];
    storeCount--;
    eepromFlush();
    return true;
}

void eepromClear() {
    storeCount = 0;
    uint8_t blank = 0;
    for (int i = 0; i < EEPROM_SIZE; i++) EEPROM.write(i, blank);
    EEPROM.commit();
    Serial.println("EEPROM vymazaná");
}

// ─────────────────────────────────────────────────────────────────────────
// CC1101 konfigurácia
// ─────────────────────────────────────────────────────────────────────────
void cc1101Configure(float mhz, uint8_t mod, float drate, float bw,
                     int8_t power, uint8_t syncMode, uint8_t syncH, uint8_t syncL,
                     uint8_t pktLen) {
    ELECHOUSE_cc1101.SetIdle();
    ELECHOUSE_cc1101.setMHZ(mhz);
    ELECHOUSE_cc1101.setModulation(mod);
    ELECHOUSE_cc1101.setDRate(drate);
    ELECHOUSE_cc1101.setRxBW(bw);
    ELECHOUSE_cc1101.setPA(power);
    ELECHOUSE_cc1101.setSyncMode(syncMode);
    if (syncMode > 0) {
        ELECHOUSE_cc1101.setSyncWord(syncH, syncL);
    }
    if (mod != MOD_OOK) {
        ELECHOUSE_cc1101.setPktSize(pktLen);
    }
    Serial.printf("CC1101 nakonfigurovaný: %.2fMHz | mod=%d | %.2fkBd | BW=%.1fkHz | %ddBm | sync=%d [%02X%02X] | pkt=%d\n",
                  mhz, mod, drate, bw, power, syncMode, syncH, syncL, pktLen);
}

void cc1101FromItem(const CodeItem& item) {
    cc1101Configure(item.frequency, item.modulation, item.dataRate,
                    item.bandwidth, item.txPower, item.syncMode,
                    item.syncWordH, item.syncWordL, item.pktLen);
}

// ─────────────────────────────────────────────────────────────────────────
// Prepínanie RX / TX
// ─────────────────────────────────────────────────────────────────────────
void enterRxOOK() {
    rcRX.enableReceive(PIN_GDO0);
    rcRX.resetAvailable();
    rcTX.disableTransmit();
    ELECHOUSE_cc1101.SetRx();
}

void enterRxFSK() {
    rcRX.disableReceive();
    rcTX.disableTransmit();
    ELECHOUSE_cc1101.SetRx();
}

void enterTxOOK() {
    rcRX.disableReceive();
    rcTX.enableTransmit(PIN_GDO2);
    ELECHOUSE_cc1101.SetTx();
}

void enterTxFSK() {
    rcRX.disableReceive();
    rcTX.disableTransmit();
    ELECHOUSE_cc1101.SetTx();
}

// ─────────────────────────────────────────────────────────────────────────
// Vysielanie
// ─────────────────────────────────────────────────────────────────────────
void transmitItem(const CodeItem& item, int repeat = 1) {
    cc1101FromItem(item);
    delay(10);

    if (item.sigType == SIG_OOK) {
        enterTxOOK();
        delay(10);
        rcTX.setProtocol(item.rcProtocol);
        rcTX.setPulseLength(item.rcPulseLen);
        rcTX.setRepeatTransmit(5);
        for (int r = 0; r < repeat; r++) {
            rcTX.send(item.rcCode, item.rcBits);
            if (r < repeat - 1) delay(700);
        }
        Serial.printf("TX OOK: kód=%lu proto=%d puls=%dµs bits=%d (%dx)\n",
                      item.rcCode, item.rcProtocol, item.rcPulseLen, item.rcBits, repeat);
    } else {
        enterTxFSK();
        delay(10);
        for (int r = 0; r < repeat; r++) {
            ELECHOUSE_cc1101.SendData(const_cast<uint8_t*>(item.rawData), item.rawLen);
            if (r < repeat - 1) delay(500);
        }
        Serial.printf("TX FSK: %d bajtov (%dx)\n", item.rawLen, repeat);
    }
    delay(50);

    // Vrátiť do RX
    cc1101Configure(rxFrequency, rxModulation, rxDataRate, rxBandwidth,
                    rxTxPower, rxSyncMode, rxSyncH, rxSyncL, rxPktLen);
    if (rxModulation == MOD_OOK) enterRxOOK();
    else                          enterRxFSK();
}

// ─────────────────────────────────────────────────────────────────────────
// WebSocket broadcast
// ─────────────────────────────────────────────────────────────────────────
void wsBroadcast(const String& msg) {
    ws.textAll(msg);
}

// ─────────────────────────────────────────────────────────────────────────
// JSON pomôcky
// ─────────────────────────────────────────────────────────────────────────
String escapeJson(const char* s) {
    String out;
    for (int i = 0; s[i] && i < 32; i++) {
        char c = s[i];
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c >= 32) out += c;
    }
    return out;
}

String itemToJson(int idx) {
    const CodeItem& it = store[idx];
    String raw = "";
    for (int i = 0; i < it.rawLen; i++) {
        char h[3];
        sprintf(h, "%02X", it.rawData[i]);
        raw += h;
    }
    String j = "{";
    j += "\"id\":"         + String(idx)                    + ",";
    j += "\"name\":\""     + escapeJson(it.name)            + "\",";
    j += "\"frequency\":"  + String(it.frequency, 2)        + ",";
    j += "\"modulation\":" + String(it.modulation)          + ",";
    j += "\"dataRate\":"   + String(it.dataRate, 2)         + ",";
    j += "\"bandwidth\":"  + String(it.bandwidth, 1)        + ",";
    j += "\"txPower\":"    + String(it.txPower)              + ",";
    j += "\"syncMode\":"   + String(it.syncMode)             + ",";
    j += "\"syncWordH\":"  + String(it.syncWordH)            + ",";
    j += "\"syncWordL\":"  + String(it.syncWordL)            + ",";
    j += "\"pktLen\":"     + String(it.pktLen)               + ",";
    j += "\"sigType\":"    + String(it.sigType)              + ",";
    j += "\"rcCode\":"     + String(it.rcCode)               + ",";
    j += "\"rcProtocol\":" + String(it.rcProtocol)           + ",";
    j += "\"rcPulseLen\":" + String(it.rcPulseLen)           + ",";
    j += "\"rcBits\":"     + String(it.rcBits)               + ",";
    j += "\"rawHex\":\""   + raw                             + "\",";
    j += "\"rawLen\":"     + String(it.rawLen)               + ",";
    j += "\"rssi\":"       + String(it.lastRssi)             ;
    j += "}";
    return j;
}

String allItemsJson() {
    String j = "[";
    for (int i = 0; i < storeCount; i++) {
        if (i) j += ",";
        j += itemToJson(i);
    }
    j += "]";
    return j;
}

// ─────────────────────────────────────────────────────────────────────────
// HTML / UI
// ─────────────────────────────────────────────────────────────────────────
const char HTML[] PROGMEM = R"HTML(<!DOCTYPE html>
<html lang="sk">
<head>
<meta charset="UTF-8">
<meta name="viewport" content="width=device-width, initial-scale=1.0, maximum-scale=1.0">
<title>CC1101 RF Terminal</title>
<link rel="preconnect" href="https://fonts.googleapis.com">
<link href="https://fonts.googleapis.com/css2?family=Share+Tech+Mono&family=Rajdhani:wght@400;600;700&display=swap" rel="stylesheet">
<style>
:root {
  --bg:       #0a0d0f;
  --bg2:      #0f1419;
  --bg3:      #141c24;
  --border:   #1e3a4a;
  --amber:    #ffb300;
  --amber2:   #ff8f00;
  --cyan:     #00e5ff;
  --green:    #00e676;
  --red:      #ff1744;
  --blue:     #2979ff;
  --purple:   #d500f9;
  --text:     #cfd8dc;
  --dim:      #546e7a;
  --mono:     'Share Tech Mono', monospace;
  --sans:     'Rajdhani', sans-serif;
}
*, *::before, *::after { box-sizing: border-box; margin: 0; padding: 0; }
html { font-size: 15px; }
body {
  background: var(--bg);
  color: var(--text);
  font-family: var(--sans);
  min-height: 100vh;
  overflow-x: hidden;
}

/* Scanlines effect */
body::before {
  content: '';
  position: fixed; inset: 0;
  background: repeating-linear-gradient(0deg,
    transparent, transparent 2px,
    rgba(0,0,0,.05) 2px, rgba(0,0,0,.05) 4px);
  pointer-events: none; z-index: 9999;
}

/* ── Header ── */
.hdr {
  background: linear-gradient(135deg, #0d1b2a 0%, #0a2540 100%);
  border-bottom: 2px solid var(--amber);
  padding: 14px 20px;
  display: flex; align-items: center; gap: 14px;
  position: sticky; top: 0; z-index: 100;
  box-shadow: 0 4px 20px rgba(0,0,0,.5);
}
.hdr-icon { font-size: 28px; }
.hdr-title {
  font-family: var(--mono); font-size: 20px;
  color: var(--amber); letter-spacing: 2px;
  text-shadow: 0 0 12px rgba(255,179,0,.5);
}
.hdr-sub { font-size: 12px; color: var(--dim); letter-spacing: 1px; }
.hdr-rssi {
  margin-left: auto; font-family: var(--mono);
  font-size: 13px; color: var(--green);
  display: flex; align-items: center; gap: 8px;
}
.rssi-dot {
  width: 8px; height: 8px; border-radius: 50%;
  background: var(--green);
  box-shadow: 0 0 8px var(--green);
  animation: pulse 2s infinite;
}
@keyframes pulse { 0%,100%{opacity:1} 50%{opacity:.3} }

/* ── Layout ── */
.wrap { max-width: 1100px; margin: 0 auto; padding: 16px; }
.grid { display: grid; grid-template-columns: 1fr 1fr; gap: 14px; }
@media(max-width:700px){ .grid { grid-template-columns: 1fr; } }

/* ── Cards ── */
.card {
  background: var(--bg2);
  border: 1px solid var(--border);
  border-radius: 8px;
  overflow: hidden;
}
.card-full { grid-column: 1 / -1; }
.card-hdr {
  background: linear-gradient(90deg, #0d1b2a, transparent);
  border-bottom: 1px solid var(--border);
  padding: 10px 14px;
  display: flex; align-items: center; gap: 8px;
  font-weight: 700; font-size: 13px;
  text-transform: uppercase; letter-spacing: 1.5px;
  color: var(--amber);
}
.card-body { padding: 14px; }

/* ── Form controls ── */
label {
  display: block; font-size: 11px; color: var(--dim);
  text-transform: uppercase; letter-spacing: 1px;
  margin-bottom: 4px; margin-top: 10px;
}
label:first-child { margin-top: 0; }
input[type=text],input[type=number],select {
  width: 100%;
  background: var(--bg3);
  border: 1px solid var(--border);
  border-radius: 5px;
  color: var(--text);
  font-family: var(--mono);
  font-size: 14px;
  padding: 8px 10px;
  transition: border-color .2s;
  appearance: none;
}
input:focus, select:focus {
  outline: none;
  border-color: var(--amber);
  box-shadow: 0 0 0 2px rgba(255,179,0,.15);
}
select option { background: var(--bg3); }

.row { display: flex; gap: 8px; }
.row > * { flex: 1; }
.row > .narrow { flex: 0 0 90px; }

/* ── Buttons ── */
.btn {
  display: inline-flex; align-items: center; justify-content: center; gap: 6px;
  padding: 9px 14px;
  border: 1px solid transparent; border-radius: 5px;
  cursor: pointer; font-family: var(--sans);
  font-size: 13px; font-weight: 700;
  letter-spacing: .5px;
  text-transform: uppercase;
  transition: all .15s; white-space: nowrap;
}
.btn:active { transform: scale(.97); }
.btn-amber {
  background: rgba(255,179,0,.12); border-color: var(--amber);
  color: var(--amber);
}
.btn-amber:hover { background: rgba(255,179,0,.22); }
.btn-amber.active, .btn-amber.recording {
  background: var(--amber); color: #000;
  box-shadow: 0 0 12px rgba(255,179,0,.5);
  animation: glow-amber 1s infinite alternate;
}
@keyframes glow-amber { from{box-shadow:0 0 6px rgba(255,179,0,.4)} to{box-shadow:0 0 18px rgba(255,179,0,.8)} }
.btn-green  { background: rgba(0,230,118,.1); border-color: var(--green); color: var(--green); }
.btn-green:hover  { background: rgba(0,230,118,.2); }
.btn-red    { background: rgba(255,23,68,.1); border-color: var(--red); color: var(--red); }
.btn-red:hover    { background: rgba(255,23,68,.2); }
.btn-cyan   { background: rgba(0,229,255,.08); border-color: var(--cyan); color: var(--cyan); }
.btn-cyan:hover   { background: rgba(0,229,255,.16); }
.btn-blue   { background: rgba(41,121,255,.1); border-color: var(--blue); color: var(--blue); }
.btn-blue:hover   { background: rgba(41,121,255,.2); }
.btn-purple { background: rgba(213,0,249,.1); border-color: var(--purple); color: var(--purple); }
.btn-purple:hover { background: rgba(213,0,249,.2); }
.btn:disabled { opacity: .35; cursor: not-allowed; transform: none; }
.btns { display: flex; gap: 6px; flex-wrap: wrap; margin-top: 10px; }

/* ── Badge ── */
.badge {
  display: inline-block; padding: 2px 7px;
  border-radius: 3px; font-family: var(--mono); font-size: 11px;
  letter-spacing: .5px;
}
.badge-ook  { background: rgba(0,230,118,.15); color: var(--green); border: 1px solid rgba(0,230,118,.3); }
.badge-fsk  { background: rgba(0,229,255,.15); color: var(--cyan);  border: 1px solid rgba(0,229,255,.3); }
.badge-gfsk { background: rgba(41,121,255,.15);color: var(--blue);  border: 1px solid rgba(41,121,255,.3);}
.badge-4fsk { background: rgba(213,0,249,.15); color: var(--purple);border: 1px solid rgba(213,0,249,.3); }
.badge-msk  { background: rgba(255,23,68,.15); color: var(--red);   border: 1px solid rgba(255,23,68,.3);  }

/* ── Receive countdown ── */
.rx-bar-wrap {
  margin-top: 10px; height: 4px;
  background: var(--bg3); border-radius: 2px; overflow: hidden;
  display: none;
}
.rx-bar-fill {
  height: 100%; width: 100%;
  background: linear-gradient(90deg, var(--amber), var(--amber2));
  transform-origin: left;
  animation: none;
}
.rx-bar-wrap.active { display: block; }
.rx-bar-fill.running {
  animation: countdown linear 6s forwards;
}
@keyframes countdown { from{transform:scaleX(1)} to{transform:scaleX(0)} }

/* ── Notification toast ── */
#toast {
  position: fixed; bottom: 20px; left: 50%; transform: translateX(-50%) translateY(80px);
  background: var(--bg3); border-radius: 8px;
  padding: 12px 20px; font-size: 14px;
  border-left: 4px solid var(--green);
  box-shadow: 0 4px 20px rgba(0,0,0,.5);
  transition: transform .3s ease; z-index: 9998;
  max-width: 90vw; text-align: center;
}
#toast.show { transform: translateX(-50%) translateY(0); }
#toast.err  { border-color: var(--red); }
#toast.info { border-color: var(--cyan); }

/* ── Waveform canvas ── */
#waveCanvas {
  width: 100%; height: 70px; display: block;
  border-radius: 5px; background: #000;
  border: 1px solid var(--border);
  margin-top: 8px;
}

/* ── Signal list ── */
#sigList { max-height: 520px; overflow-y: auto; }
.sig-item {
  background: var(--bg3);
  border: 1px solid var(--border);
  border-radius: 6px; padding: 12px;
  margin-bottom: 8px;
  transition: border-color .2s;
}
.sig-item:hover { border-color: var(--amber); }
.sig-top { display: flex; align-items: flex-start; justify-content: space-between; gap: 8px; flex-wrap: wrap; }
.sig-name { font-weight: 700; font-size: 16px; color: #fff; }
.sig-meta {
  font-family: var(--mono); font-size: 11px;
  color: var(--dim); margin-top: 5px;
  line-height: 1.8;
}
.sig-meta span { color: var(--text); }
.sig-actions { display: flex; gap: 5px; flex-wrap: wrap; margin-top: 8px; }
.sig-actions .btn { padding: 6px 10px; font-size: 11px; }

/* ── Log ── */
#logEl {
  height: 160px; overflow-y: auto;
  background: #000; border-radius: 5px;
  border: 1px solid var(--border);
  padding: 8px 10px;
  font-family: var(--mono); font-size: 12px;
  line-height: 1.6;
}
.log-rx    { color: var(--green); }
.log-tx    { color: var(--cyan); }
.log-err   { color: var(--red); }
.log-info  { color: var(--amber); }
.log-sys   { color: var(--dim); }

/* ── Scrollbar ── */
::-webkit-scrollbar { width: 5px; height: 5px; }
::-webkit-scrollbar-track { background: var(--bg); }
::-webkit-scrollbar-thumb { background: var(--border); border-radius: 3px; }

/* ── Sections ── */
.section-sep { height: 1px; background: var(--border); margin: 14px 0; }
.mono { font-family: var(--mono); }
.val  { color: var(--amber); font-family: var(--mono); }
</style>
</head>
<body>

<div class="hdr">
  <span class="hdr-icon">📡</span>
  <div>
    <div class="hdr-title">CC1101 RF TERMINAL</div>
    <div class="hdr-sub">300–928 MHz · 2-FSK · GFSK · ASK/OOK · 4-FSK · MSK</div>
  </div>
  <div class="hdr-rssi">
    <span class="rssi-dot" id="rssiBlink"></span>
    <span id="rssiVal">– dBm</span>
    &nbsp;|&nbsp;
    <span id="memInfo">0/20</span>
  </div>
</div>

<div class="wrap">
<div class="grid">

<!-- ── RF Konfigurácia ── -->
<div class="card">
  <div class="card-hdr">⚙️ RF Konfigurácia</div>
  <div class="card-body">
    <label>Frekvencia (MHz)</label>
    <input type="number" id="cfgFreq" value="433.92" min="300" max="928" step="0.01">

    <label>Modulácia</label>
    <select id="cfgMod" onchange="onModChange()">
      <option value="2">ASK / OOK — diaľkové ovládače, zásuvky</option>
      <option value="0">2-FSK — senzory, alarmy</option>
      <option value="1">GFSK — BLE-like, FSK so Gaussom</option>
      <option value="4">4-FSK — 4-úrovňová FSK</option>
      <option value="7">MSK — Minimum Shift Keying</option>
    </select>

    <label>Dátová rýchlosť (kBaud)</label>
    <input type="number" id="cfgDrate" value="3.79" min="0.6" max="500" step="0.01">

    <label>Šírka pásma RX (kHz)</label>
    <select id="cfgBW">
      <option value="58">58 kHz — úzke pásmo</option>
      <option value="101.5">101.5 kHz</option>
      <option value="203">203 kHz</option>
      <option value="325">325.0 kHz</option>
      <option value="406.25">406 kHz</option>
      <option value="541.6">541.6 kHz</option>
      <option value="650">650.4 kHz</option>
      <option value="812.5" selected>812.5 kHz — OOK optimum</option>
    </select>

    <label>TX výkon (dBm)</label>
    <select id="cfgPwr">
      <option value="-30">–30 dBm</option>
      <option value="-20">–20 dBm</option>
      <option value="-15">–15 dBm</option>
      <option value="-10">–10 dBm</option>
      <option value="0">0 dBm</option>
      <option value="5">5 dBm</option>
      <option value="7">7 dBm</option>
      <option value="10">10 dBm</option>
      <option value="12" selected>12 dBm — maximum</option>
    </select>

    <div id="fskOptions">
      <label>Sync mód</label>
      <select id="cfgSyncMode">
        <option value="0">0 — žiadna synchronizácia</option>
        <option value="1">1 — 15/16 bitov</option>
        <option value="2" selected>2 — 16 bitov (odporúčané)</option>
        <option value="3">3 — 30/32 bitov</option>
      </select>

      <label>Sync slovo (hex, napr. D391)</label>
      <input type="text" id="cfgSync" value="D391" maxlength="4" placeholder="D391"
             pattern="[0-9A-Fa-f]{4}">

      <label>Dĺžka paketu (bajtov, 1–58)</label>
      <input type="number" id="cfgPktLen" value="10" min="1" max="58">
    </div>
  </div>
</div>

<!-- ── Zachytenie signálu ── -->
<div class="card">
  <div class="card-hdr">📥 Zachytiť signál</div>
  <div class="card-body">
    <label>Meno záznamu</label>
    <input type="text" id="rxName" placeholder="napr. Garáž, Senzor vonku" maxlength="31">

    <div class="rx-bar-wrap" id="rxBarWrap">
      <div class="rx-bar-fill" id="rxBarFill"></div>
    </div>
    <div id="rxStatusText" style="font-size:12px;color:var(--dim);margin-top:6px;min-height:18px;font-family:var(--mono)"></div>

    <div class="btns">
      <button class="btn btn-amber" id="rxBtn" onclick="startReceive()">▶ Spustiť zachytávanie</button>
    </div>

    <div class="section-sep"></div>
    <canvas id="waveCanvas"></canvas>

    <div class="section-sep"></div>
    <label>OOK Protokol (pre manuálne odosielanie)</label>
    <div class="row">
      <div>
        <label>RCSwitch protokol</label>
        <select id="ookProto">
          <option value="1">1 — tri-state (originál)</option>
          <option value="2">2 — typ B</option>
          <option value="3">3 — typ C (Intertechno)</option>
          <option value="4">4 — typ D (Brennenstuhl)</option>
          <option value="5">5 — typ E (IT)</option>
          <option value="6">6 — typ F</option>
          <option value="7">7</option>
          <option value="8">8</option>
          <option value="9">9</option>
          <option value="10">10</option>
          <option value="11">11</option>
          <option value="12">12</option>
        </select>
      </div>
      <div>
        <label>Dĺžka pulzu (µs)</label>
        <input type="number" id="ookPulse" value="350" min="50" max="5000">
      </div>
      <div class="narrow">
        <label>Bitov</label>
        <input type="number" id="ookBits" value="24" min="8" max="64">
      </div>
    </div>
  </div>
</div>

<!-- ── Manuálny OOK ── -->
<div class="card">
  <div class="card-hdr">✏️ Manuálny OOK kód</div>
  <div class="card-body">
    <label>Kód (číslo)</label>
    <input type="number" id="manCode" placeholder="napr. 5592371" min="1" max="4294967295">
    <label>Meno</label>
    <input type="text" id="manName" placeholder="Meno záznamu" maxlength="31">
    <div class="btns">
      <button class="btn btn-green" onclick="saveManual()">💾 Uložiť</button>
      <button class="btn btn-cyan" onclick="sendManualNow()">📤 Odoslať bez uloženia</button>
    </div>
  </div>
</div>

<!-- ── Manuálny FSK raw ── -->
<div class="card">
  <div class="card-hdr">🔧 Manuálny FSK paket (HEX)</div>
  <div class="card-body">
    <label>Raw HEX dáta (napr. AABBCCDD1122)</label>
    <input type="text" id="rawHex" placeholder="AABBCCDD..." maxlength="116"
           style="font-family:var(--mono);letter-spacing:1px">
    <label>Meno</label>
    <input type="text" id="rawName" placeholder="Meno záznamu" maxlength="31">
    <div class="btns">
      <button class="btn btn-green" onclick="saveRaw()">💾 Uložiť</button>
      <button class="btn btn-cyan" onclick="sendRawNow()">📤 Odoslať bez uloženia</button>
    </div>
  </div>
</div>

<!-- ── Uložené signály ── -->
<div class="card card-full">
  <div class="card-hdr">
    💾 Uložené signály
    <span id="slotBar" style="margin-left:auto;font-size:11px;color:var(--dim)"></span>
    <button class="btn btn-red" onclick="clearAll()"
            style="margin-left:12px;padding:4px 10px;font-size:11px">🗑 Vymazať všetky</button>
  </div>
  <div class="card-body">
    <div id="sigList">
      <div style="color:var(--dim);text-align:center;padding:30px;font-family:var(--mono)">
        Načítavam záznamy...
      </div>
    </div>
  </div>
</div>

<!-- ── Log ── -->
<div class="card card-full">
  <div class="card-hdr">
    📋 Systémový log
    <button class="btn btn-red" onclick="clearLog()"
            style="margin-left:auto;padding:4px 10px;font-size:11px">Vymazať</button>
  </div>
  <div class="card-body">
    <div id="logEl"></div>
  </div>
</div>

</div><!-- /grid -->
</div><!-- /wrap -->
<div id="toast"></div>

<script>
// ── State ──────────────────────────────────────────────────────────────────
let ws, rxTimerId, rssiTimerId;
let waveCtx, waveW, waveH;
let wavePoints = [];
let waveAnimId = null;
let isReceiving = false;

// ── WebSocket ──────────────────────────────────────────────────────────────
function initWS() {
  const url = 'ws://' + location.host + '/ws';
  ws = new WebSocket(url);
  ws.onopen  = () => sysLog('WS spojenie OK', 'sys');
  ws.onclose = () => { sysLog('WS odpojený', 'err'); setTimeout(initWS, 3000); };
  ws.onerror = () => {};
  ws.onmessage = e => {
    try { handleWS(JSON.parse(e.data)); } catch(ex) {}
  };
}

function handleWS(d) {
  if (d.type === 'signal_received') {
    stopRxUI();
    sysLog(`RX OOK: kód=${d.rcCode} proto=${d.rcProtocol} pulse=${d.rcPulseLen}µs ${d.rcBits}b RSSI=${d.rssi}dBm → "${d.name}"`, 'rx');
    triggerWave(true, d.rcBits);
    loadSignals();
    toast(`✅ Zachytené! Kód: ${d.rcCode}`, 'ok');
  } else if (d.type === 'fsk_received') {
    stopRxUI();
    sysLog(`RX FSK: ${d.rawLen}B RSSI=${d.rssi}dBm hex=${d.rawHex} → "${d.name}"`, 'rx');
    triggerWave(true, d.rawLen * 8);
    loadSignals();
    toast(`✅ FSK paket: ${d.rawLen} bajtov`, 'ok');
  } else if (d.type === 'signal_timeout') {
    stopRxUI();
    sysLog('RX: timeout — žiadny signál', 'err');
    toast('⚠️ Žiadny signál! Skús stlačiť ovládač.', 'err');
  } else if (d.type === 'tx_done') {
    sysLog(`TX: kód=${d.code} odoslaný (${d.repeat}×)`, 'tx');
    triggerWave(false);
    toast(`📤 Odoslané!`, 'ok');
  } else if (d.type === 'rssi') {
    updateRSSI(d.value);
  }
}

// ── RSSI polling ───────────────────────────────────────────────────────────
function pollRSSI() {
  fetch('/rssi').then(r => r.json())
    .then(d => updateRSSI(d.rssi))
    .catch(() => {});
}
function updateRSSI(v) {
  const el = document.getElementById('rssiVal');
  el.textContent = v + ' dBm';
  el.style.color = v > -70 ? 'var(--green)' : v > -90 ? 'var(--amber)' : 'var(--red)';
  const dot = document.getElementById('rssiBlink');
  dot.style.background = v > -70 ? 'var(--green)' : v > -90 ? 'var(--amber)' : 'var(--red)';
  dot.style.boxShadow  = `0 0 8px ${v > -70 ? 'var(--green)' : v > -90 ? 'var(--amber)' : 'var(--red)'}`;
}

// ── Modulation change ──────────────────────────────────────────────────────
function onModChange() {
  const mod = parseInt(document.getElementById('cfgMod').value);
  document.getElementById('fskOptions').style.display = mod === 2 ? 'none' : 'block';
}

// ── Receive ────────────────────────────────────────────────────────────────
function startReceive() {
  if (isReceiving) return;
  const name = document.getElementById('rxName').value.trim() || 'Signal';
  const mod  = parseInt(document.getElementById('cfgMod').value);
  const freq = parseFloat(document.getElementById('cfgFreq').value);
  const dr   = parseFloat(document.getElementById('cfgDrate').value);
  const bw   = parseFloat(document.getElementById('cfgBW').value);
  const pwr  = parseInt(document.getElementById('cfgPwr').value);
  const sm   = parseInt(document.getElementById('cfgSyncMode').value);
  const sync = document.getElementById('cfgSync').value || 'D391';
  const pl   = parseInt(document.getElementById('cfgPktLen').value) || 10;
  const op   = parseInt(document.getElementById('ookProto').value);
  const opu  = parseInt(document.getElementById('ookPulse').value);
  const ob   = parseInt(document.getElementById('ookBits').value);

  isReceiving = true;
  const btn = document.getElementById('rxBtn');
  btn.classList.add('recording');
  btn.textContent = '⏺ Zachytávam...';
  btn.disabled = true;

  const bar = document.getElementById('rxBarWrap');
  const fill = document.getElementById('rxBarFill');
  bar.classList.add('active');
  fill.classList.remove('running');
  void fill.offsetWidth; // reflow
  fill.classList.add('running');

  document.getElementById('rxStatusText').textContent = '⏳ Stlač tlačidlo na ovládači...';

  const body = `name=${encodeURIComponent(name)}&mod=${mod}&freq=${freq}&dr=${dr}&bw=${bw}&pwr=${pwr}&sm=${sm}&sync=${sync}&pktlen=${pl}&ookproto=${op}&ookpulse=${opu}&ookbits=${ob}`;
  fetch('/receive', { method: 'POST',
    headers: { 'Content-Type': 'application/x-www-form-urlencoded' },
    body: body
  }).catch(() => stopRxUI());

  rxTimerId = setTimeout(() => {
    if (isReceiving) stopRxUI();
  }, 6500);
}

function stopRxUI() {
  isReceiving = false;
  clearTimeout(rxTimerId);
  const btn = document.getElementById('rxBtn');
  btn.classList.remove('recording');
  btn.textContent = '▶ Spustiť zachytávanie';
  btn.disabled = false;
  const bar = document.getElementById('rxBarWrap');
  bar.classList.remove('active');
  document.getElementById('rxStatusText').textContent = '';
}

// ── Manual OOK save / send ────────────────────────────────────────────────
function buildOOKItem() {
  return {
    code:     parseInt(document.getElementById('manCode').value),
    name:     document.getElementById('manName').value.trim() || 'Manual',
    freq:     parseFloat(document.getElementById('cfgFreq').value),
    mod:      parseInt(document.getElementById('cfgMod').value),
    dr:       parseFloat(document.getElementById('cfgDrate').value),
    bw:       parseFloat(document.getElementById('cfgBW').value),
    pwr:      parseInt(document.getElementById('cfgPwr').value),
    proto:    parseInt(document.getElementById('ookProto').value),
    pulse:    parseInt(document.getElementById('ookPulse').value),
    bits:     parseInt(document.getElementById('ookBits').value),
  };
}

function saveManual() {
  const o = buildOOKItem();
  if (!o.code || o.code < 1) { toast('Neplatný kód!', 'err'); return; }
  const body = `code=${o.code}&name=${encodeURIComponent(o.name)}&freq=${o.freq}&mod=${o.mod}&dr=${o.dr}&bw=${o.bw}&pwr=${o.pwr}&proto=${o.proto}&pulse=${o.pulse}&bits=${o.bits}`;
  fetch('/saveManual', { method: 'POST',
    headers: {'Content-Type':'application/x-www-form-urlencoded'}, body })
    .then(r => r.text()).then(t => {
      if (t === 'OK') { toast('💾 Uložené!'); loadSignals(); }
      else toast('Chyba: ' + t, 'err');
    });
}

function sendManualNow() {
  const o = buildOOKItem();
  if (!o.code || o.code < 1) { toast('Neplatný kód!', 'err'); return; }
  const body = `code=${o.code}&freq=${o.freq}&mod=2&dr=${o.dr}&bw=${o.bw}&pwr=${o.pwr}&proto=${o.proto}&pulse=${o.pulse}&bits=${o.bits}&repeat=1`;
  fetch('/transmitRaw', { method: 'POST',
    headers: {'Content-Type':'application/x-www-form-urlencoded'}, body })
    .then(() => toast('📤 Odosielam...', 'info'));
}

// ── Manual FSK raw ────────────────────────────────────────────────────────
function buildFSKItem() {
  return {
    hex:  document.getElementById('rawHex').value.replace(/\s/g,'').toUpperCase(),
    name: document.getElementById('rawName').value.trim() || 'Raw FSK',
    freq: parseFloat(document.getElementById('cfgFreq').value),
    mod:  parseInt(document.getElementById('cfgMod').value),
    dr:   parseFloat(document.getElementById('cfgDrate').value),
    bw:   parseFloat(document.getElementById('cfgBW').value),
    pwr:  parseInt(document.getElementById('cfgPwr').value),
    sm:   parseInt(document.getElementById('cfgSyncMode').value),
    sync: document.getElementById('cfgSync').value || 'D391',
    pl:   parseInt(document.getElementById('cfgPktLen').value) || 10,
  };
}

function saveRaw() {
  const o = buildFSKItem();
  if (!o.hex || o.hex.length < 2) { toast('Zadaj hex dáta!', 'err'); return; }
  if (o.hex.length % 2 !== 0) { toast('Hex musí mať párny počet znakov!', 'err'); return; }
  const body = `hex=${o.hex}&name=${encodeURIComponent(o.name)}&freq=${o.freq}&mod=${o.mod}&dr=${o.dr}&bw=${o.bw}&pwr=${o.pwr}&sm=${o.sm}&sync=${o.sync}&pl=${o.pl}`;
  fetch('/saveRaw', { method: 'POST',
    headers: {'Content-Type':'application/x-www-form-urlencoded'}, body })
    .then(r => r.text()).then(t => {
      if (t === 'OK') { toast('💾 Uložené!'); loadSignals(); }
      else toast('Chyba: ' + t, 'err');
    });
}

function sendRawNow() {
  const o = buildFSKItem();
  if (!o.hex) { toast('Zadaj hex!', 'err'); return; }
  const body = `hex=${o.hex}&freq=${o.freq}&mod=${o.mod}&dr=${o.dr}&bw=${o.bw}&pwr=${o.pwr}&sm=${o.sm}&sync=${o.sync}&pl=${o.pl}&repeat=1`;
  fetch('/transmitRawHex', { method: 'POST',
    headers: {'Content-Type':'application/x-www-form-urlencoded'}, body })
    .then(() => toast('📤 Odosielam FSK...', 'info'));
}

// ── Signal list ────────────────────────────────────────────────────────────
function loadSignals() {
  fetch('/list').then(r => r.json()).then(arr => {
    const list = document.getElementById('sigList');
    document.getElementById('memInfo').textContent = arr.length + '/20';
    document.getElementById('slotBar').textContent = arr.length + ' / 20 slotov';
    if (arr.length === 0) {
      list.innerHTML = '<div style="color:var(--dim);text-align:center;padding:30px;font-family:var(--mono)">Žiadne záznamy</div>';
      return;
    }
    list.innerHTML = arr.map(s => {
      const modName = ['2-FSK','GFSK','ASK/OOK','?','4-FSK','?','?','MSK'][s.modulation] || '?';
      const badgeClass = s.modulation === 2 ? 'ook' : s.modulation === 1 ? 'gfsk' : s.modulation === 4 ? '4fsk' : s.modulation === 7 ? 'msk' : 'fsk';
      const detail = s.sigType === 0
        ? `kód: <span>${s.rcCode}</span> · proto: <span>${s.rcProtocol}</span> · ${s.rcPulseLen}µs · ${s.rcBits}b`
        : `raw: <span>${s.rawHex.substring(0,32)}${s.rawHex.length>32?'…':''}</span> · ${s.rawLen}B`;
      return `<div class="sig-item">
        <div class="sig-top">
          <div>
            <div class="sig-name">${s.name}</div>
            <div style="margin-top:4px">
              <span class="badge badge-${badgeClass}">${modName}</span>
              &nbsp;<span style="font-family:var(--mono);font-size:12px;color:var(--amber)">${s.frequency.toFixed(2)} MHz</span>
              &nbsp;<span style="font-family:var(--mono);font-size:11px;color:var(--dim)">RSSI ${s.rssi} dBm</span>
            </div>
          </div>
        </div>
        <div class="sig-meta">${detail}<br>
          DR: <span>${s.dataRate.toFixed(2)} kBd</span> · BW: <span>${s.bandwidth.toFixed(1)} kHz</span> · TX: <span>${s.txPower} dBm</span>
          ${s.sigType===1 ? ' · sync: <span>'+s.syncMode+'</span> · pkt: <span>'+s.pktLen+'B</span>' : ''}
        </div>
        <div class="sig-actions">
          <button class="btn btn-green" onclick="transmitId(${s.id},1)">📤 Odoslať</button>
          <button class="btn btn-amber" onclick="transmitId(${s.id},3)">📤 3×</button>
          <button class="btn btn-blue"  onclick="copyToForm(${s.id})">✏️ Kopírovať</button>
          <button class="btn btn-red"   onclick="deleteId(${s.id})">🗑</button>
        </div>
      </div>`;
    }).join('');
  });
}

function transmitId(id, repeat) {
  fetch('/transmit', { method: 'POST',
    headers: {'Content-Type':'application/x-www-form-urlencoded'},
    body: `id=${id}&repeat=${repeat}` })
    .then(r => r.text()).then(t => {
      if (t !== 'OK') toast('Chyba: ' + t, 'err');
    });
}

function copyToForm(id) {
  fetch('/list').then(r => r.json()).then(arr => {
    const s = arr.find(x => x.id === id);
    if (!s) return;
    document.getElementById('cfgFreq').value = s.frequency;
    document.getElementById('cfgMod').value  = s.modulation;
    document.getElementById('cfgDrate').value= s.dataRate;
    document.getElementById('cfgPwr').value  = s.txPower;
    document.getElementById('cfgSyncMode').value = s.syncMode;
    document.getElementById('cfgSync').value = ('0'+(s.syncWordH).toString(16)).slice(-2).toUpperCase() +
                                               ('0'+(s.syncWordL).toString(16)).slice(-2).toUpperCase();
    document.getElementById('cfgPktLen').value   = s.pktLen;
    onModChange();
    if (s.sigType === 0) {
      document.getElementById('manCode').value  = s.rcCode;
      document.getElementById('manName').value  = s.name;
      document.getElementById('ookProto').value = s.rcProtocol;
      document.getElementById('ookPulse').value = s.rcPulseLen;
      document.getElementById('ookBits').value  = s.rcBits;
    } else {
      document.getElementById('rawHex').value  = s.rawHex;
      document.getElementById('rawName').value = s.name;
    }
    toast('✏️ Skopírované do formulára', 'info');
  });
}

function deleteId(id) {
  if (!confirm('Vymazať záznam #' + id + '?')) return;
  fetch('/delete?id=' + id).then(() => loadSignals());
  sysLog('Záznam #' + id + ' vymazaný', 'info');
}

function clearAll() {
  if (!confirm('Vymazať VŠETKY záznamy?')) return;
  fetch('/clear').then(() => { loadSignals(); toast('Pamäť vymazaná', 'info'); });
}

// ── Waveform ──────────────────────────────────────────────────────────────
function initWave() {
  const c = document.getElementById('waveCanvas');
  const dpr = window.devicePixelRatio || 1;
  c.width  = c.offsetWidth * dpr;
  c.height = 70 * dpr;
  waveCtx = c.getContext('2d');
  waveCtx.scale(dpr, dpr);
  waveW = c.offsetWidth;
  waveH = 70;
  drawIdleWave();
}

function drawIdleWave() {
  if (!waveCtx) return;
  waveCtx.fillStyle = '#000';
  waveCtx.fillRect(0, 0, waveW, waveH);
  waveCtx.strokeStyle = 'rgba(80,120,80,.4)';
  waveCtx.lineWidth = 1;
  const mid = waveH / 2;
  waveCtx.beginPath();
  for (let x = 0; x < waveW; x += 4) {
    const y = mid + Math.sin(x * 0.1) * 2 + (Math.random() - 0.5) * 4;
    x === 0 ? waveCtx.moveTo(x, y) : waveCtx.lineTo(x, y);
  }
  waveCtx.stroke();
}

function triggerWave(isRx, bits) {
  if (!waveCtx) return;
  if (waveAnimId) { cancelAnimationFrame(waveAnimId); waveAnimId = null; }
  const segments = Math.min(bits || 24, 48);
  const color = isRx ? '#00e676' : '#00e5ff';
  const end = Date.now() + 800;
  function draw() {
    waveCtx.fillStyle = 'rgba(0,0,0,.2)';
    waveCtx.fillRect(0, 0, waveW, waveH);
    const mid = waveH / 2;
    waveCtx.strokeStyle = color;
    waveCtx.lineWidth = 2;
    waveCtx.shadowColor = color;
    waveCtx.shadowBlur = 6;
    waveCtx.beginPath();
    const sw = waveW / segments;
    let high = Math.random() > 0.5;
    for (let i = 0; i < segments; i++) {
      const x = i * sw;
      const nx = x + sw;
      if (i % Math.max(1, Math.floor(segments/8)) === 0) high = !high;
      const y = high ? mid - 18 : mid + 18;
      i === 0 ? waveCtx.moveTo(x, y) : waveCtx.lineTo(x, y);
      waveCtx.lineTo(nx, y);
    }
    waveCtx.stroke();
    waveCtx.shadowBlur = 0;
    if (Date.now() < end) waveAnimId = requestAnimationFrame(draw);
    else { waveAnimId = null; setTimeout(drawIdleWave, 300); }
  }
  draw();
}

// ── Toast ─────────────────────────────────────────────────────────────────
let toastTimer;
function toast(msg, type = 'ok') {
  const el = document.getElementById('toast');
  el.textContent = msg;
  el.className = 'show ' + (type === 'err' ? 'err' : type === 'info' ? 'info' : '');
  clearTimeout(toastTimer);
  toastTimer = setTimeout(() => el.className = '', 3500);
}

// ── Log ───────────────────────────────────────────────────────────────────
function sysLog(msg, cls = 'sys') {
  const el = document.getElementById('logEl');
  const t = new Date().toLocaleTimeString('sk');
  const d = document.createElement('div');
  d.className = 'log-' + cls;
  d.textContent = '[' + t + '] ' + msg;
  el.appendChild(d);
  el.scrollTop = el.scrollHeight;
  // max 200 riadkov
  while (el.children.length > 200) el.removeChild(el.firstChild);
}

function clearLog() {
  document.getElementById('logEl').innerHTML = '';
}

// ── Init ──────────────────────────────────────────────────────────────────
window.addEventListener('load', () => {
  onModChange();
  initWave();
  initWS();
  loadSignals();
  rssiTimerId = setInterval(pollRSSI, 3000);
  sysLog('CC1101 RF Terminal načítaný', 'info');
});
</script>
</body>
</html>)HTML";

// ─────────────────────────────────────────────────────────────────────────
// Pomocné: parsovanie hex stringu na bajty
// ─────────────────────────────────────────────────────────────────────────
uint8_t hexCharToByte(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return 0;
}

int hexToBytes(const char* hex, uint8_t* out, int maxLen) {
    int len = strlen(hex);
    if (len % 2 != 0) return -1;
    int n = len / 2;
    if (n > maxLen) n = maxLen;
    for (int i = 0; i < n; i++) {
        out[i] = (hexCharToByte(hex[i*2]) << 4) | hexCharToByte(hex[i*2+1]);
    }
    return n;
}

// ─────────────────────────────────────────────────────────────────────────
// WebSocket onEvent
// ─────────────────────────────────────────────────────────────────────────
void onWsEvent(AsyncWebSocket*, AsyncWebSocketClient* c,
               AwsEventType type, void*, uint8_t*, size_t) {
    if (type == WS_EVT_CONNECT)
        Serial.printf("WS #%u connected\n", c->id());
    else if (type == WS_EVT_DISCONNECT)
        Serial.printf("WS #%u disconnected\n", c->id());
}

// ─────────────────────────────────────────────────────────────────────────
// SETUP
// ─────────────────────────────────────────────────────────────────────────
void setup() {
    Serial.begin(115200);
    delay(300);
    Serial.println("\n╔══ CC1101 RF Terminal ══╗");
    Serial.printf("  CodeItem size = %d B (slot = %d B)\n",
                  sizeof(CodeItem), ITEM_SLOT_SIZE);

    // ── SPI ───────────────────────────────────────────────────────────────
    SPI.begin(PIN_SCK, PIN_MISO, PIN_MOSI, PIN_CS);

    // ── CC1101 ────────────────────────────────────────────────────────────
    ELECHOUSE_cc1101.setSpiPin(PIN_SCK, PIN_MISO, PIN_MOSI, PIN_CS);
    ELECHOUSE_cc1101.Init();
    if (!ELECHOUSE_cc1101.getCC1101()) {
        Serial.println("❌ CC1101 nenájdený! Skontroluj zapojenie SPI.");
        // Nespúšťame while(1) — necháme bežať web server pre diagnostiku
    } else {
        Serial.println("✅ CC1101 detekovaný");
    }

    // Predvolená konfigurácia: OOK 433.92 MHz
    cc1101Configure(rxFrequency, rxModulation, rxDataRate, rxBandwidth,
                    rxTxPower, rxSyncMode, rxSyncH, rxSyncL, rxPktLen);
    enterRxOOK();
    rcRX.setReceiveTolerance(60);

    // ── EEPROM ────────────────────────────────────────────────────────────
    EEPROM.begin(EEPROM_SIZE);
    eepromLoad();

    // ── WiFi AP ───────────────────────────────────────────────────────────
    WiFi.softAP(AP_SSID, AP_PASS);
    Serial.printf("📶 WiFi AP: '%s' pass='%s'\n", AP_SSID, AP_PASS);
    Serial.printf("🌐 IP: http://%s\n", WiFi.softAPIP().toString().c_str());

    // ──────────────────────────────────────────────────────────────────────
    // HTTP Routes
    // ──────────────────────────────────────────────────────────────────────
    server.on("/", HTTP_GET, [](AsyncWebServerRequest* req) {
        req->send_P(200, "text/html", HTML);
    });

    // ── List ──────────────────────────────────────────────────────────────
    server.on("/list", HTTP_GET, [](AsyncWebServerRequest* req) {
        String j = "[";
        for (int i = 0; i < storeCount; i++) {
            if (i) j += ",";
            j += itemToJson(i);
        }
        j += "]";
        AsyncWebServerResponse* r = req->beginResponse(200, "application/json", j);
        r->addHeader("Cache-Control", "no-cache");
        req->send(r);
    });

    // ── RSSI ──────────────────────────────────────────────────────────────
    server.on("/rssi", HTTP_GET, [](AsyncWebServerRequest* req) {
        int rssi = (int)ELECHOUSE_cc1101.getRssi();
        req->send(200, "application/json",
                  "{\"rssi\":" + String(rssi) + "}");
    });

    // ── Receive ───────────────────────────────────────────────────────────
    server.on("/receive", HTTP_POST, [](AsyncWebServerRequest* req) {
        // Načítanie parametrov
        auto gp = [&](const char* name, const char* def) -> String {
            return req->hasParam(name, true) ? req->getParam(name, true)->value() : def;
        };
        rxPendingName = gp("name", "Signal");
        rxModulation  = (uint8_t)gp("mod", "2").toInt();
        rxFrequency   = gp("freq", "433.92").toFloat();
        rxDataRate    = gp("dr",   "3.79").toFloat();
        rxBandwidth   = gp("bw",   "812.5").toFloat();
        rxTxPower     = (int8_t)gp("pwr",  "12").toInt();
        rxSyncMode    = (uint8_t)gp("sm",  "2").toInt();
        rxPktLen      = (uint8_t)gp("pktlen", "10").toInt();

        // Sync word
        String sw = gp("sync", "D391");
        while (sw.length() < 4) sw = "0" + sw;
        rxSyncH = strtoul(sw.substring(0, 2).c_str(), nullptr, 16);
        rxSyncL = strtoul(sw.substring(2, 4).c_str(), nullptr, 16);

        // OOK špecifické
        // Uložíme do globálov pre loop()
        // (reuse rxModulation ako SIG_OOK / SIG_FSK selector)

        // Prekonfigurovať CC1101 pre zadané parametre
        cc1101Configure(rxFrequency, rxModulation, rxDataRate, rxBandwidth,
                        rxTxPower, rxSyncMode, rxSyncH, rxSyncL, rxPktLen);

        if (rxModulation == MOD_OOK) {
            enterRxOOK();
            rcRX.resetAvailable();
        } else {
            enterRxFSK();
        }

        rxActive   = true;
        rxStartMs  = millis();

        // Parametre OOK uložíme do "zásobníka" pre loop
        // (ako globálne premenné)

        req->send(200, "text/plain", "OK");
        Serial.printf("▶ Zachytávanie: mod=%d freq=%.2f dr=%.2f bw=%.1f\n",
                      rxModulation, rxFrequency, rxDataRate, rxBandwidth);
    });

    // ── Transmit by ID ────────────────────────────────────────────────────
    server.on("/transmit", HTTP_POST, [](AsyncWebServerRequest* req) {
        if (!req->hasParam("id", true)) {
            req->send(400, "text/plain", "Chýba id");
            return;
        }
        int id     = req->getParam("id",     true)->value().toInt();
        int repeat = req->hasParam("repeat", true)
                     ? req->getParam("repeat", true)->value().toInt() : 1;
        if (id < 0 || id >= storeCount) {
            req->send(404, "text/plain", "Záznam nenájdený");
            return;
        }
        // Odosielanie v tasku aby neblokoval HTTP
        struct TxP { int id; int rep; };
        TxP* p = new TxP{id, repeat};
        xTaskCreate([](void* a) {
            TxP* pp = (TxP*)a;
            transmitItem(store[pp->id], pp->rep);
            String msg = "{\"type\":\"tx_done\",\"code\":"
                       + String(store[pp->id].sigType == 0
                                ? store[pp->id].rcCode : 0)
                       + ",\"repeat\":" + String(pp->rep) + "}";
            wsBroadcast(msg);
            delete pp;
            vTaskDelete(NULL);
        }, "tx", 4096, p, 2, NULL);
        req->send(200, "text/plain", "OK");
    });

    // ── Transmit raw OOK (bez uloženia) ───────────────────────────────────
    server.on("/transmitRaw", HTTP_POST, [](AsyncWebServerRequest* req) {
        auto gp = [&](const char* n, const char* d) -> String {
            return req->hasParam(n,true) ? req->getParam(n,true)->value() : d;
        };
        CodeItem tmp;
        memset(&tmp, 0, sizeof(tmp));
        strncpy(tmp.name, "Temp TX", 31);
        tmp.rcCode       = gp("code",   "0").toInt();
        tmp.frequency    = gp("freq",  "433.92").toFloat();
        tmp.modulation   = MOD_OOK;
        tmp.dataRate     = gp("dr",    "3.79").toFloat();
        tmp.bandwidth    = gp("bw",    "812.5").toFloat();
        tmp.txPower      = (int8_t)gp("pwr",   "12").toInt();
        tmp.rcProtocol   = (uint8_t)gp("proto", "1").toInt();
        tmp.rcPulseLen   = (uint16_t)gp("pulse","350").toInt();
        tmp.rcBits       = (uint8_t)gp("bits",  "24").toInt();
        tmp.syncMode     = 2;
        tmp.syncWordH    = 0xD3; tmp.syncWordL = 0x91;
        tmp.pktLen       = 10;
        tmp.sigType      = SIG_OOK;
        int rep = gp("repeat", "1").toInt();

        CodeItem* heap = new CodeItem(tmp);
        xTaskCreate([](void* a) {
            CodeItem* item = (CodeItem*)a;
            transmitItem(*item, 1);
            wsBroadcast("{\"type\":\"tx_done\",\"code\":" + String(item->rcCode) + ",\"repeat\":1}");
            delete item;
            vTaskDelete(NULL);
        }, "txr", 4096, heap, 2, NULL);
        req->send(200, "text/plain", "OK");
    });

    // ── Transmit raw FSK hex (bez uloženia) ───────────────────────────────
    server.on("/transmitRawHex", HTTP_POST, [](AsyncWebServerRequest* req) {
        auto gp = [&](const char* n, const char* d) -> String {
            return req->hasParam(n,true) ? req->getParam(n,true)->value() : d;
        };
        String hex = gp("hex", "");
        if (hex.length() < 2) { req->send(400, "text/plain", "Chýba hex"); return; }

        CodeItem tmp;
        memset(&tmp, 0, sizeof(tmp));
        strncpy(tmp.name, "Temp TX", 31);
        tmp.frequency    = gp("freq", "433.92").toFloat();
        tmp.modulation   = (uint8_t)gp("mod",  "0").toInt();
        tmp.dataRate     = gp("dr",   "3.79").toFloat();
        tmp.bandwidth    = gp("bw",   "812.5").toFloat();
        tmp.txPower      = (int8_t)gp("pwr",   "12").toInt();
        tmp.syncMode     = (uint8_t)gp("sm",   "2").toInt();
        String sw = gp("sync", "D391");
        while (sw.length() < 4) sw = "0" + sw;
        tmp.syncWordH    = strtoul(sw.substring(0,2).c_str(), nullptr, 16);
        tmp.syncWordL    = strtoul(sw.substring(2,4).c_str(), nullptr, 16);
        tmp.pktLen       = (uint8_t)gp("pl",   "10").toInt();
        tmp.sigType      = SIG_FSK;
        tmp.rawLen       = hexToBytes(hex.c_str(), tmp.rawData, RAW_DATA_MAX);

        CodeItem* heap = new CodeItem(tmp);
        xTaskCreate([](void* a) {
            CodeItem* item = (CodeItem*)a;
            transmitItem(*item, 1);
            wsBroadcast("{\"type\":\"tx_done\",\"code\":0,\"repeat\":1}");
            delete item;
            vTaskDelete(NULL);
        }, "txfsk", 4096, heap, 2, NULL);
        req->send(200, "text/plain", "OK");
    });

    // ── Save manual OOK ───────────────────────────────────────────────────
    server.on("/saveManual", HTTP_POST, [](AsyncWebServerRequest* req) {
        auto gp = [&](const char* n, const char* d) -> String {
            return req->hasParam(n,true) ? req->getParam(n,true)->value() : d;
        };
        uint32_t code = gp("code", "0").toInt();
        if (code < 1) { req->send(400, "text/plain", "Neplatný kód"); return; }

        CodeItem item;
        memset(&item, 0, sizeof(item));
        strncpy(item.name, gp("name", "Manual").c_str(), 31);
        item.frequency   = gp("freq", "433.92").toFloat();
        item.modulation  = MOD_OOK;
        item.dataRate    = gp("dr",   "3.79").toFloat();
        item.bandwidth   = gp("bw",   "812.5").toFloat();
        item.txPower     = (int8_t)gp("pwr",   "12").toInt();
        item.syncMode    = 2;
        item.syncWordH   = 0xD3; item.syncWordL = 0x91;
        item.pktLen      = 10;
        item.sigType     = SIG_OOK;
        item.rcCode      = code;
        item.rcProtocol  = (uint8_t)gp("proto","1").toInt();
        item.rcPulseLen  = (uint16_t)gp("pulse","350").toInt();
        item.rcBits      = (uint8_t)gp("bits", "24").toInt();
        item.lastRssi    = -99;

        if (!eepromSave(item)) { req->send(503, "text/plain", "Pamäť plná"); return; }
        req->send(200, "text/plain", "OK");
    });

    // ── Save raw FSK ──────────────────────────────────────────────────────
    server.on("/saveRaw", HTTP_POST, [](AsyncWebServerRequest* req) {
        auto gp = [&](const char* n, const char* d) -> String {
            return req->hasParam(n,true) ? req->getParam(n,true)->value() : d;
        };
        String hex = gp("hex", "");
        if (hex.length() < 2) { req->send(400, "text/plain", "Chýba hex"); return; }

        CodeItem item;
        memset(&item, 0, sizeof(item));
        strncpy(item.name, gp("name", "Raw FSK").c_str(), 31);
        item.frequency   = gp("freq", "433.92").toFloat();
        item.modulation  = (uint8_t)gp("mod", "0").toInt();
        item.dataRate    = gp("dr",   "3.79").toFloat();
        item.bandwidth   = gp("bw",   "812.5").toFloat();
        item.txPower     = (int8_t)gp("pwr",  "12").toInt();
        item.syncMode    = (uint8_t)gp("sm",  "2").toInt();
        String sw = gp("sync", "D391");
        while (sw.length() < 4) sw = "0" + sw;
        item.syncWordH   = strtoul(sw.substring(0,2).c_str(), nullptr, 16);
        item.syncWordL   = strtoul(sw.substring(2,4).c_str(), nullptr, 16);
        item.pktLen      = (uint8_t)gp("pl",  "10").toInt();
        item.sigType     = SIG_FSK;
        int n = hexToBytes(hex.c_str(), item.rawData, RAW_DATA_MAX);
        if (n < 0) { req->send(400, "text/plain", "Neplatný hex"); return; }
        item.rawLen      = n;
        item.lastRssi    = -99;

        if (!eepromSave(item)) { req->send(503, "text/plain", "Pamäť plná"); return; }
        req->send(200, "text/plain", "OK");
    });

    // ── Delete ────────────────────────────────────────────────────────────
    server.on("/delete", HTTP_GET, [](AsyncWebServerRequest* req) {
        if (!req->hasParam("id")) { req->send(400, "text/plain", "Chýba id"); return; }
        int id = req->getParam("id")->value().toInt();
        eepromDelete(id);
        req->send(200, "text/plain", "OK");
    });

    // ── Clear all ─────────────────────────────────────────────────────────
    server.on("/clear", HTTP_GET, [](AsyncWebServerRequest* req) {
        eepromClear();
        req->send(200, "text/plain", "OK");
    });

    ws.onEvent(onWsEvent);
    server.addHandler(&ws);
    server.begin();

    Serial.println("╚══ Server: http://192.168.4.1 ══╝\n");
}

// ─────────────────────────────────────────────────────────────────────────
// Globálne pre OOK parametre pri zachytávaní
// (plnené z HTTP /receive handlera)
// ─────────────────────────────────────────────────────────────────────────
// Tieto premenné sa naplnia v /receive handleri a použijú v loop():
static uint8_t  gRxOokProto = 1;
static uint16_t gRxOokPulse = 350;
static uint8_t  gRxOokBits  = 24;

// ─────────────────────────────────────────────────────────────────────────
// LOOP
// ─────────────────────────────────────────────────────────────────────────
void loop() {
    // ── Aktívne zachytávanie ──────────────────────────────────────────────
    if (rxActive) {
        bool gotSignal = false;

        // OOK: RCSwitch
        if (rxModulation == MOD_OOK) {
            if (rcRX.available()) {
                unsigned long code     = rcRX.getReceivedValue();
                unsigned int  bits     = rcRX.getReceivedBitlength();
                unsigned int  proto    = rcRX.getReceivedProtocol();
                unsigned int  pulse    = rcRX.getReceivedDelay();
                int8_t        rssi     = (int8_t)ELECHOUSE_cc1101.getRssi();

                if (code != 0) {
                    rxActive = false;
                    gotSignal = true;
                    rcRX.resetAvailable();

                    CodeItem item;
                    memset(&item, 0, sizeof(item));
                    strncpy(item.name, rxPendingName.c_str(), 31);
                    item.frequency   = rxFrequency;
                    item.modulation  = MOD_OOK;
                    item.dataRate    = rxDataRate;
                    item.bandwidth   = rxBandwidth;
                    item.txPower     = rxTxPower;
                    item.syncMode    = rxSyncMode;
                    item.syncWordH   = rxSyncH;
                    item.syncWordL   = rxSyncL;
                    item.pktLen      = rxPktLen;
                    item.sigType     = SIG_OOK;
                    item.rcCode      = code;
                    item.rcProtocol  = proto;
                    item.rcPulseLen  = pulse;
                    item.rcBits      = bits;
                    item.lastRssi    = rssi;

                    eepromSave(item);

                    String msg = "{\"type\":\"signal_received\""
                                 ",\"name\":\"" + escapeJson(item.name) + "\""
                                 ",\"rcCode\":"    + String(code)  +
                                 ",\"rcProtocol\":" + String(proto) +
                                 ",\"rcPulseLen\":" + String(pulse) +
                                 ",\"rcBits\":"     + String(bits)  +
                                 ",\"rssi\":"       + String(rssi)  +
                                 "}";
                    wsBroadcast(msg);
                    Serial.printf("✅ OOK: %lu (proto %u, %uµs, %ub, RSSI %ddBm)\n",
                                  code, proto, pulse, bits, rssi);
                }
            }
        }

        // FSK / GFSK / MSK / 4-FSK: packet mode
        else {
            if (ELECHOUSE_cc1101.CheckReceiveFlag()) {
                uint8_t buf[64];
                uint8_t len = ELECHOUSE_cc1101.ReceiveData(buf);
                int8_t  rssi = (int8_t)ELECHOUSE_cc1101.getRssi();
                int8_t  lqi  = (int8_t)ELECHOUSE_cc1101.getLqi();

                if (len > 0 && len <= RAW_DATA_MAX) {
                    rxActive = false;
                    gotSignal = true;

                    CodeItem item;
                    memset(&item, 0, sizeof(item));
                    strncpy(item.name, rxPendingName.c_str(), 31);
                    item.frequency   = rxFrequency;
                    item.modulation  = rxModulation;
                    item.dataRate    = rxDataRate;
                    item.bandwidth   = rxBandwidth;
                    item.txPower     = rxTxPower;
                    item.syncMode    = rxSyncMode;
                    item.syncWordH   = rxSyncH;
                    item.syncWordL   = rxSyncL;
                    item.pktLen      = rxPktLen;
                    item.sigType     = SIG_FSK;
                    memcpy(item.rawData, buf, len);
                    item.rawLen      = len;
                    item.lastRssi    = rssi;

                    eepromSave(item);

                    // Hex string pre WS
                    String rawHex = "";
                    for (int i = 0; i < len; i++) {
                        char h[3]; sprintf(h, "%02X", buf[i]); rawHex += h;
                    }

                    String msg = "{\"type\":\"fsk_received\""
                                 ",\"name\":\""  + escapeJson(item.name) + "\""
                                 ",\"rawHex\":\"" + rawHex + "\""
                                 ",\"rawLen\":"   + String(len)  +
                                 ",\"rssi\":"     + String(rssi) +
                                 ",\"lqi\":"      + String(lqi)  +
                                 "}";
                    wsBroadcast(msg);
                    Serial.printf("✅ FSK: %dB RSSI=%ddBm LQI=%d hex=%s\n",
                                  len, rssi, lqi, rawHex.c_str());

                    ELECHOUSE_cc1101.SetRx();  // späť do RX
                }
            }
        }

        // Timeout
        if (!gotSignal && rxActive && (millis() - rxStartMs > RECEIVE_TIMEOUT)) {
            rxActive = false;
            wsBroadcast("{\"type\":\"signal_timeout\"}");
            Serial.println("❌ Timeout — žiadny signál");
            // Vrátiť do predvoleného stavu
            cc1101Configure(433.92f, MOD_OOK, 3.79f, 812.5f, 12,
                            2, 0xD3, 0x91, 10);
            enterRxOOK();
        }
    }

    ws.cleanupClients();
    delay(1);
}
