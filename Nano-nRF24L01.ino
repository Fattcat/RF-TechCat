// ============================================================================
// Zapojenie pinov (Arduino Nano + nRF24L01 + SD modul + 2 tlacidla):
//
// nRF24L01 (POZOR: VCC len 3.3V! Pridaj 10 uF kondenzator medzi VCC a GND)
//   VCC   -> 3.3V (externy regulator / adapter, nie 5V)
//   GND   -> GND
//   CE    -> D9
//   CSN   -> D10 (SPI SS pre nRF24L01)
//   SCK   -> D13 (zdielane SPI SCK)
//   MOSI  -> D11 (zdielane SPI MOSI)
//   MISO  -> D12 (zdielane SPI MISO)
//   IRQ   -> nepripojene
//
// SD Card modul (zdielane SPI, vlastny CS pin; pouzi 3.3V/level-shifted modul)
//   CS    -> D4
//   SCK   -> D13
//   MOSI  -> D11
//   MISO  -> D12
//   VCC   -> 5V (ak ma modul regulator) alebo 3.3V (podla modulu)
//   GND   -> GND
//
// Tlacitka (aktivne v LOW; v kode je INPUT_PULLUP, 10k externy pull-up na 5V je OK)
//   BTN_RX (Scan / Kalibracia / Dlhy stisk = FOCUS) -> D2 --- [tlacidlo] --- GND
//   BTN_TX (Replay / Dlhy stisk = dalsi slot)       -> D3 --- [tlacidlo] --- GND
// ============================================================================

#include <SPI.h>
#include <SD.h>
#include <string.h>

constexpr uint8_t PIN_CE    = 9;
constexpr uint8_t PIN_CSN   = 10;
constexpr uint8_t PIN_SD_CS = 4;
constexpr uint8_t BTN_RX    = 2;
constexpr uint8_t BTN_TX    = 3;

// nRF24L01 registre
constexpr uint8_t REG_CONFIG     = 0x00;
constexpr uint8_t REG_EN_AA      = 0x01;
constexpr uint8_t REG_EN_RXADDR  = 0x02;
constexpr uint8_t REG_SETUP_AW   = 0x03;
constexpr uint8_t REG_SETUP_RETR = 0x04;
constexpr uint8_t REG_RF_CH      = 0x05;
constexpr uint8_t REG_RF_SETUP   = 0x06;
constexpr uint8_t REG_STATUS     = 0x07;
constexpr uint8_t REG_RPD        = 0x09;
constexpr uint8_t REG_RX_ADDR_P0 = 0x0A;
constexpr uint8_t REG_TX_ADDR    = 0x10;
constexpr uint8_t REG_RX_PW_P0   = 0x11;

// SPI prikazy
constexpr uint8_t CMD_R_REGISTER   = 0x00;
constexpr uint8_t CMD_W_REGISTER   = 0x20;
constexpr uint8_t CMD_R_RX_PAYLOAD = 0x61;
constexpr uint8_t CMD_W_TX_PAYLOAD = 0xA0;
constexpr uint8_t CMD_FLUSH_TX     = 0xE1;
constexpr uint8_t CMD_FLUSH_RX     = 0xE2;

enum RateIdx : uint8_t { RATE_250K = 0, RATE_1M = 1, RATE_2M = 2 };
constexpr uint8_t RF_SETUP_VALS[3] = { 0x26, 0x06, 0x0E }; // 0 dBm + 250k / 1M / 2M
constexpr uint8_t PAYLOAD_SIZES[4] = { 4, 8, 16, 32 };

struct CaptureSlot {
  bool used = false;
  uint8_t ch = 40;
  uint8_t rate = RATE_1M;
  uint8_t len = 8;
  uint16_t hits = 0;
  uint8_t data[32];
};

constexpr uint8_t MAX_SLOTS = 6;
CaptureSlot slots[MAX_SLOTS];
int8_t activeSlot = -1;

uint8_t noiseHits[126];
uint8_t scanRounds = 5;
bool focusMode = false;
uint8_t focusCenter = 40;
uint8_t currentRate = RATE_1M;
uint8_t payloadIdx = 1; // 8 B
bool autoRotateProfiles = true;

bool sdAvailable = false;
bool sdPromptPending = false;
uint32_t sdPromptStartMs = 0;
uint32_t txSuccessCount = 0;
uint32_t txFailCount = 0;

inline void sdDeselect()  { digitalWrite(PIN_SD_CS, HIGH); }
inline void nrfCsIdle()   { digitalWrite(PIN_CSN, HIGH); }
inline void nrfCsActive() { sdDeselect(); digitalWrite(PIN_CSN, LOW); }
inline void ceLow()       { digitalWrite(PIN_CE, LOW); }
inline void ceHigh()      { digitalWrite(PIN_CE, HIGH); }

const __FlashStringHelper* rateName(uint8_t r) {
  switch (r) {
    case RATE_250K: return F("250kbps");
    case RATE_1M:   return F("1Mbps");
    case RATE_2M:   return F("2Mbps");
    default:        return F("?");
  }
}

uint8_t readReg(uint8_t reg) {
  nrfCsActive();
  SPI.transfer(CMD_R_REGISTER | (reg & 0x1F));
  uint8_t v = SPI.transfer(0xFF);
  nrfCsIdle();
  return v;
}

void writeReg(uint8_t reg, uint8_t val) {
  nrfCsActive();
  SPI.transfer(CMD_W_REGISTER | (reg & 0x1F));
  SPI.transfer(val);
  nrfCsIdle();
}

void writeRegBuf(uint8_t reg, const uint8_t* buf, uint8_t len) {
  nrfCsActive();
  SPI.transfer(CMD_W_REGISTER | (reg & 0x1F));
  for (uint8_t i = 0; i < len; i++) SPI.transfer(buf[i]);
  nrfCsIdle();
}

void flushRx() { nrfCsActive(); SPI.transfer(CMD_FLUSH_RX); nrfCsIdle(); }
void flushTx() { nrfCsActive(); SPI.transfer(CMD_FLUSH_TX); nrfCsIdle(); }

bool nrfHealthy() {
  uint8_t cfg = readReg(REG_CONFIG);
  return (cfg != 0x00 && cfg != 0xFF);
}

void applyProfile(uint8_t rate, uint8_t pLen) {
  currentRate = rate % 3;
  writeReg(REG_RF_SETUP, RF_SETUP_VALS[currentRate]);
  writeReg(REG_RX_PW_P0, pLen);
}

void nrfInitBase() {
  ceLow();
  nrfCsIdle();
  delay(5);
  writeReg(REG_EN_AA, 0x00);
  writeReg(REG_EN_RXADDR, 0x01);
  writeReg(REG_SETUP_AW, 0x01);   // 3-B adresa pre sirsi zachyt
  writeReg(REG_SETUP_RETR, 0x00);
  const uint8_t addr[3] = {0xAA, 0x55, 0x00};
  writeRegBuf(REG_RX_ADDR_P0, addr, 3);
  writeRegBuf(REG_TX_ADDR, addr, 3);
  applyProfile(currentRate, PAYLOAD_SIZES[payloadIdx]);
  flushRx();
  flushTx();
  writeReg(REG_STATUS, 0x70);
}

void setRxMode(uint8_t ch) {
  ceLow();
  writeReg(REG_RF_CH, ch);
  flushRx();
  writeReg(REG_STATUS, 0x70);
  writeReg(REG_CONFIG, 0x0B); // PWR_UP=1, PRIM_RX=1, CRC off
  ceHigh();
  delayMicroseconds(150);
}

bool sendPacketVerified(uint8_t ch, uint8_t rate, const uint8_t* data, uint8_t len) {
  ceLow();
  applyProfile(rate, len);
  writeReg(REG_RF_CH, ch);
  flushTx();
  writeReg(REG_STATUS, 0x70);
  writeReg(REG_CONFIG, 0x0A); // PWR_UP=1, PRIM_RX=0

  nrfCsActive();
  SPI.transfer(CMD_W_TX_PAYLOAD);
  for (uint8_t i = 0; i < len; i++) SPI.transfer(data[i]);
  nrfCsIdle();

  ceHigh();
  delayMicroseconds(20);
  ceLow();

  uint32_t t0 = micros();
  while ((readReg(REG_STATUS) & 0x20) == 0) {
    if (micros() - t0 > 5000) {
      txFailCount++;
      return false;
    }
  }
  writeReg(REG_STATUS, 0x70);
  txSuccessCount++;
  return true;
}

int8_t storeCapture(uint8_t ch, uint8_t rate, uint8_t len, const uint8_t* buf) {
  for (uint8_t i = 0; i < MAX_SLOTS; i++) {
    if (slots[i].used && slots[i].ch == ch && slots[i].rate == rate &&
        slots[i].len == len && memcmp(slots[i].data, buf, len) == 0) {
      slots[i].hits++;
      activeSlot = i;
      return i;
    }
  }
  int8_t target = -1;
  for (uint8_t i = 0; i < MAX_SLOTS; i++) {
    if (!slots[i].used) { target = i; break; }
  }
  if (target < 0) {
    uint16_t minHits = 0xFFFF;
    target = 0;
    for (uint8_t i = 0; i < MAX_SLOTS; i++) {
      if (i != activeSlot && slots[i].hits < minHits) {
        minHits = slots[i].hits;
        target = i;
      }
    }
  }
  slots[target].used = true;
  slots[target].ch = ch;
  slots[target].rate = rate;
  slots[target].len = len;
  slots[target].hits = 1;
  memcpy(slots[target].data, buf, len);
  activeSlot = target;
  return target;
}

void printHexLine(const uint8_t* buf, uint8_t len) {
  for (uint8_t j = 0; j < len; j++) {
    if (buf[j] < 16) Serial.print('0');
    Serial.print(buf[j], HEX);
    if (j + 1 < len) Serial.print(' ');
  }
}

void printSlots() {
  Serial.println(F("\n=== ZACHYTENE SLOTY ==="));
  bool any = false;
  for (uint8_t i = 0; i < MAX_SLOTS; i++) {
    if (!slots[i].used) continue;
    any = true;
    Serial.print(i == activeSlot ? F("* [") : F("  ["));
    Serial.print(i); Serial.print(F("] "));
    Serial.print(2400 + slots[i].ch); Serial.print(F("MHz (ch")); Serial.print(slots[i].ch);
    Serial.print(F(") ")); Serial.print(rateName(slots[i].rate));
    Serial.print(F(" len=")); Serial.print(slots[i].len);
    Serial.print(F(" hits=")); Serial.print(slots[i].hits);
    Serial.print(F(" | "));
    printHexLine(slots[i].data, slots[i].len);
    Serial.println();
  }
  if (!any) Serial.println(F("  (prazdne)"));
}

void printSpectrumBar() {
  Serial.println(F("\n=== SPEKTRUM (2400..2483 MHz, sumovy bar) ==="));
  for (uint8_t ch = 0; ch <= 83; ch += 2) {
    if (ch < 10) Serial.print('0');
    Serial.print(ch); Serial.print(F(": "));
    uint8_t v = noiseHits[ch];
    uint8_t bars = (v > 12) ? 12 : v;
    for (uint8_t b = 0; b < bars; b++) Serial.print('#');
    if (focusMode && abs((int)ch - (int)focusCenter) <= 4) Serial.print(F(" <F"));
    Serial.println();
  }
}

void printRawCArray(int8_t slotIdx) {
  if (slotIdx < 0 || slotIdx >= MAX_SLOTS || !slots[slotIdx].used) {
    Serial.println(F("[RAW] Slot nie je platny."));
    return;
  }
  const CaptureSlot& s = slots[slotIdx];
  Serial.println(F("\n// --- RAW C EXPORT ---"));
  Serial.print(F("// ch=")); Serial.print(s.ch);
  Serial.print(F(" (")); Serial.print(2400 + s.ch); Serial.print(F(" MHz), rate="));
  Serial.print(rateName(s.rate)); Serial.print(F(", hits=")); Serial.println(s.hits);
  Serial.print(F("const uint8_t RAW_SLOT_")); Serial.print(slotIdx);
  Serial.print(F("[")); Serial.print(s.len); Serial.print(F("] = { "));
  for (uint8_t i = 0; i < s.len; i++) {
    Serial.print(F("0x"));
    if (s.data[i] < 16) Serial.print('0');
    Serial.print(s.data[i], HEX);
    if (i + 1 < s.len) Serial.print(F(", "));
  }
  Serial.println(F(" };"));
}

bool saveAllToSd() {
  if (!sdAvailable) {
    Serial.println(F("[SD] Karta nie je detekovana."));
    return false;
  }
  ceLow();
  nrfCsIdle();

  File csv = SD.open("CAPTURES.CSV", FILE_WRITE);
  File rawH = SD.open("RAW_DUMP.H", FILE_WRITE);
  if (!csv || !rawH) {
    if (csv) csv.close();
    if (rawH) rawH.close();
    Serial.println(F("[SD] Chyba pri otvarani suborov."));
    return false;
  }

  if (csv.size() == 0) {
    csv.println(F("ms,slot,ch,mhz,rate,len,hits,hex"));
  }

  uint8_t saved = 0;
  for (uint8_t i = 0; i < MAX_SLOTS; i++) {
    if (!slots[i].used) continue;
    const CaptureSlot& s = slots[i];
    saved++;

    csv.print(millis()); csv.print(',');
    csv.print(i); csv.print(',');
    csv.print(s.ch); csv.print(',');
    csv.print(2400 + s.ch); csv.print(',');
    csv.print(rateName(s.rate)); csv.print(',');
    csv.print(s.len); csv.print(',');
    csv.print(s.hits); csv.print(',');
    for (uint8_t j = 0; j < s.len; j++) {
      if (s.data[j] < 16) csv.print('0');
      csv.print(s.data[j], HEX);
    }
    csv.println();

    rawH.print(F("// t=")); rawH.print(millis());
    rawH.print(F("ms ch=")); rawH.print(s.ch);
    rawH.print(F(" rate=")); rawH.print(rateName(s.rate));
    rawH.print(F(" hits=")); rawH.println(s.hits);
    rawH.print(F("const uint8_t SLOT_")); rawH.print(i);
    rawH.print(F("_")); rawH.print(millis());
    rawH.print(F("[")); rawH.print(s.len); rawH.print(F("] = { "));
    for (uint8_t j = 0; j < s.len; j++) {
      rawH.print(F("0x"));
      if (s.data[j] < 16) rawH.print('0');
      rawH.print(s.data[j], HEX);
      if (j + 1 < s.len) rawH.print(F(", "));
    }
    rawH.println(F(" };"));

    // Suvisiaci binarny subor pre kazdy slot
    char binName[16];
    snprintf(binName, sizeof(binName), "S%d_%lu.BIN", i, (unsigned long)(millis() % 100000UL));
    File binF = SD.open(binName, FILE_WRITE);
    if (binF) {
      binF.write(s.data, s.len);
      binF.close();
    }
  }

  csv.close();
  rawH.close();
  sdDeselect();

  Serial.print(F("[SD] Ulozene sloty: ")); Serial.println(saved);
  return saved > 0;
}

void calibrateNoise() {
  memset(noiseHits, 0, sizeof(noiseHits));
  applyProfile(RATE_1M, 8);
  Serial.print(F("[CAL] Skenujem sum (")); Serial.print(scanRounds); Serial.println(F(" kol)..."));
  for (uint8_t r = 0; r < scanRounds; r++) {
    for (uint8_t ch = 0; ch <= 125; ch++) {
      setRxMode(ch);
      delayMicroseconds(200);
      if (readReg(REG_RPD) & 0x01) {
        if (noiseHits[ch] < 255) noiseHits[ch]++;
      }
    }
  }
  Serial.println(F("[CAL] Hotovo."));
}

void scanStep() {
  if (!nrfHealthy()) {
    Serial.println(F("[WARN] SPI/3.3V pokles, reinicializujem nRF24..."));
    nrfInitBase();
    return;
  }

  if (autoRotateProfiles) {
    payloadIdx = (payloadIdx + 1) & 0x03;
    if (payloadIdx == 0) currentRate = (currentRate + 1) % 3;
    applyProfile(currentRate, PAYLOAD_SIZES[payloadIdx]);
  }

  uint8_t chStart = 0, chEnd = 125;
  if (focusMode) {
    chStart = (focusCenter > 4) ? (focusCenter - 4) : 0;
    chEnd   = (focusCenter < 121) ? (focusCenter + 4) : 125;
  }

  for (uint8_t ch = chStart; ch <= chEnd; ch++) {
    setRxMode(ch);
    delayMicroseconds(230);
    uint8_t st = readReg(REG_STATUS);
    uint8_t rpd = readReg(REG_RPD) & 0x01;
    bool rxReady = (st & 0x40) != 0;

    uint8_t threshold = (scanRounds / 3) + 1;
    if (rxReady || (rpd && noiseHits[ch] < threshold)) {
      focusCenter = ch;
      if (rxReady) {
        uint8_t len = PAYLOAD_SIZES[payloadIdx];
        uint8_t buf[32];
        nrfCsActive();
        SPI.transfer(CMD_R_RX_PAYLOAD);
        for (uint8_t i = 0; i < len; i++) buf[i] = SPI.transfer(0xFF);
        nrfCsIdle();
        flushRx();

        int8_t s = storeCapture(ch, currentRate, len, buf);
        Serial.print(F("[CAP] slot=")); Serial.print(s);
        Serial.print(F(" ch=")); Serial.print(ch);
        Serial.print(F(" ")); Serial.print(rateName(currentRate));
        Serial.print(F(" len=")); Serial.print(len);
        Serial.print(F(" | ")); printHexLine(buf, len);
        Serial.println();
      } else {
        Serial.print(F("[RPD] ch=")); Serial.print(ch);
        Serial.print(F(" (")); Serial.print(2400 + ch); Serial.print(F(" MHz) base="));
        Serial.println(noiseHits[ch]);
      }
      writeReg(REG_STATUS, 0x70);
    }
  }
}

void replayActiveSlot(uint8_t repeats = 5) {
  if (activeSlot < 0 || !slots[activeSlot].used) {
    Serial.println(F("[TX] Ziadny aktivny slot."));
    return;
  }
  const CaptureSlot& s = slots[activeSlot];
  Serial.print(F("[TX] Slot ")); Serial.print(activeSlot);
  Serial.print(F(" -> ch=")); Serial.print(s.ch);
  Serial.print(F(" ")); Serial.println(rateName(s.rate));
  for (uint8_t i = 0; i < repeats; i++) {
    sendPacketVerified(s.ch, s.rate, s.data, s.len);
    delay(12);
  }
  Serial.print(F("[TX] OK=")); Serial.print(txSuccessCount);
  Serial.print(F(" FAIL=")); Serial.println(txFailCount);
}

void handleSerialCli() {
  if (!Serial.available()) return;
  char line[48];
  size_t n = Serial.readBytesUntil('\n', line, sizeof(line) - 1);
  while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == ' ')) n--;
  line[n] = '\0';
  if (n == 0) return;

  if (sdPromptPending) {
    sdPromptPending = false;
    if (line[0] == 'y' || line[0] == 'Y' || strncmp(line, "SAVE", 4) == 0) {
      saveAllToSd();
      return;
    } else if (line[0] == 'n' || line[0] == 'N') {
      Serial.println(F("[SD] Ulozenie preskocene."));
      return;
    }
  }

  if (strcmp(line, "HELP") == 0) {
    Serial.println(F("Prikazy: LIST, BAR, RAW [n], SAVE, SD, SLOT n, RATE 0|1|2|AUTO, CH n, FULL, CAL, TX, STATS"));
  } else if (strcmp(line, "LIST") == 0) {
    printSlots();
  } else if (strcmp(line, "BAR") == 0) {
    printSpectrumBar();
  } else if (strncmp(line, "RAW", 3) == 0) {
    int idx = (n > 4) ? atoi(line + 4) : activeSlot;
    printRawCArray((int8_t)idx);
  } else if (strcmp(line, "SAVE") == 0) {
    saveAllToSd();
  } else if (strcmp(line, "SD") == 0) {
    ceLow(); nrfCsIdle();
    sdAvailable = SD.begin(PIN_SD_CS);
    sdDeselect();
    Serial.print(F("[SD] stav=")); Serial.println(sdAvailable ? F("OK") : F("CHYBA"));
  } else if (strncmp(line, "SLOT ", 5) == 0) {
    int idx = atoi(line + 5);
    if (idx >= 0 && idx < MAX_SLOTS && slots[idx].used) {
      activeSlot = idx;
      Serial.print(F("[CLI] activeSlot=")); Serial.println(activeSlot);
    }
  } else if (strncmp(line, "RATE ", 5) == 0) {
    if (strcmp(line + 5, "AUTO") == 0) {
      autoRotateProfiles = true;
      Serial.println(F("[CLI] rate=AUTO"));
    } else {
      autoRotateProfiles = false;
      applyProfile(atoi(line + 5), PAYLOAD_SIZES[payloadIdx]);
      Serial.print(F("[CLI] rate=")); Serial.println(rateName(currentRate));
    }
  } else if (strncmp(line, "CH ", 3) == 0) {
    focusMode = true;
    focusCenter = constrain(atoi(line + 3), 0, 125);
    Serial.print(F("[CLI] focus ch=")); Serial.println(focusCenter);
  } else if (strcmp(line, "FULL") == 0) {
    focusMode = false;
    Serial.println(F("[CLI] full scan 0..125"));
  } else if (strcmp(line, "CAL") == 0) {
    calibrateNoise();
  } else if (strcmp(line, "TX") == 0) {
    replayActiveSlot(5);
  } else if (strcmp(line, "STATS") == 0) {
    Serial.print(F("[STATS] mode=")); Serial.print(focusMode ? F("FOCUS") : F("FULL"));
    Serial.print(F(" center=")); Serial.print(focusCenter);
    Serial.print(F(" sd=")); Serial.print(sdAvailable ? F("YES") : F("NO"));
    Serial.print(F(" TX_OK=")); Serial.print(txSuccessCount);
    Serial.print(F(" TX_FAIL=")); Serial.println(txFailCount);
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_CE, OUTPUT);
  pinMode(PIN_CSN, OUTPUT);
  pinMode(PIN_SD_CS, OUTPUT);
  pinMode(BTN_RX, INPUT_PULLUP);
  pinMode(BTN_TX, INPUT_PULLUP);

  ceLow();
  nrfCsIdle();
  sdDeselect();

  SPI.begin();

  // 1. Detekcia SD karty a ponuka ulozenia
  sdAvailable = SD.begin(PIN_SD_CS);
  sdDeselect();
  if (sdAvailable) {
    Serial.println(F("[SD] Detekovana SD karta (CS=D4)."));
    Serial.println(F("[SD] Ponuka: napis 'Y' / 'SAVE' do 10s pre ulozenie (CSV + RAW_DUMP.H + BIN)."));
    sdPromptPending = true;
    sdPromptStartMs = millis();
  } else {
    Serial.println(F("[SD] SD karta nedetekovana (pokracujem bez ukladania)."));
  }

  // 2. Inicializacia nRF24L01
  nrfInitBase();
  Serial.print(F("[INIT] CONFIG=0x")); Serial.println(readReg(REG_CONFIG), HEX);
  calibrateNoise();
  printSpectrumBar();
  Serial.println(F("[READY] Napis HELP pre zoznam prikazov."));
}

void loop() {
  if (sdPromptPending && (millis() - sdPromptStartMs > 10000UL)) {
    sdPromptPending = false;
    Serial.println(F("[SD] Cas na ponuku vyprsal."));
  }

  static uint32_t rxDownAt = 0, txDownAt = 0;
  static bool rxHandled = false, txHandled = false;

  bool rxLow = (digitalRead(BTN_RX) == LOW);
  if (rxLow && rxDownAt == 0) { rxDownAt = millis(); rxHandled = false; }
  if (rxLow && !rxHandled && (millis() - rxDownAt > 700)) {
    focusMode = !focusMode;
    rxHandled = true;
    Serial.print(F("[BTN] focusMode=")); Serial.println(focusMode ? F("ON") : F("OFF"));
  }
  if (!rxLow && rxDownAt != 0) {
    if (!rxHandled && (millis() - rxDownAt > 40)) calibrateNoise();
    rxDownAt = 0;
  }

  bool txLow = (digitalRead(BTN_TX) == LOW);
  if (txLow && txDownAt == 0) { txDownAt = millis(); txHandled = false; }
  if (txLow && !txHandled && (millis() - txDownAt > 700)) {
    for (uint8_t k = 0; k < MAX_SLOTS; k++) {
      activeSlot = (activeSlot + 1) % MAX_SLOTS;
      if (slots[activeSlot].used) break;
    }
    txHandled = true;
    printSlots();
  }
  if (!txLow && txDownAt != 0) {
    if (!txHandled && (millis() - txDownAt > 40)) replayActiveSlot(5);
    txDownAt = 0;
  }

  handleSerialCli();
  scanStep();
}
