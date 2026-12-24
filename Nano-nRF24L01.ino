// This code is made to test 2.4ghz cloning RF controller
// WARNING ! use 10uF capacitor on GND - 3.3V

// ============================================================================
// Zapojenie pinov (Arduino Nano + nRF24L01 + 2 tlacidla):
//
// nRF24L01 (POZOR: VCC len 3.3V! Pridaj 10 uF kondenzator medzi VCC a GND)
//   VCC  -> 3.3V (externy regulator / adapter, nie 5V)
//   GND  -> GND
//   CE   -> D9
//   CSN  -> D10
//   SCK  -> D13 (SPI SCK)
//   MOSI -> D11 (SPI MOSI)
//   MISO -> D12 (SPI MISO)
//   IRQ  -> nepripojene (volitelne, nepouzite v tomto kode)
//
// Tlacitka (aktivne v LOW, pouzivaju interny INPUT_PULLUP):
//   BTN_RX (Scan / Capture) -> D2  --- [tlacidlo] --- GND
//   BTN_TX (Replay)         -> D3  --- [tlacidlo] --- GND
// ============================================================================

#include <SPI.h>
constexpr uint8_t PIN_CE  = 9;   // nRF24L01 CE
constexpr uint8_t PIN_CSN = 10;  // nRF24L01 CSN (SPI SS)
constexpr uint8_t BTN_RX  = 2;   // Tlacitko RX/Scan proti GND
constexpr uint8_t BTN_TX  = 3;   // Tlacitko TX/Replay proti GND

// nRF24L01 registre
constexpr uint8_t REG_CONFIG    = 0x00;
constexpr uint8_t REG_EN_AA     = 0x01;
constexpr uint8_t REG_EN_RXADDR = 0x02;
constexpr uint8_t REG_SETUP_AW  = 0x03;
constexpr uint8_t REG_SETUP_RETR= 0x04;
constexpr uint8_t REG_RF_CH     = 0x05;
constexpr uint8_t REG_RF_SETUP  = 0x06;
constexpr uint8_t REG_STATUS    = 0x07;
constexpr uint8_t REG_RX_ADDR_P0= 0x0A;
constexpr uint8_t REG_TX_ADDR   = 0x10;
constexpr uint8_t REG_RX_PW_P0  = 0x11;
constexpr uint8_t REG_FIFO_STATUS=0x17;
constexpr uint8_t REG_RPD       = 0x09;

// SPI príkazy
constexpr uint8_t CMD_R_REGISTER   = 0x00;
constexpr uint8_t CMD_W_REGISTER   = 0x20;
constexpr uint8_t CMD_R_RX_PAYLOAD = 0x61;
constexpr uint8_t CMD_W_TX_PAYLOAD = 0xA0;
constexpr uint8_t CMD_FLUSH_TX     = 0xE1;
constexpr uint8_t CMD_FLUSH_RX     = 0xE2;

enum Mode { MODE_IDLE, MODE_RX_SCAN, MODE_TX_REPLAY };
Mode currentMode = MODE_IDLE;

uint8_t noiseHits[126];
uint8_t lastChannel = 40;
uint8_t lastPayload[16];
uint8_t lastLen = 0;
bool hasCapture = false;

inline void csnLow()  { digitalWrite(PIN_CSN, LOW); }
inline void csnHigh() { digitalWrite(PIN_CSN, HIGH); }
inline void ceLow()   { digitalWrite(PIN_CE, LOW); }
inline void ceHigh()  { digitalWrite(PIN_CE, HIGH); }

uint8_t readReg(uint8_t reg) {
  csnLow();
  SPI.transfer(CMD_R_REGISTER | (reg & 0x1F));
  uint8_t val = SPI.transfer(0xFF);
  csnHigh();
  return val;
}

void writeReg(uint8_t reg, uint8_t val) {
  csnLow();
  SPI.transfer(CMD_W_REGISTER | (reg & 0x1F));
  SPI.transfer(val);
  csnHigh();
}

void writeRegBuf(uint8_t reg, const uint8_t* buf, uint8_t len) {
  csnLow();
  SPI.transfer(CMD_W_REGISTER | (reg & 0x1F));
  for (uint8_t i = 0; i < len; i++) SPI.transfer(buf[i]);
  csnHigh();
}

void flushRx() {
  csnLow(); SPI.transfer(CMD_FLUSH_RX); csnHigh();
}

void flushTx() {
  csnLow(); SPI.transfer(CMD_FLUSH_TX); csnHigh();
}

void nrfInitBase() {
  ceLow();
  delay(5);
  writeReg(REG_EN_AA, 0x00);       // vypni Auto-ACK pre pasívny/replay režim
  writeReg(REG_EN_RXADDR, 0x01);    // pipe 0
  writeReg(REG_SETUP_AW, 0x01);     // 3-bajtová adresa (širší záchyt)
  writeReg(REG_SETUP_RETR, 0x00);   // žiadne opakovania
  writeReg(REG_RF_SETUP, 0x06);     // 1 Mbps, 0 dBm (skús 0x26 pre 250k alebo 0x0E pre 2M)
  writeReg(REG_RX_PW_P0, 8);        // očakávaná dĺžka payloadu

  const uint8_t addr[3] = {0xAA, 0x55, 0x00};
  writeRegBuf(REG_RX_ADDR_P0, addr, 3);
  writeRegBuf(REG_TX_ADDR, addr, 3);

  flushRx();
  flushTx();
  writeReg(REG_STATUS, 0x70);
}

void setRxMode(uint8_t ch) {
  ceLow();
  writeReg(REG_RF_CH, ch);
  flushRx();
  writeReg(REG_STATUS, 0x70);
  writeReg(REG_CONFIG, 0x0B); // PWR_UP=1, PRIM_RX=1, CRC vypnuté pre surový test
  ceHigh();
  delayMicroseconds(150);
}

void sendPacket(uint8_t ch, const uint8_t* data, uint8_t len) {
  ceLow();
  writeReg(REG_RF_CH, ch);
  flushTx();
  writeReg(REG_STATUS, 0x70);
  writeReg(REG_CONFIG, 0x0A); // PWR_UP=1, PRIM_RX=0 (TX)

  csnLow();
  SPI.transfer(CMD_W_TX_PAYLOAD);
  for (uint8_t i = 0; i < len; i++) SPI.transfer(data[i]);
  csnHigh();

  ceHigh();
  delayMicroseconds(20);
  ceLow();
  delay(2);
}

void calibrateNoise(uint8_t rounds = 6) {
  memset(noiseHits, 0, sizeof(noiseHits));
  Serial.println(F("[CAL] Meriam sumove pozadie (0..125)..."));
  for (uint8_t r = 0; r < rounds; r++) {
    for (uint8_t ch = 0; ch <= 125; ch++) {
      setRxMode(ch);
      delayMicroseconds(220);
      if (readReg(REG_RPD) & 0x01) {
        if (noiseHits[ch] < 255) noiseHits[ch]++;
      }
    }
  }
  Serial.println(F("[CAL] Hotovo."));
}

void scanOnce() {
  for (uint8_t ch = 0; ch <= 125; ch++) {
    setRxMode(ch);
    delayMicroseconds(260);
    uint8_t rpd = readReg(REG_RPD) & 0x01;
    uint8_t st  = readReg(REG_STATUS);

    bool rxReady = (st & 0x40) != 0;
    // Jednoduchý filter proti trvalému Wi-Fi/BT šumu
    bool isAnomaly = rxReady || (rpd && noiseHits[ch] <= 1);

    if (isAnomaly) {
      uint8_t len = 8;
      if (rxReady) {
        csnLow();
        SPI.transfer(CMD_R_RX_PAYLOAD);
        for (uint8_t i = 0; i < len; i++) lastPayload[i] = SPI.transfer(0xFF);
        csnHigh();
        lastLen = len;
        lastChannel = ch;
        hasCapture = true;
        flushRx();
      } else {
        lastChannel = ch;
      }

      Serial.print(F("[HIT] ch=")); Serial.print(ch);
      Serial.print(F(" (")); Serial.print(2400 + ch); Serial.print(F(" MHz)"));
      Serial.print(F(" RPD=")); Serial.print(rpd);
      Serial.print(F(" base=")); Serial.print(noiseHits[ch]);
      if (rxReady) {
        Serial.print(F(" PAYLOAD="));
        for (uint8_t i = 0; i < len; i++) {
          if (lastPayload[i] < 16) Serial.print('0');
          Serial.print(lastPayload[i], HEX);
          Serial.print(' ');
        }
      }
      Serial.println();
      writeReg(REG_STATUS, 0x70);
    }
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(PIN_CE, OUTPUT);
  pinMode(PIN_CSN, OUTPUT);
  pinMode(BTN_RX, INPUT_PULLUP);
  pinMode(BTN_TX, INPUT_PULLUP);
  csnHigh();
  ceLow();

  SPI.begin();
  nrfInitBase();

  uint8_t cfg = readReg(REG_CONFIG);
  Serial.print(F("[INIT] CONFIG=0x")); Serial.println(cfg, HEX);
  if (cfg == 0x00 || cfg == 0xFF) {
    Serial.println(F("[ERR] nRF24L01 neodpoveda na SPI. Skontroluj 3.3V a kable."));
  }
  calibrateNoise();
  currentMode = MODE_RX_SCAN;
  Serial.println(F("[READY] D2=RX Scan, D3=TX Replay. Stlacaj tlacidla na ovladaci."));
}

void loop() {
  static uint32_t lastBtnMs = 0;
  uint32_t now = millis();

  if (now - lastBtnMs > 250) {
    if (digitalRead(BTN_RX) == LOW) {
      lastBtnMs = now;
      calibrateNoise();
      currentMode = MODE_RX_SCAN;
      Serial.println(F("[MODE] RX SCAN aktivny"));
    } else if (digitalRead(BTN_TX) == LOW) {
      lastBtnMs = now;
      currentMode = MODE_TX_REPLAY;
      if (hasCapture && lastLen > 0) {
        Serial.print(F("[TX] Odosielam zachyteny paket na ch="));
        Serial.println(lastChannel);
        for (uint8_t i = 0; i < 5; i++) {
          sendPacket(lastChannel, lastPayload, lastLen);
          delay(15);
        }
      } else {
        Serial.println(F("[TX] Ziadny paket v pamati, posielam test na ch="));
        Serial.println(lastChannel);
        uint8_t dummy[4] = {0xA5, 0x5A, 0x01, 0x02};
        sendPacket(lastChannel, dummy, sizeof(dummy));
      }
      currentMode = MODE_RX_SCAN;
    }
  }

  if (currentMode == MODE_RX_SCAN) {
    scanOnce();
  }
}
