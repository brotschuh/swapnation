// SwapNation - pocket firmware swap & rescue station for the M-VAVE FM-1
//
// Flashes firmware from the SD card to the FM-1, with display and 3 push buttons
//
// On the device:  Up/Down = select firmware, OK = check, OK again = flash.
// Display: 0.96" OLED SSD1306 I2C on GP4 (SDA) / GP5 (SCL). Buttons: GP10 up, GP11 down, GP12 OK (to GND).
//
// Serial Monitor commands (115200 baud, line ending "Newline"):
//   l        list the firmwares on the SD card (root folder, /FW and /Firmwares)
//   i        ask the FM-1 which firmware is running
//   p <no>   check package no. (reads it completely, writes nothing)
//   f <no>   prepare package no. for flashing (checks it and asks for confirmation)
//   yes      really start flashing (only right after "f <no>")
//   v        restore the factory voices (needs the original V15 package on the card)
//   b        back up the FM-1 memory (Felucca/SLOOP and FM1-Open firmwares) to /Backups
//   r [no]   list backups / restore backup no. (confirm with "yes")
//   u        switch the FM-1 power off and on (USB reset, needs the transistor board on GP14)
//
// Uses M-VAVE's standard update protocol (see tools/fm1_install.py of Felucca/SLOOP):
//   1. the running firmware gets F0 22 24 35 7F F7, reads parts of the package and starts the loader
//   2. the FM-1 re-enumerates as "ota-..." (update loader), gets F0 22 24 35 7F F7 again,
//      reads the whole package and writes it
//   3. the FM-1 restarts, its identity is compared with the package
//
// Tools menu: board "Raspberry Pi Pico" (Philhower core), USB Stack "Adafruit TinyUSB",
//            CPU Speed 120 or 240 MHz. In the RP2040 core, tusb_config_rp2040.h must set
//            CFG_TUH_ENUMERATION_BUFSIZE to 1024 (otherwise the FM-1 does not enumerate).
// Wiring: USB to the FM-1 on GP16/GP17 (D+/D- is detected automatically), VBUS via the switch board;
//         SD: SCK GP18, MOSI GP19, MISO GP20, CS GP21.

#include <SPI.h>
#include <SD.h>
#include "pio_usb.h"
#include "Adafruit_TinyUSB.h"
#include "hardware/dma.h"
#include <strings.h>
#include "hardware/watchdog.h"
#include "hardware/structs/iobank0.h"
#include "oled.h"
#include "logo.h"

struct Rx;   // Forward declaration: the Arduino IDE moves function prototypes to the top

#define PIN_SD_SCK   18
#define PIN_SD_MOSI  19
#define PIN_SD_MISO  20
#define PIN_SD_CS    21
#undef PIN_LED
#define PIN_LED      25
#define PIN_BTN_UP   10
#define PIN_BTN_DOWN 11
#define PIN_BTN_OK   12
#define PIN_VBUS     14   // switches the 5 V to the FM-1 via BC327 + 2N3904 (HIGH = on)

// Real pin level (straight from the pad, before any inversion by PIO-USB). gpio_get() returns
// inverted values on the USB pins, so the pad bit INFROMPAD (bit 17) is read here.
#ifndef PAD_IN
#define PAD_IN(p) ((int)((io_bank0_hw->io[p].status >> 17) & 1u))
#endif

// Result of the last flash run (for the display)
static bool resOk = false;
static char res1[22], res2[22], res3[22];
static void setResult(bool ok, const char *a, const char *b = "", const char *c = "") {
  resOk = ok; strncpy(res1, a, 21); strncpy(res2, b, 21); strncpy(res3, c, 21);
  res1[21] = res2[21] = res3[21] = 0;
}

// Display while flashing
static char uiPkgName[22] = "";
static const char *uiTitle = "FLASHING";
static void uiFlash(const char *step, const char *info, int pct) {
  if (!oledAddr) return;
  oledClear();
  oledCenter(0, uiTitle);
  oledText(1, 0, uiPkgName);
  oledText(3, 0, step);
  oledText(4, 0, info);
  if (pct >= 0) oledBar(6, pct);
  oledCenter(7, "DO NOT UNPLUG!");
  oledShow();
}

Adafruit_USBH_Host USBHost;

// ================================================================ Jobs from core 0 to core 1
enum { JOB_NONE, JOB_LIST, JOB_INFO, JOB_CHECK, JOB_PREPARE, JOB_FLASH, JOB_VOICES, JOB_BACKUP, JOB_BKLIST, JOB_BKPREP, JOB_VBUS };
volatile int jobType = JOB_NONE;
volatile int jobArg = -1;
volatile bool jobBusy = false;
int preparedIdx = -1;               // core 1 only

// ================================================================ USB MIDI state (core 1)
volatile int midiIdx = -1;
volatile uint32_t mountCount = 0;   // counts every (re-)enumeration (loader switch, restart)

// Received protocol frames (already unpacked), queue for the flash sequence
struct Rx { uint8_t cmd; uint16_t len; uint8_t d[64]; };
static Rx rxq[16];
static volatile uint8_t rxHead = 0, rxTail = 0;
// Replies of the editor protocols (F0 7D ...) go unpacked into this mailbox
static uint8_t sxBox[640];
static volatile uint16_t sxBoxLen = 0;

// ================================================================ Protocol
static size_t pack7(const uint8_t *in, size_t n, uint8_t *out) {
  uint32_t v = 0; int bits = 0; size_t o = 0;
  for (size_t i = 0; i < n; i++) {
    v |= (uint32_t)in[i] << bits; bits += 8;
    while (bits >= 7) { out[o++] = v & 127; v >>= 7; bits -= 7; }
  }
  if (bits) out[o++] = v & 127;
  return o;
}

// Check and unpack a frame: true for a valid 00-59 frame
static bool parseFrame(const uint8_t *b, size_t n, uint8_t *cmd, uint8_t *data, uint16_t *len, uint16_t maxLen) {
  if (n < 10 || n > 640 || b[0] != 0xF0 || b[n - 1] != 0xF7) return false;
  static uint8_t raw[600];
  size_t r = 0; uint32_t v = 0; int bits = 0;
  for (size_t i = 1; i < n - 1; i++) {
    if (b[i] > 127) return false;
    v |= (uint32_t)b[i] << bits; bits += 7;
    if (bits >= 8) { if (r >= sizeof(raw)) return false; raw[r++] = v & 255; v >>= 8; bits -= 8; }
  }
  if (bits >= 7 || v != 0 || r < 7 || raw[0] != 0 || raw[1] != 89) return false;
  uint32_t l = raw[3] | (raw[4] << 8) | ((uint32_t)raw[5] << 16);
  if (l != r - 7 || l > maxLen) return false;
  uint8_t sum = 0;
  for (size_t i = 6; i < r; i++) sum += raw[i];
  if (sum != 255) return false;
  *cmd = raw[2]; *len = (uint16_t)l;
  memcpy(data, raw + 6, l);
  return true;
}

// Where is the sequence right now? Stored in a watchdog register and printed after a hang.
// Scratch 0/1 are used by the boot ROM for "restart for upload" - hence 2/3.
static void mark(uint32_t step) { watchdog_hw->scratch[2] = step; }
static void count(uint32_t n) { watchdog_hw->scratch[3] = n; }

// Only feed the watchdog while nobody has requested a restart. When the IDE requests the
// restart for uploading, the Pico overwrites scratch[4]; if we kept feeding,
// the restart would never happen (upload hangs at "Resetting COM6").
static uint32_t wdMagic = 0xFFFFFFFF;
static inline void feedDog() { if (watchdog_hw->scratch[4] == wdMagic) watchdog_update(); }
static bool verbose = true;   // print every request (for first tests)

void pump() { feedDog(); USBHost.task(); }

// Send a complete SysEx message (the USB buffer only takes 64 bytes at a time)
static bool sendRaw(const uint8_t *msg, size_t n) {
  mark(watchdog_hw->scratch[2] | 0x1000);   // "while sending"
  uint32_t t0 = millis();
  size_t done = 0;
  while (done < n) {
    int idx = midiIdx;
    if (idx < 0) return false;
    uint32_t w = tuh_midi_stream_write((uint8_t)idx, 0, msg + done, n - done);
    done += w;
    tuh_midi_write_flush((uint8_t)idx);
    pump();
    if (millis() - t0 > 3000) { mark(watchdog_hw->scratch[2] & ~0x1000); return false; }
  }
  mark(watchdog_hw->scratch[2] & ~0x1000);
  return true;
}

static bool sendFrame(uint8_t cmd, const uint8_t *payload, uint16_t len) {
  static uint8_t raw[7 + 8 + 512], out[2 + 610];
  uint8_t sum = 0;
  raw[0] = 0; raw[1] = 89; raw[2] = cmd; raw[3] = len & 255; raw[4] = len >> 8; raw[5] = 0;
  for (uint16_t i = 0; i < len; i++) { raw[6 + i] = payload[i]; sum += payload[i]; }
  raw[6 + len] = (uint8_t)~sum;
  out[0] = 0xF0;
  size_t n = pack7(raw, 7 + len, out + 1);
  out[1 + n] = 0xF7;
  return sendRaw(out, n + 2);
}

static const uint8_t UPGRADE[] = { 0xF0, 0x22, 0x24, 0x35, 0x7F, 0xF7 };
#define FINISH_CHECK 0xE0000000UL
#define FINISH_WRITE 0xF0000000UL

static void rxClear() { rxTail = rxHead; }
static bool rxPop(Rx *out, uint32_t waitMs) {
  uint32_t t0 = millis();
  while (rxTail == rxHead) {
    pump();
    if (millis() - t0 >= waitMs) return false;
  }
  *out = rxq[rxTail];
  rxTail = (rxTail + 1) & 15;
  return true;
}

// Flash chips of the FM-1: first units Puya P25Q80 (JEDEC 0x856014), units sold since autumn 2026
// UCUN UC25HQ80 (0xB36014). A firmware that only knows the old ID cannot save on a newer unit, and
// updates through the normal update protocol often fail afterwards.
#define FLASH_OLD 0x856014UL
#define FLASH_NEW 0xB36014UL
static uint32_t devFlash = 0;        // flash ID reported by the running firmware (0 = not reported)
static uint8_t identRaw[27];         // last raw identity reply (for 'i')

// Ask for the identity (command 17). Returns "" if there is no answer.
// Some newer firmwares report the flash chip's JEDEC ID in bytes 24..26 of the 27-byte reply.
static bool askIdentity(char *name, uint32_t waitMs) {
  name[0] = 0;
  if (midiIdx < 0) return false;
  for (int attempt = 0; attempt < 2; attempt++) {
    rxClear();
    if (!sendFrame(17, nullptr, 0)) return false;
    uint32_t t0 = millis();
    Rx p;
    while (millis() - t0 < waitMs) {
      if (!rxPop(&p, 50)) continue;
      if (p.cmd == 17 && p.len == 27) {
        memcpy(identRaw, p.d, 27);
        uint32_t j = ((uint32_t)p.d[24] << 16) | ((uint32_t)p.d[25] << 8) | p.d[26];
        devFlash = (j == FLASH_OLD || j == FLASH_NEW) ? j : 0;
        int k = 0;
        for (; k < 27 && p.d[k] >= 0x20 && p.d[k] <= 0x7E; k++) name[k] = (char)p.d[k];
        name[k] = 0;
        return k > 0;
      }
    }
  }
  return false;
}

// Safety: only an FM-1 (or its update loader) may be written to. Other M-VAVE devices such as the
// SMK-37 use the same chip and update protocol and would accept the update command.
static bool isFm1Ident(const char *id) {
  return !strncmp(id, "FM-1_", 5) || !strncasecmp(id, "ota-FM-1_", 9);
}
// Asks the device for its identity; false (with a result screen) if there is no answer or it is not an FM-1.
static bool fm1Guard(char *now) {
  if (!askIdentity(now, 1500)) {
    Serial.println("ERROR: FM-1 not responding. Is it switched on and connected?");
    setResult(false, "FM-1 not responding.", "Is it switched on", "and connected?");
    return false;
  }
  if (!isFm1Ident(now)) {
    Serial.printf("STOP: the connected device reports \"%s\" - not an FM-1. Nothing written.\n", now);
    setResult(false, "Not an FM-1!", now, "Nothing written.");
    return false;
  }
  return true;
}

static void waitMs(uint32_t ms) { uint32_t t0 = millis(); while (millis() - t0 < ms) pump(); }

// Wait until an FM-1 with a matching identity (loader or not) answers
static bool waitForDevice(bool wantLoader, uint32_t secs, char *name) {
  uint32_t t0 = millis();
  while (millis() - t0 < secs * 1000UL) {
    if (midiIdx >= 0 && askIdentity(name, 1000)) {
      bool isLoader = strncasecmp(name, "ota-", 4) == 0;
      if (isLoader == wantLoader) return true;
    }
    waitMs(500);
  }
  return false;
}

// ================================================================ Firmware packages on the SD card
#define MAXPKG 40
char pkgPath[MAXPKG][64];
int pkgCount = 0;
bool sdReady = false;

static File pkgFile;
static uint32_t pkgImageLen = 0;
static uint8_t pkgChips = 0;          // flash IDs found in the package's app area: bit0 = old, bit1 = new

bool sdBegin() {
  if (sdReady) return true;
  SPI.setRX(PIN_SD_MISO); SPI.setTX(PIN_SD_MOSI); SPI.setSCK(PIN_SD_SCK);
  sdReady = SD.begin(PIN_SD_CS, 1000000UL);   // 1 MHz: robust with loosely wired cables, plenty fast
  return sdReady;
}

static bool endsWithFwsc(const char *n) {
  size_t l = strlen(n);
  return l > 5 && strcasecmp(n + l - 5, ".fwsc") == 0;
}

void scanDir(const char *dir) {
  File d = SD.open(dir);
  if (!d) return;
  while (pkgCount < MAXPKG) {
    File f = d.openNextFile();
    if (!f) break;
    if (!f.isDirectory() && endsWithFwsc(f.name()) && f.name()[0] != '.') {
      if (strcmp(dir, "/") == 0) snprintf(pkgPath[pkgCount], 64, "/%s", f.name());
      else snprintf(pkgPath[pkgCount], 64, "%s/%s", dir, f.name());
      pkgCount++;
    }
    f.close();
  }
  d.close();
}

// Read bytes from the "logical image": the package without the 20 identity bytes
// (the first 20 blocks of 48 bytes each end with a marker byte)
static bool readImage(uint32_t addr, uint8_t *buf, uint32_t n) {
  while (n > 0) {
    uint32_t fileOff, chunk;
    if (addr < 940) {
      uint32_t blk = addr / 47, in = addr % 47;
      fileOff = blk * 48 + in;
      chunk = 47 - in;
    } else {
      fileOff = addr + 20;
      chunk = n;
    }
    if (chunk > n) chunk = n;
    if (!pkgFile.seek(fileOff)) return false;
    if (pkgFile.read(buf, chunk) != (int)chunk) return false;
    addr += chunk; buf += chunk; n -= chunk;
  }
  return true;
}

// CRC-16/XMODEM (as used by the package and the FM-1)
static uint16_t crc16(uint16_t c, const uint8_t *b, uint32_t n) {
  while (n--) {
    c ^= (uint16_t)(*b++) << 8;
    for (int k = 0; k < 8; k++) c = (c & 0x8000) ? (uint16_t)((c << 1) ^ 0x1021) : (uint16_t)(c << 1);
  }
  return c;
}
static void jlDecode(uint8_t *p, uint32_t n, uint16_t key = 0xFFFF) {     // JieLi obfuscation
  uint16_t k = key;
  for (uint32_t i = 0; i < n; i++) { p[i] ^= k & 255; k = (uint16_t)((k << 1) ^ ((k & 0x8000) ? 0x1021 : 0)); }
}
static uint32_t le32(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }
static uint16_t le16(const uint8_t *p) { return p[0] | (p[1] << 8); }

// Read only the identity of a package (fast, without checking the content)
static bool pkgProduct(int idx, char *product) {
  File f = SD.open(pkgPath[idx], FILE_READ);
  if (!f) return false;
  int k = 0; bool ended = false;
  for (int i = 0; i < 20; i++) {
    f.seek(i * 48 + 47);
    int m = f.read();
    if (m == 125) { ended = true; continue; }
    int c = (m - i - 1) & 255;
    if (ended || c < 32 || c > 126) { f.close(); return false; }
    product[k++] = (char)c;
  }
  product[k] = 0;
  f.close();
  return true;
}

// The app area of the flash image (from 0x4000) is encrypted in 32-byte blocks with the chip key 0x980F
// XOR (address - 0x4000) / 4. Firmwares based on Felucca keep the accepted flash IDs there as 32-bit
// constants. Looks for 0x856014 and 0xB36014 (little endian) while the package is being checked.
static void scanChips(const uint8_t *b, uint32_t pos, uint32_t n, uint32_t &win) {
  for (uint32_t i = 0; i < n; i++) {
    uint32_t a = pos + i;
    if (a < 0x4000) continue;
    uint32_t rel = a - 0x4000;
    static uint16_t k;
    if ((rel & 31) == 0 || i == 0) {      // keystream for this block, advanced to the byte position
      k = (uint16_t)(0x980F ^ ((rel & ~31UL) >> 2));
      for (uint32_t s = 0; s < (rel & 31); s++) k = (uint16_t)((k << 1) ^ ((k & 0x8000) ? 0x1021 : 0));
    }
    uint8_t v = b[i] ^ (k & 255);
    k = (uint16_t)((k << 1) ^ ((k & 0x8000) ? 0x1021 : 0));
    win = (win >> 8) | ((uint32_t)v << 24);
    if (win == FLASH_OLD) pkgChips |= 1;
    if (win == FLASH_NEW) pkgChips |= 2;
  }
}

// Open a package and check it completely. product = identity the FM-1 should report afterwards.
static bool openPackage(int idx, char *product, bool verbose) {
  if (pkgFile) pkgFile.close();
  pkgFile = SD.open(pkgPath[idx], FILE_READ);
  if (!pkgFile) { Serial.println("ERROR: cannot open file."); return false; }
  uint32_t size = pkgFile.size();
  if (size < 2048 || size > 2097152) { Serial.println("ERROR: file size does not fit an FM-1 package."); return false; }
  pkgImageLen = size - 20;

  // Identity from the 20 marker bytes
  int k = 0; bool ended = false;
  for (int i = 0; i < 20; i++) {
    pkgFile.seek(i * 48 + 47);
    int m = pkgFile.read();
    if (m == 125) { ended = true; continue; }
    int c = (m - i - 1) & 255;
    if (ended || c < 32 || c > 126) { Serial.println("ERROR: invalid package ID."); return false; }
    product[k++] = (char)c;
  }
  product[k] = 0;
  if (strncmp(product, "FM-1_", 5) != 0) {
    Serial.printf("ERROR: package is not for the FM-1 (ID \"%s\").\n", product);
    return false;
  }

  // Check the header (64 bytes) and the file list
  uint8_t hdr[64];
  if (!readImage(0, hdr, 64)) { Serial.println("ERROR: read error."); return false; }
  jlDecode(hdr, 64);
  if (crc16(0, hdr + 2, 62) != le16(hdr) || le32(hdr + 4) != pkgImageLen) { Serial.println("ERROR: package header damaged."); return false; }
  if (memcmp(hdr + 16, "AC791N", 6) != 0) { Serial.println("ERROR: package is for a different chip."); return false; }
  uint16_t count = le16(hdr + 8);
  if (count < 1 || count > 12) { Serial.println("ERROR: invalid file list."); return false; }
  static uint8_t list[12 * 80];
  if (!readImage(64, list, count * 80)) { Serial.println("ERROR: read error."); return false; }
  if (crc16(0, list, count * 80) != le16(hdr + 2)) { Serial.println("ERROR: file list damaged."); return false; }

  bool haveFlash = false, haveLoader = false;
  pkgChips = 0;
  static uint8_t buf[1024];
  for (int i = 0; i < count; i++) {
    uint8_t *e = list + i * 80;
    jlDecode(e, 80);
    uint16_t type = le16(e), crc = le16(e + 4);
    uint32_t off = le32(e + 8), sz = le32(e + 12), enc = le32(e + 24);
    char name[17]; memcpy(name, e + 64, 16); name[16] = 0;
    if (off > pkgImageLen || sz > pkgImageLen - off) { Serial.printf("ERROR: %s extends past the end of the package.\n", name); return false; }
    if (!enc) {
      uint16_t c = 0;
      uint32_t win = 0;                 // last 4 decrypted bytes (constants may cross block borders)
      for (uint32_t p = 0; p < sz; p += sizeof(buf)) {
        uint32_t n = min((uint32_t)sizeof(buf), sz - p);
        if (!readImage(off + p, buf, n)) { Serial.println("ERROR: read error."); return false; }
        c = crc16(c, buf, n);
        if (type == 0) scanChips(buf, p, n, win);
        feedDog();
      }
      if (c != crc) { Serial.printf("ERROR: %s damaged (checksum). Download the file again.\n", name); return false; }
    }
    if (type == 0) haveFlash = sz >= 16384 && sz % 4096 == 0;
    if (type == 100) haveLoader = sz > 0 && sz < 32768;
    if (verbose) Serial.printf("   %-14s %7lu Bytes%s\n", name, (unsigned long)sz, enc ? " (encrypted)" : " ok");
  }
  if (!haveFlash || !haveLoader) { Serial.println("ERROR: flash image or update loader missing."); return false; }
  return true;
}

// ================================================================ Answer the FM-1's requests
// Returns 0 = done, 1 = connection lost, 2 = FM-1 stopped asking, 3 = invalid request
static int serve(uint32_t finish, uint32_t idleMs, bool writing) {
  static uint8_t resp[8 + 512];
  uint32_t last = millis(), served = 0, bytes = 0;
  int lastPct = -1;
  uint32_t startMount = mountCount;
  while (true) {
    Rx p;
    if (!rxPop(&p, 200)) {
      if (midiIdx < 0 || mountCount != startMount) return 1;
      if (millis() - last > idleMs) return 2;
      continue;
    }
    if (p.cmd != 0x30 || p.len != 8) {
      if (verbose) Serial.printf("   (FM-1 sent command %u with %u bytes - ignored)\n", p.cmd, p.len);
      continue;
    }
    last = millis();
    uint32_t addr = le32(p.d + 1);
    uint32_t n = p.d[5] | (p.d[6] << 8) | ((uint32_t)p.d[7] << 16);
    count(served);
    if (verbose && (served < 12 || served % 100 == 0 || addr >= FINISH_CHECK))
      Serial.printf("   Request %lu: address 0x%08lX, %lu bytes\n", (unsigned long)served, (unsigned long)addr, (unsigned long)n);
    memcpy(resp, p.d, 8);
    if (addr == FINISH_CHECK || addr == FINISH_WRITE) {
      memcpy(resp + 8, "success", 8);   // including the zero byte
      // length field stays as requested (8)
      sendFrame(0x30, resp, 16);
      if (addr == finish) {
        waitMs(300);   // make sure the answer goes out
        return 0;
      }
      continue;
    }
    if (n == 0 || n > 512 || addr > pkgImageLen || n > pkgImageLen - addr) {
      Serial.printf("\nERROR: FM-1 asks for 0x%08lX + %lu, outside the package.\n", (unsigned long)addr, (unsigned long)n);
      return 3;
    }
    if (!readImage(addr, resp + 8, n)) { Serial.println("\nERROR: SD read error."); return 3; }
    if (!sendFrame(0x30, resp, (uint16_t)(8 + n))) return 1;
    served++;
    bytes += n;   // delivered in total (the loader does not ask in order)
    digitalWrite(PIN_LED, served & 1);
    int pct = writing ? (int)min((uint64_t)99, (uint64_t)bytes * 100 / pkgImageLen) : -1;
    if (writing && pct / 5 != lastPct / 5) { Serial.printf("   writing ... %d %%\n", pct); }
    if (writing && pct / 2 != lastPct / 2) {
      char info[22]; snprintf(info, sizeof(info), "%d %%", pct);
      uiFlash("2/3 Writing ...", info, pct);
    }
    if (writing) lastPct = pct;
    if (!writing && served % 20 == 0) Serial.printf("   checking ... %lu requests\n", (unsigned long)served);
  }
}

// ================================================================ Factory voices (original V15)
// The original firmware reads its 128 voices from a separate flash area. Open/sampler
// firmwares (e.g. Ouroloops) overwrite it - afterwards V15/V16 and Baud Girl stay silent.
// The voices are stored encrypted in the V15 package (entry "USR", type 50). Same sequence as the
// FM1 Workbench: per bank command 33 [5,0,bank>>8,0,0], then 8x command 34 [5,lo,hi,0,0,0,2,0]+512 bytes,
// the FM-1 acknowledges every step with command 0 / data {0}.
#define VOICE_BYTES 16384
static uint32_t usrOff = 0;
static bool inVoices = false;   // doFlash runs as part of "Restore voices"

static bool isStockFamily(const char *id) {   // Firmwares that use the original voices
  return !strcmp(id, "FM-1_015") || !strcmp(id, "FM-1_016") || !strcmp(id, "FM-1_102");
}

// Flash chip check for a package (after openPackage): 2 = knows the new chip (or original M-VAVE firmware),
// 1 = knows ONLY the old chip, 0 = unknown (no flash ID found in the package)
static int chipSupport(const char *product) {
  if (isStockFamily(product) || (pkgChips & 2)) return 2;
  return (pkgChips & 1) ? 1 : 0;
}
static const char *chipText(int c) { return c == 2 ? "old + new" : c == 1 ? "OLD ONLY" : "unknown"; }

// Read 512 decrypted voice bytes from position pos (pkgFile = V15 package)
static bool readVoices(uint32_t pos, uint8_t *buf) {
  if (!readImage(usrOff + pos, buf, 512)) return false;
  for (uint32_t j = 0; j < 512; j += 32) jlDecode(buf + j, 32, (uint16_t)(0x980F ^ ((usrOff + pos + j) >> 2)));
  return true;
}

// Find the original V15 package on the card, open it and check the voice data. -1 = none.
static int findV15() {
  char product[24];
  for (int i = 0; i < pkgCount; i++) {
    if (!pkgProduct(i, product) || strcmp(product, "FM-1_015")) continue;
    if (!openPackage(i, product, false)) continue;
    uint8_t hdr[64]; readImage(0, hdr, 64); jlDecode(hdr, 64);
    uint16_t count = le16(hdr + 8);
    for (int e = 0; e < count; e++) {
      uint8_t ent[80];
      readImage(64 + e * 80, ent, 80); jlDecode(ent, 80);
      if (le16(ent) != 50 || memcmp(ent + 64, "USR", 4)) continue;
      uint32_t sz = le32(ent + 12), stored = le32(ent + 16);
      if (sz != 73226 || stored != 73248) continue;
      usrOff = le32(ent + 8);
      static uint8_t b[512];
      uint16_t c = 0;
      for (uint32_t p = 0; p < stored; p += 512) {
        uint32_t n = min((uint32_t)512, stored - p);
        if (!readImage(usrOff + p, b, n)) break;
        for (uint32_t j = 0; j < n; j += 32) jlDecode(b + j, min((uint32_t)32, n - j), (uint16_t)(0x980F ^ ((usrOff + p + j) >> 2)));
        c = crc16(c, b, min(n, sz > p ? sz - p : 0));
        feedDog();
      }
      if (c == le16(ent + 4)) return i;
      Serial.println("ERROR: voice data in the V15 package is damaged.");
    }
  }
  if (pkgFile) pkgFile.close();
  return -1;
}

// Send one step and wait for the acknowledgement (command 0, data {0})
static int voiceStep(uint8_t cmd, const uint8_t *payload, uint16_t len) {
  rxClear();
  if (!sendFrame(cmd, payload, len)) return 1;
  uint32_t t0 = millis();
  while (millis() - t0 < 10000) {
    Rx p;
    if (!rxPop(&p, 200)) { if (midiIdx < 0) return 1; continue; }
    if (p.cmd == 0) return (p.len == 1 && p.d[0] == 0) ? 0 : 2;
  }
  return 3;
}

static bool restoreVoices() {
  static uint8_t pl[8 + 512];
  for (uint32_t bank = 0; bank < VOICE_BYTES; bank += 4096) {
    uint8_t open[5] = { 5, 0, (uint8_t)(bank >> 8), 0, 0 };
    int r = voiceStep(33, open, 5);
    for (uint32_t off = bank; r == 0 && off < bank + 4096; off += 512) {
      pl[0] = 5; pl[1] = off & 255; pl[2] = off >> 8; pl[3] = pl[4] = pl[5] = 0; pl[6] = 2; pl[7] = 0;
      if (!readVoices(off, pl + 8)) { Serial.println("ERROR: SD read error."); r = 4; break; }
      r = voiceStep(34, pl, 8 + 512);
      int pct = (off + 512) * 100 / VOICE_BYTES;
      char info[22]; snprintf(info, sizeof(info), "Bank %lu/4  %d %%", (unsigned long)(bank / 4096 + 1), pct);
      uiFlash("Writing voices ...", info, pct);
      Serial.printf("   %s\n", info);
    }
    if (r) {
      Serial.println(r == 1 ? "ERROR: connection lost." : r == 2 ? "ERROR: FM-1 rejected the voice data."
                   : r == 3 ? "ERROR: FM-1 did not answer." : "ERROR: aborted.");
      setResult(false, r == 2 ? "FM-1 rejected" : "Voices incomplete.", r == 2 ? "the voice data." : "Run Restore voices", r == 2 ? "" : "again.");
      return false;
    }
  }
  Serial.println("DONE! All 128 factory voices restored.");
  setResult(true, "DONE!", "128 factory voices", "restored.");
  return true;
}

static bool doFlash(int idx);

// Complete sequence: flash the original V15 first if needed, then write the voices
static bool doVoices() {
  char now[32];
  uiTitle = "RESTORE VOICES";
  strcpy(uiPkgName, "Original V15");
  Serial.println("\n=== Restore factory voices ===");
  uiFlash("Searching V15 ...", "", -1);
  int v15 = findV15();
  if (v15 < 0) {
    Serial.println("ERROR: no Original V15 package (ID FM-1_015) on the SD card.");
    setResult(false, "Original V15 package", "(FM-1_015) missing", "on the SD card.");
    return false;
  }
  if (pkgFile) pkgFile.close();
  if (!fm1Guard(now)) return false;
  Serial.printf("FM-1 reports: %s\n", now);
  if (strcmp(now, "FM-1_015")) {
    Serial.println("FM-1 is not on Original V15: flashing V15 first.");
    inVoices = true;
    bool ok = doFlash(v15);
    inVoices = false;
    if (!ok) return false;
    if (!askIdentity(now, 3000) || strcmp(now, "FM-1_015")) {
      if (resOk) setResult(false, "V15 written. Restart", "the FM-1, then run", "Restore voices.");
      return false;
    }
    uiTitle = "RESTORE VOICES";
    waitMs(1500);
  }
  if (findV15() != v15) { setResult(false, "Cannot read V15", "package.", ""); return false; }
  bool ok = restoreVoices();
  if (pkgFile) pkgFile.close();
  return ok;
}

// ================================================================ The actual flash sequence
static bool doFlash(int idx) {
  char product[24], now[32];
  uiTitle = "FLASHING";
  Serial.printf("\n=== Flashing: %s ===\n", pkgPath[idx]);
  uiFlash("Checking package ...", "", -1);
  if (!openPackage(idx, product, false)) {
    setResult(false, "Package damaged or", "not an FM-1 package.", "Nothing written.");
    return false;
  }
  Serial.printf("Package ok, ID %s, %lu bytes\n", product, (unsigned long)pkgImageLen);

  if (!fm1Guard(now)) return false;
  bool inLoader = strncasecmp(now, "ota-", 4) == 0;
  Serial.printf("FM-1 reports: %s%s\n", now, inLoader ? "  (already in update mode)" : "");
  bool fromForeign = !inLoader && !isStockFamily(now);

  if (!inLoader) {
    // Step 1: the running firmware checks the package and starts the loader
    Serial.println("Step 1/3: starting update, FM-1 checks the package ...");
    uiFlash("1/3 FM-1 checking ...", now, -1);
    rxClear();
    mark(11);
    bool okSend = sendRaw(UPGRADE, sizeof(UPGRADE));
    Serial.printf("   update command sent: %s\n", okSend ? "ok" : "ERROR");
    mark(12);
    int r = serve(FINISH_CHECK, 8000, false);
    if (r != 0) {
      Serial.println(r == 1 ? "ERROR: connection lost. Nothing was written."
                   : r == 2 ? "ERROR: FM-1 stopped asking (refused?). Nothing was written."
                            : "ERROR: aborted. Nothing was written.");
      if (r == 2) setResult(false, "FM-1 refused.", "Is this version", "already installed?");
      else if (r == 1) setResult(false, "Connection lost.", "Nothing written.");
      else setResult(false, "Aborted.", "Nothing written.");
      return false;
    }
    mark(13);
    Serial.println("Step 1 done. FM-1 switches to update mode ...");
    uiFlash("1/3 Update mode ...", "", -1);
    waitMs(3000);
    if (!waitForDevice(true, 30, now)) {
      Serial.println("ERROR: update loader does not respond. Replug the USB cable and start again:");
      Serial.println("        The FM-1 stays in update mode until writing is complete.");
      setResult(false, "Updater not found.", "Replug cable, then", "flash again.");
      return false;
    }
    Serial.printf("Update loader responds: %s\n", now);
  }

  // Step 2: the loader reads the whole package and writes it
  Serial.println("Step 2/3: writing firmware. DO NOT UNPLUG NOW!");
  uiFlash("2/3 Writing ...", "0 %", 0);
  rxClear();
  mark(21);
  sendRaw(UPGRADE, sizeof(UPGRADE));
  mark(22);
  int r = serve(FINISH_WRITE, 180000, true);
  if (r != 0) {
    Serial.println("ERROR while writing. The FM-1 stays in update mode.");
    Serial.println("        Just flash again (same or another package) to finish writing.");
    setResult(false, "Write error!", "FM-1 stays in update", "mode: flash again.");
    return false;
  }
  Serial.println("   writing ... 100 %");

  // Step 3: wait for the restart and compare the identity
  mark(31);
  Serial.println("Step 3/3: FM-1 restarting ...");
  uiFlash("3/3 Restarting ...", "", 100);
  waitMs(3000);
  if (!waitForDevice(false, 40, now)) {
    Serial.println("WARNING: FM-1 does not come back. Switch it off and on, then type 'i'.");
    setResult(true, "Written.", "Switch the FM-1 off", "and on again.");
    return true;
  }
  if (strcmp(now, product) == 0) {
    Serial.printf("DONE! The FM-1 now runs %s.\n", now);
    setResult(true, "DONE!", "FM-1 now runs", now);
    if (fromForeign && isStockFamily(now) && !inVoices)
      Serial.println("NOTE: coming from another firmware? If there is no sound, use 'v' (restore voices).");
    if (fromForeign && isStockFamily(now)) setResult(true, "DONE! No sound?", "Menu (bottom):", "Restore voices");
    return true;
  }
  Serial.printf("WARNING: written, but the FM-1 reports %s (expected %s).\n", now, product);
  setResult(false, "Written, but FM-1", "reports:", now);
  return false;
}

// ================================================================ Core 0: does nothing
// Everything (Serial Monitor, USB host, SD card) runs on core 1, so the two cores
// never fight over the Serial Monitor.
void setup() {
  Serial.begin(115200);
}

void loop() {
  delay(5);
}

// Read input from the Serial Monitor (on core 1, only while no job is running)
static void readCommands() {
  static char line[32];
  static int pos = 0;
  // tud_cdc_available() instead of Serial.available(): with an empty buffer Serial.available() runs the
  // USB background work on THIS core - then the IDE's "restart for upload" ends up
  // on core 1 and the Pico hangs. This way it stays on core 0 (interrupt), where it works.
  while (tud_cdc_available() > 0) {
    char c = Serial.read();
    if (c == '\r') continue;
    if (c != '\n' && pos < (int)sizeof(line) - 1) { line[pos++] = c; continue; }
    line[pos] = 0; pos = 0;
    if (!line[0]) continue;
    int n = -1;
    if (line[1] == ' ' || isdigit(line[1])) n = atoi(line + 1);
    if (!strcasecmp(line, "l")) jobType = JOB_LIST;
    else if (!strcasecmp(line, "i")) jobType = JOB_INFO;
    else if (!strcasecmp(line, "yes") || !strcasecmp(line, "ja")) jobType = JOB_FLASH;
    else if (!strcasecmp(line, "v")) jobType = JOB_VOICES;
    else if (!strcasecmp(line, "b")) jobType = JOB_BACKUP;
    else if (!strcasecmp(line, "u")) jobType = JOB_VBUS;
    else if (!strcasecmp(line, "r")) jobType = JOB_BKLIST;
    else if ((line[0] == 'r' || line[0] == 'R') && n >= 1) { jobArg = n - 1; jobType = JOB_BKPREP; }
    else if ((line[0] == 'p' || line[0] == 'P') && n >= 1) { jobArg = n - 1; jobType = JOB_CHECK; }
    else if ((line[0] == 'f' || line[0] == 'F') && n >= 1) { jobArg = n - 1; jobType = JOB_PREPARE; }
    else { Serial.println("Unknown. Commands: l, i, p <no>, f <no>, v, b, r [no], u, yes"); jobType = JOB_NONE; }
    jobBusy = true;
    return;
  }
}


// ================================================================ On-device UI (display + buttons)
enum { UI_MENU, UI_CONFIRM, UI_RESULT, UI_BKLIST };
static int usbDp = 0;   // GP number of the D+ line (16 or 17)
static bool usbSwapped = false;   // after a swap restart, do not swap again
static bool usbStuck = false;     // FM-1 hangs (pull-up present, but no enumeration)
static int vbusTries = 0;         // automatic power off/on attempts since the last enumeration
static char resetInfo[64] = "power on";

// Switch the FM-1 power off and on again (like pulling the cable). The FM-1 then resets its
// USB part and enumerates again. Needs the transistor board on GP14.
static void fm1PowerCycle(const char *why) {
  Serial.printf("FM-1 USB reset by power cycle (%s).\n", why);
  if (oledAddr) { oledClear(); oledCenter(3, "Restarting FM-1 USB"); oledCenter(4, "..."); oledShow(); }
  digitalWrite(PIN_VBUS, LOW);
  for (uint32_t t0 = millis(); millis() - t0 < 1200; ) pump();
  digitalWrite(PIN_VBUS, HIGH);
  for (uint32_t t0 = millis(); millis() - t0 < 300; ) pump();
}
static int uiState = UI_MENU, uiSel = 3, uiTop = 0;   // 0..2 fixed entries, from 3 on = firmwares
static char devIdent[32] = "";           // last identity reported by the FM-1
static uint32_t identMount = 0xFFFFFFFF; // mountCount that devIdent belongs to
static char confProduct[24] = "";

// Display name: without folder and without ".fwsc"
static void pkgName(int i, char *out, int max) {
  const char *p = strrchr(pkgPath[i], '/');
  p = p ? p + 1 : pkgPath[i];
  int n = strlen(p);
  if (n > 5 && !strcasecmp(p + n - 5, ".fwsc")) n -= 5;
  if (n > max) n = max;
  memcpy(out, p, n); out[n] = 0;
}

#include "backup.h"

// Buttons: pressed = LOW. Returns 1 on a new press, repeats up/down while held.
static int btnEvent() {
  static uint8_t last[3] = {1, 1, 1};
  static uint32_t tDown[3] = {0, 0, 0}, tRep[3] = {0, 0, 0};
  const uint8_t pins[3] = {PIN_BTN_UP, PIN_BTN_DOWN, PIN_BTN_OK};
  uint32_t now = millis();
  for (int i = 0; i < 3; i++) {
    uint8_t v = digitalRead(pins[i]);
    if (v != last[i] && now - tDown[i] > 30) {          // debounced
      last[i] = v; tDown[i] = now; tRep[i] = now + 450;
      if (v == LOW) return i + 1;                        // 1 = up, 2 = down, 3 = OK
    } else if (v == LOW && i < 2 && (int32_t)(now - tRep[i]) >= 0) {
      tRep[i] = now + 120;
      return i + 1;
    }
  }
  return 0;
}

#define MENU_FIX 3   // fixed entries at the top: 0 BACKUP, 1 RESTORE BACKUP, 2 RESTORE VOICES
static const char *menuFix[MENU_FIX] = { "* BACKUP FM-1 *", "* RESTORE BACKUP *", "* RESTORE VOICES *" };
enum { CONF_FLASH, CONF_VOICES, CONF_BACKUP, CONF_RESTORE };
static int confKind = CONF_FLASH, uiBk = 0, uiBkTop = 0;
static int confStage = 0;    // 1 = second confirmation for an old-chip-only firmware

static void drawHeader(const char *title) {
  char line[22];
  oledText(0, 0, title);
  if (midiIdx < 0) {   // state of the USB lines for troubleshooting: D+ pin, then levels GP16 GP17
    if (usbStuck) strcpy(line, "Replug FM-1 cable!");
    else snprintf(line, sizeof(line), "no FM-1 D+%d %d%d%s", usbDp, PAD_IN(16), PAD_IN(17), usbSwapped ? " S" : "");
    oledText(1, 0, line);
  }
  else {
    if (devFlash) snprintf(line, sizeof(line), "FM-1:%.11s %s", devIdent[0] ? devIdent : "...", devFlash == FLASH_NEW ? "new" : "old");
    else snprintf(line, sizeof(line), "FM-1: %s", devIdent[0] ? devIdent : "...");
    oledText(1, 0, line);
  }
}

static void drawMenu() {
  if (!oledAddr) return;
  oledClear();
  char line[22];
  snprintf(line, sizeof(line), "SwapNation   %2d FW", pkgCount);
  drawHeader(line);
  if (!sdReady) { oledCenter(4, "No SD card!"); oledShow(); return; }
  int items = MENU_FIX + pkgCount;
  if (uiSel < uiTop) uiTop = uiSel;
  if (uiSel > uiTop + 5) uiTop = uiSel - 5;
  for (int r = 0; r < 6 && uiTop + r < items; r++) {
    int i = uiTop + r;
    char name[21];
    if (i < MENU_FIX) strcpy(name, menuFix[i]);
    else pkgName(i - MENU_FIX, name, 20);
    snprintf(line, sizeof(line), "%c%s", i == uiSel ? '>' : ' ', name);
    oledText(2 + r, 0, line);
    if (i == uiSel) oledInvertRow(2 + r);
  }
  if (uiTop < MENU_FIX) {   // separator between the fixed entries and the firmwares
    int row = 2 + MENU_FIX - 1 - uiTop;
    for (int x = 0; x < 128; x += 2) fb[row * 128 + x] |= 0x80;
  }
  if (!pkgCount && uiTop + 6 > MENU_FIX) oledText(2 + MENU_FIX - uiTop, 0, " (no .fwsc files)");
  oledShow();
}

static void drawBkList() {
  if (!oledAddr) return;
  oledClear();
  char line[22];
  snprintf(line, sizeof(line), "Restore backup  %2d", bkCount);
  drawHeader(line);
  int items = 1 + bkCount;
  if (uiBk < uiBkTop) uiBkTop = uiBk;
  if (uiBk > uiBkTop + 5) uiBkTop = uiBk - 5;
  for (int r = 0; r < 6 && uiBkTop + r < items; r++) {
    int i = uiBkTop + r;
    char name[21];
    if (i == 0) strcpy(name, "< back");
    else { int l = strlen(bkList[i - 1]) - 5; snprintf(name, sizeof(name), "%.*s", min(l, 20), bkList[i - 1]); }
    snprintf(line, sizeof(line), "%c%s", i == uiBk ? '>' : ' ', name);
    oledText(2 + r, 0, line);
    if (i == uiBk) oledInvertRow(2 + r);
  }
  if (!bkCount) oledText(3, 0, " (no backups yet)");
  oledShow();
}

static void drawConfirm() {
  if (!oledAddr) return;
  oledClear();
  char name[22], line[22];
  snprintf(line, sizeof(line), "now: %s", devIdent[0] ? devIdent : "?");
  if (confKind == CONF_VOICES) {
    oledCenter(0, "Restore the 128");
    oledCenter(1, "factory voices?");
    oledText(2, 0, line);
    if (strcmp(devIdent, "FM-1_015")) {   // a different firmware is installed: warn clearly that it will be replaced
      oledText(3, 0, "!! This REPLACES the", true);
      oledText(4, 0, "firmware with the");
      oledText(5, 0, "Original V15 + voices");
    } else oledText(4, 0, "Overwrites 4 banks.");
  } else if (confKind == CONF_BACKUP) {
    oledCenter(0, "Back up the FM-1");
    oledCenter(1, "to the SD card?");
    oledText(3, 0, line);
    oledText(4, 0, "Saves songs, sounds");
    oledText(5, 0, "and samples.");
  } else if (confKind == CONF_RESTORE) {
    oledCenter(0, "Restore backup?");
    oledCenter(1, "Overwrites FM-1 data!");
    int l = strlen(bkList[uiBk - 1]) - 5;
    snprintf(name, sizeof(name), "%.*s", min(l, 21), bkList[uiBk - 1]); oledText(3, 0, name);
    oledText(4, 0, line);
    oledText(5, 0, "Stop playback first.");
  } else if (chipSupport(confProduct) == 1 && devFlash == FLASH_NEW) {
    oledCenter(0, "!! NOT POSSIBLE !!");
    oledText(2, 0, "This firmware only");
    oledText(3, 0, "knows the OLD flash");
    oledText(4, 0, "chip. This FM-1 has");
    oledText(5, 0, "the new one.");
    oledCenter(7, "Any key = back");
    oledShow();
    return;
  } else if (confStage == 1) {
    oledCenter(0, "!! OLD CHIP ONLY !!");
    oledText(1, 0, "Only for the first");
    oledText(2, 0, "FM-1s (Puya flash).");
    oledText(3, 0, "Newer FM-1: no saves,");
    oledText(4, 0, "updates may fail.");
    oledText(5, 0, "Unsure? See docs.");
    oledText(6, 0, "OK   = flash anyway");
    oledText(7, 0, "^/v  = back");
    oledShow();
    return;
  } else {
    oledCenter(0, "Flash this");
    oledCenter(1, "firmware?");
    pkgName(uiSel - MENU_FIX, name, 21); oledText(2, 0, name);
    char nl[22]; snprintf(nl, sizeof(nl), "new: %s", confProduct); oledText(3, 0, nl);
    oledText(4, 0, line);
    if (devIdent[0] && !isStockFamily(devIdent)) {
      if (!strcmp(confProduct, "FM-1_015")) oledText(5, 0, "+ restores voices");
      else if (isStockFamily(confProduct)) oledText(5, 0, "Silent?Restore voices");
    }
    if (chipSupport(confProduct) == 1 && devFlash != FLASH_OLD) { oledClearRow(5); oledText(5, 0, "! First FM-1s only", true); }
  }
  oledText(6, 0, confKind == CONF_FLASH ? "OK   = flash" : "OK   = start");
  oledText(7, 0, "^/v  = back");
  oledShow();
}

static void drawResult() {
  if (!oledAddr) return;
  oledClear();
  oledCenter(0, resOk ? "*** OK ***" : "!!! ATTENTION !!!");
  oledText(2, 0, res1); oledText(3, 0, res2); oledText(4, 0, res3);
  oledCenter(7, "Any key = continue");
  oledShow();
}

static void message(const char *a, const char *b = "") {
  if (!oledAddr) return;
  oledClear(); oledCenter(3, a); oledCenter(4, b); oledShow();
}

static bool needFm1() {
  if (midiIdx >= 0 && devIdent[0] && !isFm1Ident(devIdent)) {
    setResult(false, "Not an FM-1!", devIdent, "SwapNation is for FM-1.");
    uiState = UI_RESULT;
    return false;
  }
  if (midiIdx >= 0) return true;
  if (usbStuck) setResult(false, "FM-1 not responding.", "Unplug the FM-1", "cable and plug it in.");
  else setResult(false, "No FM-1 connected.", "Switch it on and", "plug it in.");
  uiState = UI_RESULT;
  return false;
}

// Watches the USB lines while no FM-1 is enumerated (evaluated every 2.5 s):
//  - pull-up on the "wrong" line          -> FM-1 on swapped lines: restart once with the lines swapped.
//  - pull-up on D+, but no enumeration    -> FM-1 hangs: power off/on (max. 2x), then a hint.
//  - both lines low (no device, or the FM-1 is stuck so badly that it does not show up at all)
//    -> after 5 s exactly one power off/on; then quiet until an FM-1 has enumerated again.
static void usbPinWatch() {
  static uint32_t t0 = 0, n = 0, swp = 0, att = 0, none = 0, noneWin = 0;
  if (midiIdx >= 0 || !usbDp) { t0 = millis(); n = swp = att = none = noneWin = 0; return; }
  int other = usbDp == 16 ? 17 : 16;
  int d = PAD_IN(usbDp), o = PAD_IN(other);
  n++;
  if (o && !d) swp++;
  else if (d && !o) att++;
  else if (!d && !o) none++;
  if (millis() - t0 < 2500) return;
  bool many = n > 50;
  if (many && swp * 10 > n * 6 && !usbSwapped) {
    Serial.printf("FM-1 seen on GP%d: restarting with swapped USB lines.\n", other);
    if (oledAddr) { oledClear(); oledCenter(3, "FM-1 found,"); oledCenter(4, "restarting ..."); oledShow(); }
    watchdog_hw->scratch[5] = 0xD7D70000UL | other;
    delay(300);
    watchdog_reboot(0, 0, 10);
    while (true) {}
  }
  if (many && att * 10 > n * 8) {          // device present, but does not enumerate
    noneWin = 0;
    if (vbusTries < 2) { vbusTries++; fm1PowerCycle("FM-1 attached but not answering"); usbStuck = false; }
    else usbStuck = true;
  } else if (many && none * 10 > n * 8) {  // nothing to see
    usbStuck = false;
    if (++noneWin == 2 && vbusTries == 0) { vbusTries++; fm1PowerCycle("no FM-1 visible"); }
  }
  t0 = millis(); n = swp = att = none = 0;
}

// Called on core 1 while no job is running
static void uiTick() {
  usbPinWatch();
  if (midiIdx >= 0) { usbStuck = false; vbusTries = 0; }
  static uint32_t lastDraw = 0, lastAsk = 0;
  static bool dirty = true;
  // Ask the FM-1 for its identity after every enumeration (and again every 3 s while there is no answer)
  // At most 3 attempts per enumeration: every query blocks the buttons for up to 1.5 s
  static int identTries = 0;
  if (midiIdx >= 0 && identMount != mountCount) identTries = 0;
  if (midiIdx >= 0 && (identMount != mountCount || (!devIdent[0] && identTries < 3 && millis() - lastAsk > 3000))) {
    identMount = mountCount; lastAsk = millis(); identTries++;
    if (!askIdentity(devIdent, 1500)) devIdent[0] = 0;
    dirty = true;
  }
  if (midiIdx < 0 && devIdent[0]) { devIdent[0] = 0; devFlash = 0; dirty = true; }

  int ev = btnEvent();
  if (ev) {
    dirty = true;
    if (uiState == UI_RESULT) { uiState = UI_MENU; identMount = 0xFFFFFFFF; }
    else if (uiState == UI_CONFIRM) {
      bool chipBlock = confKind == CONF_FLASH && chipSupport(confProduct) == 1 && devFlash == FLASH_NEW;
      bool needSecond = confKind == CONF_FLASH && chipSupport(confProduct) == 1 && devFlash != FLASH_OLD && confStage == 0;
      if (chipBlock) { uiState = UI_MENU; }
      else if (ev == 3 && needSecond) { confStage = 1; }
      else if (ev == 3) {
        jobBusy = true;
        if (confKind == CONF_BACKUP) doBackup();
        else if (confKind == CONF_RESTORE) doRestore(uiBk - 1);
        else {
          bool v15Fresh = confKind == CONF_FLASH && !strcmp(confProduct, "FM-1_015") && devIdent[0] && !isStockFamily(devIdent);
          if (confKind == CONF_VOICES || v15Fresh) doVoices();   // V15 over a foreign firmware: restore the voices as well
          else { char nm[22]; pkgName(uiSel - MENU_FIX, nm, 21); strcpy(uiPkgName, nm); doFlash(uiSel - MENU_FIX); }
        }
        if (pkgFile) pkgFile.close();
        digitalWrite(PIN_LED, LOW);
        jobBusy = false;
        uiState = UI_RESULT;
        identMount = 0xFFFFFFFF;
      } else uiState = confKind == CONF_RESTORE ? UI_BKLIST : UI_MENU;
    } else if (uiState == UI_BKLIST) {
      int items = 1 + bkCount;
      if (ev == 1) uiBk = (uiBk + items - 1) % items;
      if (ev == 2) uiBk = (uiBk + 1) % items;
      if (ev == 3) {
        if (uiBk == 0) uiState = UI_MENU;
        else if (needFm1()) { confKind = CONF_RESTORE; uiState = UI_CONFIRM; confStage = 0; }
      }
    } else {   // menu
      int items = MENU_FIX + pkgCount;
      if (ev == 1) uiSel = (uiSel + items - 1) % items;
      if (ev == 2) uiSel = (uiSel + 1) % items;
      if (ev == 3 && uiSel == 0) { if (needFm1()) { confKind = CONF_BACKUP; uiState = UI_CONFIRM; confStage = 0; } }
      else if (ev == 3 && uiSel == 1) { message("Reading SD card ..."); scanBackups(); uiBk = bkCount ? 1 : 0; uiBkTop = 0; uiState = UI_BKLIST; }
      else if (ev == 3 && uiSel == 2) { if (needFm1()) { confKind = CONF_VOICES; uiState = UI_CONFIRM; confStage = 0; } }
      else if (ev == 3) {
        message("Checking package ...");
        confKind = CONF_FLASH;
        if (!openPackage(uiSel - MENU_FIX, confProduct, false)) {
          setResult(false, "Package damaged or", "not an FM-1 package.", "Download it again.");
          uiState = UI_RESULT;
        } else if (needFm1()) { uiState = UI_CONFIRM; confStage = 0; }
        if (pkgFile) pkgFile.close();
      }
    }
  }
  if (dirty || millis() - lastDraw > 2000) {
    if (uiState == UI_MENU) drawMenu();
    else if (uiState == UI_BKLIST) drawBkList();
    else if (uiState == UI_CONFIRM) drawConfirm();
    else drawResult();
    lastDraw = millis(); dirty = false;
  }
}

// ================================================================ Core 1: USB host, SD card, sequences
void setup1() {
  pinMode(PIN_VBUS, OUTPUT); digitalWrite(PIN_VBUS, LOW);   // only power the FM-1 once the station is ready
  pinMode(PIN_LED, OUTPUT);
  pinMode(PIN_BTN_UP, INPUT_PULLUP); pinMode(PIN_BTN_DOWN, INPUT_PULLUP); pinMode(PIN_BTN_OK, INPUT_PULLUP);
  bool dogReset = watchdog_enable_caused_reboot();   // real hangs only, not uploading
  if (oledBegin()) { oledClear(); oledCenter(0, "FM-1 firmware"); oledLogoAt(2, LOGO); oledCenter(7, "starting ..."); oledShow(); }
  uint32_t lastStep = watchdog_hw->scratch[2], lastCount = watchdog_hw->scratch[3];
  // Without a laptop there is no Serial Monitor: wait 1.5 s at most
  for (uint32_t t0 = millis(); !Serial && millis() - t0 < 1500; ) delay(10);
  delay(200);
  Serial.println("\n=== SwapNation ===");
  Serial.println("Commands: l = list, i = ask FM-1, p <no> = check package, f <no> = flash,");
  Serial.println("          v = restore factory voices (needs Original V15 package on the card)");
  Serial.println("          b = back up the FM-1, r = list backups, r <no> = restore backup");
  Serial.println("          u = switch FM-1 power off and on (USB reset)");
  if (dogReset) {
    snprintf(resetInfo, sizeof(resetInfo), "HANG (watchdog), last step %lu%s, requests %lu",
             (unsigned long)(lastStep & 0xFFF), (lastStep & 0x1000) ? " sending" : "", (unsigned long)lastCount);
    Serial.printf("!!! The Pico had hung and was restarted: %s\n", resetInfo);
    if (oledAddr) { oledClearRow(7); oledCenter(7, "restarted after hang"); oledShow(); delay(1500); }
  } else if (watchdog_caused_reboot()) strcpy(resetInfo, "restart by the station itself");
  mark(0); count(0);
  uint32_t hz = clock_get_hz(clk_sys);
  if (hz % 12000000UL) {
    Serial.printf("ERROR: CPU clock %lu Hz. Tools -> CPU Speed 120 or 240 MHz!\n", (unsigned long)hz);
    while (true) delay(100);
  }
  // Detect D+: a connected FM-1 pulls its D+ line high. If it starts together with the
  // station (power bank), it may only show up after seconds -> wait up to 4 s. If usbPinWatch()
  // noticed swapped lines before, the correct line is stored in scratch[5].
  // The FM-1 has its own battery and keeps running when the station restarts. It then hangs
  // in the old USB connection. A USB bus reset (both lines pulled to ground for 50 ms,
  // as every computer sends it) makes it enumerate again.
  pinMode(16, OUTPUT); pinMode(17, OUTPUT);
  digitalWrite(16, LOW); digitalWrite(17, LOW);
  delay(50);
  pinMode(16, INPUT_PULLDOWN); pinMode(17, INPUT_PULLDOWN);
  delay(300);
  digitalWrite(PIN_VBUS, HIGH);   // now the FM-1 gets power and enumerates fresh
  uint32_t forced = watchdog_hw->scratch[5];
  watchdog_hw->scratch[5] = 0;
  int dp = 16;
  if ((forced & 0xFFFFFF00UL) == 0xD7D70000UL && ((forced & 255) == 16 || (forced & 255) == 17)) {
    dp = forced & 255;
    usbSwapped = true;
    Serial.printf("USB lines: using GP%d as D+ (detected after restart).\n", dp);
  } else {
    if (oledAddr) { oledClearRow(7); oledCenter(7, "waiting for FM-1 ..."); oledShow(); }
    for (uint32_t t0 = millis(); millis() - t0 < 4000; delay(20)) {
      int lv16 = digitalRead(16), lv17 = digitalRead(17);
      if (lv16 != lv17) { delay(50); if (digitalRead(16) == lv16 && digitalRead(17) == lv17) { dp = lv17 ? 17 : 16; break; } }
    }
  }
  usbDp = dp;
  pio_usb_configuration_t cfg = PIO_USB_DEFAULT_CONFIG;
  if (dp == 17) { cfg.pin_dp = 17; cfg.pinout = PIO_USB_PINOUT_DMDP; }
  else { cfg.pin_dp = 16; cfg.pinout = PIO_USB_PINOUT_DPDM; }
  cfg.tx_ch = dma_claim_unused_channel(true);
  dma_channel_unclaim(cfg.tx_ch);
  USBHost.configure_pio_usb(1, &cfg);
  USBHost.begin(1);
  Serial.printf("USB host running (D+ on GP%d).\n", cfg.pin_dp);
  if (sdBegin()) { Serial.println("SD card ok. 'l' lists the firmwares."); pkgCount = 0; scanDir("/"); scanDir("/FW"); scanDir("/Firmwares"); }
  else Serial.println("SD card not found!");
  Serial.printf("Display: %s\n", oledAddr ? "found" : "not found (check GP4/GP5)");
  watchdog_enable(8000, true);   // if core 1 hangs for more than 8 s, the Pico restarts
  wdMagic = watchdog_hw->scratch[4];
}

void loop1() {
  pump();
  if (!jobBusy) { readCommands(); if (!jobBusy) { uiTick(); return; } }
  int job = jobType, arg = jobArg;
  char product[24], now[32];

  if (job == JOB_LIST || job == JOB_CHECK || job == JOB_PREPARE) {
    if (!sdBegin()) { Serial.println("SD card not found."); jobBusy = false; return; }
    if (job == JOB_LIST || pkgCount == 0) { pkgCount = 0; scanDir("/"); scanDir("/FW"); scanDir("/Firmwares"); }
  }

  switch (job) {
    case JOB_LIST:
      Serial.printf("%d firmware(s) on the card:\n", pkgCount);
      for (int i = 0; i < pkgCount; i++) {
        File f = SD.open(pkgPath[i]);
        Serial.printf("  %2d  %-40s %4lu KB\n", i + 1, pkgPath[i], f ? (unsigned long)(f.size() / 1024) : 0UL);
        if (f) f.close();
      }
      break;

    case JOB_INFO:
      Serial.printf("Station: last start = %s; D+ on GP%d%s; FM-1 power %s\n", resetInfo, usbDp,
                    usbSwapped ? " (swapped)" : "", digitalRead(PIN_VBUS) ? "on" : "off");
      if (midiIdx < 0) Serial.printf("No FM-1 connected. USB lines GP16/GP17: pad %d%d (gpio_get %d%d)\n", PAD_IN(16), PAD_IN(17), gpio_get(16), gpio_get(17));
      else if (askIdentity(now, 1500)) {
        Serial.printf("FM-1 reports: %s%s\n", now, strncasecmp(now, "ota-", 4) == 0 ? "  (update mode!)" : "");
        Serial.print("Identity reply:");
        for (int k = 0; k < 27; k++) Serial.printf(" %02X", identRaw[k]);
        Serial.println();
        if (devFlash) Serial.printf("Flash chip: 0x%06lX (%s)\n", (unsigned long)devFlash, devFlash == FLASH_NEW ? "new UC25HQ80" : "old Puya P25Q80");
        else Serial.println("Flash chip: not reported by this firmware");
      }
      else Serial.println("FM-1 not responding.");
      break;

    case JOB_CHECK:
    case JOB_PREPARE:
      preparedIdx = -1;
      if (arg < 0 || arg >= pkgCount) { Serial.println("No such number ('l' shows the list)."); break; }
      Serial.printf("Checking %s ...\n", pkgPath[arg]);
      if (!openPackage(arg, product, true)) break;
      Serial.printf("Package ok. ID after flashing: %s\n", product);
      { int cs = chipSupport(product);
        Serial.printf("Flash chips supported: %s\n", chipText(cs));
        if (cs == 1) Serial.println("!! This firmware only knows the OLD flash chip (0x856014). On FM-1s with the newer chip (0xB36014) it cannot save, and later updates often fail.");
        if (job == JOB_PREPARE) {
          if (midiIdx < 0 || !askIdentity(now, 1500)) { Serial.println("But: no FM-1 responding."); break; }
          if (!isFm1Ident(now)) { Serial.printf("STOP: the connected device reports \"%s\" - not an FM-1.\n", now); break; }
          Serial.printf("FM-1 currently runs: %s\n", now);
          if (devFlash) Serial.printf("FM-1 reports flash chip 0x%06lX (%s)\n", (unsigned long)devFlash, devFlash == FLASH_NEW ? "new" : "old");
          if (cs == 1 && devFlash == FLASH_NEW) { Serial.println("NOT flashing: this firmware does not support the flash chip of this FM-1."); break; }
          if (cs == 1 && !devFlash) Serial.println("!! The FM-1 does not report its flash chip. Only continue if it has the OLD chip (check with M-Flasher).");
        } }
      if (job == JOB_PREPARE) {
        Serial.println(">>> Type \"yes\" to flash. Anything else cancels. <<<");
        preparedIdx = arg;
      }
      break;

    case JOB_VBUS:
      fm1PowerCycle("command u");
      break;

    case JOB_BACKUP:
      if (!sdBegin()) { Serial.println("SD card not found."); break; }
      if (pkgCount == 0) { scanDir("/"); scanDir("/FW"); scanDir("/Firmwares"); }
      doBackup();
      break;

    case JOB_BKLIST:
      if (!sdBegin()) { Serial.println("SD card not found."); break; }
      scanBackups();
      Serial.printf("%d backup(s) in /Backups:\n", bkCount);
      for (int i = 0; i < bkCount; i++) Serial.printf("  %2d  %s\n", i + 1, bkList[i]);
      break;

    case JOB_BKPREP:
      if (!sdBegin()) { Serial.println("SD card not found."); break; }
      scanBackups();
      if (arg < 0 || arg >= bkCount) { Serial.println("No such backup ('r' shows the list)."); break; }
      Serial.printf("Restore %s? This overwrites data on the FM-1. Stop playback first.\n", bkList[arg]);
      Serial.println(">>> Type \"yes\" to start. Anything else cancels. <<<");
      preparedIdx = -10 - arg;
      break;

    case JOB_VOICES:
      Serial.println("Restores the 128 factory voices.");
      if (devIdent[0] && strcmp(devIdent, "FM-1_015"))
        Serial.printf("!! The FM-1 runs %s: it will be REPLACED by the Original V15 firmware first.\n", devIdent);
      Serial.println("All 4 voice banks are overwritten.");
      Serial.println(">>> Type \"yes\" to start. Anything else cancels. <<<");
      preparedIdx = -2;
      break;

    case JOB_FLASH:
      if (preparedIdx <= -10) {
        int b = -10 - preparedIdx; preparedIdx = -1;
        doRestore(b);
        break;
      }
      if (preparedIdx == -2) {
        preparedIdx = -1;
        if (!sdBegin()) { Serial.println("SD card not found."); break; }
        doVoices();
        digitalWrite(PIN_LED, LOW);
        break;
      }
      if (preparedIdx < 0) { Serial.println("Type \"f <no>\" first."); break; }
      arg = preparedIdx; preparedIdx = -1;
      doFlash(arg);
      if (pkgFile) pkgFile.close();
      digitalWrite(PIN_LED, LOW);
      break;
  }
  if (job == JOB_NONE || job == JOB_LIST || job == JOB_INFO) {
    if (preparedIdx != -1) Serial.println("(cancelled)");
    preparedIdx = -1;
  }
  jobBusy = false;
}

// ================================================================ TinyUSB callbacks (run inside pump() on core 1)
void tuh_midi_mount_cb(uint8_t idx, const tuh_midi_mount_cb_t *m) {
  (void)m;
  midiIdx = idx;
  mountCount++;
  Serial.println("[USB] FM-1 connected");
}

void tuh_midi_umount_cb(uint8_t idx) {
  if (midiIdx == idx) midiIdx = -1;
  mountCount++;
  Serial.println("[USB] FM-1 disconnected");
}

void tuh_midi_rx_cb(uint8_t idx, uint32_t xferred_bytes) {
  (void)xferred_bytes;
  static uint8_t sx[640];
  static size_t sxLen = 0;
  static bool inSx = false;
  uint8_t cable = 0, buf[64];
  while (true) {
    uint32_t n = tuh_midi_stream_read(idx, &cable, buf, sizeof(buf));
    if (n == 0) break;
    for (uint32_t i = 0; i < n; i++) {
      uint8_t c = buf[i];
      if (c == 0xF0) { inSx = true; sxLen = 0; }
      if (!inSx) continue;
      if (sxLen < sizeof(sx)) sx[sxLen++] = c;
      if (c == 0xF7) {
        inSx = false;
        if (sxLen >= 6 && sx[1] == 0x7D) {   // only editor replies ("FL"/"FM"), the newest one wins
          if (sx[2] == 'F' && (sx[3] == 'L' || sx[3] == 'M')) { memcpy(sxBox, sx, sxLen); sxBoxLen = sxLen; }
          continue;
        }
        uint8_t next = (rxHead + 1) & 15;
        if (next == rxTail) continue;   // queue full: drop
        Rx &slot = rxq[rxHead];
        if (parseFrame(sx, sxLen, &slot.cmd, slot.d, &slot.len, sizeof(slot.d))) rxHead = next;
      }
    }
  }
}
