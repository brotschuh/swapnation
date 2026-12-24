// backup.h - backup and restore of projects, presets, voices and samples
//
// Two firmware families speak a protocol that allows reading and writing their memory:
//
//  * Felucca family (Felucca, SLOOP, ...): frames F0 7D 46 4C <cmd> <args> F7 ("FL").
//      1 INFO, 34 BK_LIST, 35 BK_GET, 36 BK_PUT; samples are restored with 11 SMP_BEGIN, 12 SMP_WRITE,
//      13 SMP_END, 14 SMP_ERASE. Numbers u35 (5 x 7 bits), data "pack7" (groups of 7 + a byte with the
//      top bits). See SLOOP web/EDITOR_PROTOCOL.md. The file uses the SLOOP editor's format
//      ("sloop-backup", JSON with base64), so the web editor can read it as well.
//
//  * FM1-Open family (Ouroloops, fm1-sampler, ...): frames F0 7D 46 4D 02 <cmd> <token lo/hi>
//      <data as bit stream> <checksum> F7 ("FM"). Reply: cmd | 64, first byte = status.
//      1/2 read file, 3/4/5 write file, 6 cancel, 11/15 read samples, 12-14/16 write samples.
//      Backed up are the working project, the 4 voice banks and the sample bank (format
//      "fm1open-backup", station only).
//
// Files are stored in /Backups on the SD card.

// ---------------------------------------------------------------- Helpers
static uint32_t crc32z(uint32_t c, const uint8_t *b, uint32_t n) {   // zlib CRC-32, c starts at 0
  c = ~c;
  while (n--) { c ^= *b++; for (int k = 0; k < 8; k++) c = (c >> 1) ^ (0xEDB88320UL & (0 - (c & 1))); }
  return ~c;
}

static uint8_t bkBuf[640];          // shared data buffer
static int bkErr = 0;               // last error code for the display
static char bkInfo[48] = "";        // firmware name (Felucca: INFO text, Open: identity)
static char bkFile[64] = "";        // path of the file written / selected last

// Wait for a 7D SysEx with a matching header (h2,h3 = 'F','L' or 'F','M'; cmd at position pos)
static int sxWait(uint8_t h3, uint8_t cmd, int pos, uint32_t ms, uint8_t *out) {
  uint32_t t0 = millis();
  while (millis() - t0 < ms) {
    pump();
    if (midiIdx < 0) return -1;
    uint16_t n = sxBoxLen;
    if (!n) continue;
    bool match = n > (uint16_t)pos + 1 && sxBox[2] == 'F' && sxBox[3] == h3 && sxBox[pos] == cmd;
    if (match) memcpy(out, sxBox, n);
    sxBoxLen = 0;
    if (match) return n;
  }
  return 0;
}

// ================================================================ Felucca family
static int flPack(const uint8_t *b, int n, uint8_t *o) {     // pack7: group = top bits + 7 bytes
  int k = 0;
  for (int i = 0; i < n; i += 7) {
    int g = min(7, n - i); uint8_t top = 0;
    for (int j = 0; j < g; j++) top |= ((b[i + j] >> 7) & 1) << j;
    o[k++] = top;
    for (int j = 0; j < g; j++) o[k++] = b[i + j] & 127;
  }
  return k;
}
static int flUnpack(const uint8_t *a, int n, uint8_t *o) {
  int k = 0;
  for (int i = 0; i < n; i += 8) {
    uint8_t top = a[i];
    for (int j = 0; j < 7 && i + 1 + j < n; j++) o[k++] = a[i + 1 + j] | (((top >> j) & 1) << 7);
  }
  return k;
}
static void u35(uint8_t *p, uint32_t v) { for (int k = 0; k < 5; k++) { p[k] = v & 127; v >>= 7; } }
static uint32_t u35r(const uint8_t *p) { uint32_t v = 0; for (int k = 4; k >= 0; k--) v = (v << 7) | p[k]; return v; }

// Send a request, reply (from byte 5, i.e. without F0 7D 46 4C cmd) into rep; length or -1
static uint8_t flRep[640];
static int flAsk(uint8_t cmd, const uint8_t *args, int n, uint32_t ms, int retries = 2) {
  static uint8_t msg[600];
  msg[0] = 0xF0; msg[1] = 0x7D; msg[2] = 'F'; msg[3] = 'L'; msg[4] = cmd;
  memcpy(msg + 5, args, n); msg[5 + n] = 0xF7;
  for (int a = 0; a <= retries; a++) {
    sxBoxLen = 0;
    if (!sendRaw(msg, n + 6)) return -1;
    int r = sxWait('L', cmd, 4, ms, bkBuf);
    if (r < 0) return -1;
    if (r > 0) { int m = r - 6; memcpy(flRep, bkBuf + 5, m); return m; }
  }
  return -1;
}

// Does a Felucca firmware with backup support answer? Name into bkInfo.
static bool flDetect() {
  int n = flAsk(1, nullptr, 0, 700, 1);
  if (n <= 0) return false;
  int k = 0;
  while (k < n && flRep[k] && k < (int)sizeof(bkInfo) - 1) { bkInfo[k] = flRep[k]; k++; }
  bkInfo[k] = 0;
  n = flAsk(34, nullptr, 0, 3000, 0);   // BK_LIST
  return n >= 2 && flRep[0] == 0;
}

// --- base64 write / read
static const char B64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
struct B64W { File *f; uint8_t q[3]; int n = 0; char line[256]; int l = 0;
  void flush() { if (l) { f->write((const uint8_t *)line, l); l = 0; } }
  void put(char c) { line[l++] = c; if (l == sizeof(line)) flush(); }
  void byte(uint8_t b) { q[n++] = b; if (n == 3) { put(B64[q[0] >> 2]); put(B64[((q[0] & 3) << 4) | (q[1] >> 4)]);
      put(B64[((q[1] & 15) << 2) | (q[2] >> 6)]); put(B64[q[2] & 63]); n = 0; } }
  void end() { if (n == 1) { put(B64[q[0] >> 2]); put(B64[(q[0] & 3) << 4]); put('='); put('='); }
    if (n == 2) { put(B64[q[0] >> 2]); put(B64[((q[0] & 3) << 4) | (q[1] >> 4)]); put(B64[(q[1] & 15) << 2]); put('='); }
    n = 0; flush(); }
};
struct B64R { File *f; uint8_t out[3]; int have = 0, at = 0; bool done = false;
  int val(int c) { const char *p = c ? strchr(B64, c) : nullptr; return p ? p - B64 : -1; }
  bool refill() {
    int v[4], k = 0;
    while (k < 4) { int c = f->read(); if (c < 0 || c == '"') { done = true; return false; }
      if (c == '=') { v[k++] = -2; continue; } int x = val(c); if (x >= 0) v[k++] = x; }
    out[0] = (v[0] << 2) | (v[1] >> 4); have = 1;
    if (v[2] >= 0) { out[1] = ((v[1] & 15) << 4) | (v[2] >> 2); have = 2; }
    if (v[3] >= 0) { out[2] = ((v[2] & 3) << 6) | v[3]; have = 3; }
    at = 0; return true;
  }
  int read(uint8_t *b, int n) { int k = 0; while (k < n) { if (at >= have && !refill()) break; b[k++] = out[at++]; } return k; }
};

// ---------------------------------------------------------------- File names
static void bkName(char *out, int max) {       // short name for the file from bkInfo
  // Felucca: "SLOOP 2.8.5" -> "SLOOP-2.8.5"; Open: identity -> name of the matching package on the card
  char product[24];
  for (int i = 0; i < pkgCount; i++)
    if (pkgProduct(i, product) && !strcmp(product, bkInfo)) { pkgName(i, out, max); goto clean; }
  strncpy(out, bkInfo, max); out[max] = 0;
clean:
  for (char *p = out; *p; p++) if (!isalnum((unsigned char)*p) && *p != '.' && *p != '-' && *p != '_') *p = '-';
}
static bool bkNewFile(File &f) {
  SD.mkdir("/Backups");
  char base[24]; bkName(base, 16);
  for (int n = 1; n < 1000; n++) {
    snprintf(bkFile, sizeof(bkFile), "/Backups/%s-%03d.json", base, n);
    if (!SD.exists(bkFile)) { f = SD.open(bkFile, FILE_WRITE); return (bool)f; }
  }
  return false;
}

static void bkProgress(const char *what, uint32_t done, uint32_t total) {
  static int last = -1;
  int pct = total ? (int)((uint64_t)done * 100 / total) : 0;
  if (pct == last && done) return;
  last = pct;
  char info[22]; snprintf(info, sizeof(info), "%d %%", pct);
  uiFlash(what, info, pct);
}

// ---------------------------------------------------------------- Felucca: back up
static bool flBackup() {
  int n = flAsk(34, nullptr, 0, 5000, 0);
  if (n < 2 || flRep[0]) { setResult(false, "FM-1 cannot list", "its memory.", ""); return false; }
  int cnt = flRep[1];
  struct It { uint8_t id; uint32_t len, crc; } it[24];
  uint32_t total = 0;
  cnt = min(cnt, 24);
  for (int i = 0; i < cnt; i++) {
    const uint8_t *p = flRep + 2 + i * 11;
    it[i].id = p[0]; it[i].len = u35r(p + 1); it[i].crc = u35r(p + 6);
    total += it[i].len;
  }
  Serial.printf("%d objects, %lu bytes\n", cnt, (unsigned long)total);
  File f;
  if (!bkNewFile(f)) { setResult(false, "Cannot write to", "the SD card.", ""); return false; }
  f.printf("{\"format\":\"sloop-backup\",\"version\":1,\"firmware\":\"%s\",\"date\":\"\",\"objects\":[", bkInfo);
  uint32_t done = 0;
  bool ok = true;
  for (int i = 0; i < cnt && ok; i++) {
    f.printf("%s\n{\"id\":%u,\"len\":%lu,\"crc\":%lu,\"data\":\"", i ? "," : "", it[i].id, (unsigned long)it[i].len, (unsigned long)it[i].crc);
    B64W w; w.f = &f;
    uint32_t c = 0;
    for (uint32_t off = 0; off < it[i].len; off += 256) {
      uint16_t cntb = (uint16_t)min((uint32_t)256, it[i].len - off);
      uint8_t a[8]; a[0] = it[i].id; u35(a + 1, off); a[6] = cntb & 127; a[7] = cntb >> 7;
      int m = flAsk(35, a, 8, 1500, 2);
      // reply: id, rc, off u35, count(2), pack7 data
      if (m < 9 || flRep[1]) { Serial.printf("ERROR: reading object %u at %lu (rc %d)\n", it[i].id, (unsigned long)off, m < 9 ? -1 : flRep[1]); ok = false; break; }
      static uint8_t d[300];
      int got = flUnpack(flRep + 9, m - 9, d);
      if (got != cntb) { Serial.println("ERROR: short data"); ok = false; break; }
      c = crc32z(c, d, got);
      for (int k = 0; k < got; k++) w.byte(d[k]);
      done += got;
      bkProgress("Reading ...", done, total);
    }
    w.end();
    f.print("\"}");
    if (ok && c != it[i].crc) { Serial.printf("ERROR: object %u checksum\n", it[i].id); ok = false; }
  }
  f.print("\n]}\n");
  f.close();
  if (!ok) { SD.remove(bkFile); setResult(false, "Backup failed.", "Connection or FM-1", "busy? Try again."); return false; }
  Serial.printf("DONE! Saved as %s\n", bkFile);
  setResult(true, "Backup saved:", bkFile + 9, "");
  return true;
}

// ---------------------------------------------------------------- Read a file (table of contents)
struct BkObj { int16_t id; uint32_t len, crc, pos; };
static BkObj bkObjs[40];
static int bkObjCount = 0;
static char bkFormat[24], bkFirmware[48];

// Reads format, firmware and all objects (position of the base64 data) from the JSON file
static bool bkIndex(File &f) {
  bkObjCount = 0; bkFormat[0] = bkFirmware[0] = 0;
  char key[16]; int kl = 0; bool inStr = false, isKey = false; int16_t id = -1; uint32_t len = 0, crc = 0;
  bool crcSeen = false; int pend = -1;   // crc may come before or after the data
  int c;
  auto readNum = [&](File &ff) -> uint32_t { uint32_t v = 0; int ch; while ((ch = ff.peek()) == ' ') ff.read();
    while ((ch = ff.peek()) >= '0' && ch <= '9') { v = v * 10 + (ch - '0'); ff.read(); } return v; };
  auto readStr = [&](File &ff, char *o, int max) { int k = 0, ch; while ((ch = ff.read()) >= 0 && ch != '"') if (k < max - 1) o[k++] = ch; o[k] = 0; };
  while ((c = f.read()) >= 0) {
    if (c == '"' && !inStr) { inStr = true; kl = 0; continue; }
    if (inStr) { if (c == '"') { inStr = false; key[kl] = 0; isKey = true; } else if (kl < 15) key[kl++] = c; continue; }
    if (c == ':' && isKey) {
      isKey = false;
      while (f.peek() == ' ') f.read();
      if (!strcmp(key, "format") && f.read() == '"') readStr(f, bkFormat, sizeof(bkFormat));
      else if (!strcmp(key, "firmware") && f.read() == '"') readStr(f, bkFirmware, sizeof(bkFirmware));
      else if (!strcmp(key, "id")) { id = (int16_t)readNum(f); crcSeen = false; pend = -1; }
      else if (!strcmp(key, "len")) len = readNum(f);
      else if (!strcmp(key, "crc")) { crc = readNum(f); crcSeen = true; if (pend >= 0) { bkObjs[pend].crc = crc; pend = -1; } }
      else if (!strcmp(key, "data") && f.read() == '"') {
        if (bkObjCount < 40 && id >= 0) { if (!crcSeen) pend = bkObjCount; bkObjs[bkObjCount++] = { id, len, crc, (uint32_t)f.position() }; }
        while ((c = f.read()) >= 0 && c != '"') {}
        id = -1;
      }
      continue;
    }
    if (c != ' ' && c != '\n' && c != '\r') isKey = false;
    feedDog();
  }
  return bkFormat[0] && bkObjCount > 0;
}

// Check one object: length and CRC of the base64 data
static bool bkCheckObj(File &f, const BkObj &o) {
  f.seek(o.pos);
  B64R r; r.f = &f;
  uint32_t c = 0, n = 0; uint8_t b[256];
  int k;
  while ((k = r.read(b, sizeof(b))) > 0) { c = crc32z(c, b, k); n += k; feedDog(); }
  return n == o.len && c == o.crc;
}

// ---------------------------------------------------------------- Felucca: restore
static bool flRestore(File &f) {
  static const int order[] = { 6, 7, 8, 9, 10, 11, 2, 3, 4, 5, 0, 1 };
  uint32_t total = 0, done = 0;
  for (int i = 0; i < bkObjCount; i++) total += bkObjs[i].len;
  // Order: known objects like the editor, then unknown ones (< 32), then samples (32..)
  int seq[40], ns = 0;
  for (int o : order) for (int i = 0; i < bkObjCount; i++) if (bkObjs[i].id == o) seq[ns++] = i;
  for (int i = 0; i < bkObjCount; i++) { bool known = bkObjs[i].id >= 32; for (int o : order) if (bkObjs[i].id == o) known = true; if (!known) seq[ns++] = i; }
  for (int i = 0; i < bkObjCount; i++) if (bkObjs[i].id >= 32) seq[ns++] = i;
  for (int s = 0; s < ns; s++) {
    const BkObj &o = bkObjs[seq[s]];
    uint8_t a[20]; int m;
    f.seek(o.pos); B64R r; r.f = &f;
    if (o.id < 32) {
      a[0] = 0; a[1] = o.id; u35(a + 2, o.len); u35(a + 7, o.crc);
      m = flAsk(36, a, 12, 1500, 1);
      if (m >= 3 && (flRep[2] == 1 || flRep[2] == 5) && o.id >= 8 && o.id <= 11) { Serial.printf("   object %d skipped (not on this firmware)\n", o.id); continue; }
      if (m < 3 || flRep[2]) { bkErr = m < 3 ? -1 : flRep[2]; Serial.printf("ERROR: begin %d rc %d\n", o.id, bkErr); return false; }
      for (uint32_t off = 0; off < o.len; off += 256) {
        static uint8_t d[256], msg[320];
        int k = r.read(d, (int)min((uint32_t)256, o.len - off));
        msg[0] = 1; msg[1] = o.id; u35(msg + 2, off);
        int pl = flPack(d, k, msg + 7);
        m = flAsk(36, msg, 7 + pl, 1500, 1);
        if (m < 3 || flRep[2]) { bkErr = m < 3 ? -1 : flRep[2]; Serial.printf("ERROR: data %d+%lu rc %d\n", o.id, (unsigned long)off, bkErr); return false; }
        done += k; bkProgress("Writing ...", done, total);
      }
      a[0] = 2; a[1] = o.id;
      m = flAsk(36, a, 2, 5000, 0);
      if (m < 3 || flRep[2]) { bkErr = m < 3 ? -1 : flRep[2]; Serial.printf("ERROR: commit %d rc %d\n", o.id, bkErr); return false; }
      Serial.printf("   object %d ok (%lu bytes)\n", o.id, (unsigned long)o.len);
    } else {   // Sample slot: header = first 480 bytes, data from byte 512
      uint8_t k = o.id - 32;
      if (!o.len) {
        a[0] = k; m = flAsk(14, a, 1, 2500, 0);
        if (m < 2 || flRep[1]) { bkErr = m < 2 ? -1 : flRep[1]; return false; }
        continue;
      }
      static uint8_t hdr[512];
      if (o.len < 512 || r.read(hdr, 512) != 512) { bkErr = 2; return false; }
      a[0] = k; m = flAsk(11, a, 1, 1500, 0);
      if (m < 2 || flRep[1]) { bkErr = m < 2 ? -1 : flRep[1]; Serial.printf("ERROR: sample begin rc %d\n", bkErr); return false; }
      for (uint32_t off = 512; off < o.len; off += 256) {
        static uint8_t d[256], msg[320];
        int n = r.read(d, (int)min((uint32_t)256, o.len - off));
        msg[0] = k; msg[1] = off & 127; msg[2] = (off >> 7) & 127; msg[3] = (off >> 14) & 127;
        int pl = flPack(d, n, msg + 4);
        m = flAsk(12, msg, 4 + pl, 1000, 1);
        if (m < 5 || flRep[4]) { bkErr = m < 5 ? -1 : flRep[4]; Serial.printf("ERROR: sample write rc %d\n", bkErr); return false; }
        done += n; bkProgress("Writing samples", done, total);
      }
      static uint8_t msg[600];
      msg[0] = k; int pl = flPack(hdr, 480, msg + 1);
      m = flAsk(13, msg, 1 + pl, 2000, 0);
      if (m < 2 || flRep[1]) { bkErr = m < 2 ? -1 : flRep[1]; Serial.printf("ERROR: sample end rc %d\n", bkErr); return false; }
      Serial.printf("   sample slot USR%d ok\n", k + 1);
    }
  }
  return true;
}

// ================================================================ FM1-Open family
static uint16_t fmToken = 0;
static uint8_t fmRep[96]; static int fmRepLen = 0;

// Request: reply data (without status) into fmRep; returns the status (0 ok) or -1 no answer
static int fmAsk(uint8_t cmd, const uint8_t *pl, int n, uint32_t ms = 1000) {
  static uint8_t msg[200];
  fmToken = (fmToken + 1) & 16383;
  msg[0] = 0xF0; msg[1] = 0x7D; msg[2] = 'F'; msg[3] = 'M'; msg[4] = 2; msg[5] = cmd;
  msg[6] = fmToken & 127; msg[7] = fmToken >> 7;
  int k = 8 + (int)pack7(pl, n, msg + 8);
  uint32_t s = 0; for (int i = 1; i < k; i++) s += msg[i];
  msg[k++] = (uint8_t)((0 - s) & 127); msg[k++] = 0xF7;
  for (int a = 0; a < 3; a++) {
    sxBoxLen = 0;
    if (!sendRaw(msg, k)) return -1;
    uint32_t t0 = millis();
    while (millis() - t0 < ms) {
      int r = sxWait('M', cmd | 64, 5, ms - (millis() - t0) + 1, bkBuf);
      if (r <= 0) break;
      if (r < 10 || (bkBuf[6] | (bkBuf[7] << 7)) != fmToken) continue;
      // unpack the bit stream
      uint32_t v = 0; int bits = 0, o = 0;
      for (int i = 8; i < r - 2; i++) { v |= (uint32_t)bkBuf[i] << bits; bits += 7; if (bits >= 8) { if (o < (int)sizeof(fmRep)) fmRep[o++] = v & 255; v >>= 8; bits -= 8; } }
      if (o < 1) continue;
      int st = fmRep[0];
      fmRepLen = o - 1;
      memmove(fmRep, fmRep + 1, fmRepLen);
      return st;
    }
  }
  return -1;
}

static uint32_t le32b(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

static bool fmDetect() {
  if (fmAsk(0, nullptr, 0, 700) != 0 || fmRepLen < 2) return false;
  char id[32];
  if (askIdentity(id, 1500)) { strncpy(bkInfo, id, sizeof(bkInfo) - 1); bkInfo[sizeof(bkInfo) - 1] = 0; }
  else strcpy(bkInfo, "FM1-Open");
  return true;
}

// Read a file (kind/target) from the FM-1 and write it as base64; returns length and CRC
static bool fmOpenObj(uint8_t kind, uint8_t target, uint32_t &len) {
  uint8_t a[2] = { kind, target };
  if (fmAsk(1, a, 2) != 0 || fmRepLen < 2) return false;
  len = fmRep[0] | (fmRep[1] << 8);
  return true;
}
static bool fmReadObj(B64W &w, uint32_t len, uint32_t &crc, uint32_t &done, uint32_t total) {
  uint8_t a[3];
  crc = 0;
  bool ok = true;
  for (uint32_t at = 0; at < len; at += 64) {
    uint8_t n = (uint8_t)min((uint32_t)64, len - at);
    a[0] = at & 255; a[1] = at >> 8; a[2] = n;
    if (fmAsk(2, a, 3) != 0 || fmRepLen != n) { ok = false; break; }
    crc = crc32z(crc, fmRep, n);
    for (int k = 0; k < n; k++) w.byte(fmRep[k]);
    done += n; bkProgress("Reading ...", done, total);
  }
  fmAsk(6, nullptr, 0);
  return ok;
}

static bool fmBackup() {
  bool tuned = fmAsk(21, nullptr, 0) == 0 && fmRepLen >= 1 && fmRep[0];
  bool lib = fmAsk(22, nullptr, 0) == 0 && fmRepLen >= 4 && fmRep[3];
  uint32_t smpSize = 0;
  if (fmAsk(11, nullptr, 0) == 0 && fmRepLen >= 5 && fmRep[0] == 2) smpSize = le32b(fmRep + 1);
  if (smpSize < 512 || smpSize > 466944) smpSize = 0;
  uint32_t total = 4264 + (lib ? 4 * 4096 : 0) + smpSize, done = 0;
  File f;
  if (!bkNewFile(f)) { setResult(false, "Cannot write to", "the SD card.", ""); return false; }
  f.printf("{\"format\":\"fm1open-backup\",\"version\":1,\"firmware\":\"%s\",\"date\":\"\",\"objects\":[", bkInfo);
  bool ok = true;
  int count = 0;
  // Objects: id 0 or 3 = working project (kind), 40..43 = voice banks, 50 = sample bank
  for (int obj = 0; obj < 6 && ok; obj++) {
    if (obj >= 1 && obj <= 4 && !lib) continue;
    if (obj == 5 && !smpSize) continue;
    uint8_t kind = obj == 0 ? (tuned ? 3 : 0) : 4;
    int id = obj == 0 ? kind : obj == 5 ? 50 : 39 + obj;
    // the length is known in advance, the checksum follows the data
    uint32_t len = smpSize, crc = 0;
    if (obj < 5 && !fmOpenObj(kind, obj ? obj - 1 : 0, len)) { ok = false; Serial.printf("ERROR: object %d not readable\n", id); break; }
    f.printf("%s\n{\"id\":%d,\"len\":%lu,\"data\":\"", count++ ? "," : "", id, (unsigned long)len);
    B64W w; w.f = &f;
    if (obj < 5) ok = fmReadObj(w, len, crc, done, total);
    else {
      for (uint32_t at = 0; at < smpSize && ok; at += 64) {
        uint8_t n = (uint8_t)min((uint32_t)64, smpSize - at);
        uint8_t a[5] = { (uint8_t)at, (uint8_t)(at >> 8), (uint8_t)(at >> 16), (uint8_t)(at >> 24), n };
        if (fmAsk(15, a, 5) != 0 || fmRepLen != n) { ok = false; break; }
        crc = crc32z(crc, fmRep, n);
        for (int k = 0; k < n; k++) w.byte(fmRep[k]);
        done += n; bkProgress("Reading samples", done, total);
      }
    }
    w.end();
    f.printf("\",\"crc\":%lu}", (unsigned long)crc);
    if (!ok) Serial.printf("ERROR: reading object %d\n", id);
    else Serial.printf("   object %d: %lu bytes\n", id, (unsigned long)len);
  }
  f.print("\n]}\n");
  f.close();
  if (!ok) { SD.remove(bkFile); setResult(false, "Backup failed.", "Connection lost?", "Try again."); return false; }
  Serial.printf("DONE! Saved as %s\n", bkFile);
  setResult(true, "Backup saved:", bkFile + 9, "");
  return true;
}

static bool fmRestore(File &f) {
  uint32_t total = 0, done = 0;
  for (int i = 0; i < bkObjCount; i++) total += bkObjs[i].len;
  // voice banks first, then samples, finally the project (ends up in working memory)
  const int order[] = { 40, 41, 42, 43, 50, 0, 3 };
  for (int o : order) for (int i = 0; i < bkObjCount; i++) {
    const BkObj &ob = bkObjs[i];
    if (ob.id != o) continue;
    f.seek(ob.pos); B64R r; r.f = &f;
    static uint8_t d[128];
    int st;
    if (o == 50) {
      if (fmAsk(11, nullptr, 0) != 0 || fmRepLen < 1 || fmRep[0] == 1 || fmRep[0] == 3) { bkErr = 3; return false; }
      uint8_t a[4] = { (uint8_t)ob.len, (uint8_t)(ob.len >> 8), (uint8_t)(ob.len >> 16), (uint8_t)(ob.len >> 24) };
      if ((st = fmAsk(12, a, 4, 3000)) != 0) { bkErr = st; return false; }
      bool ok = true;
      for (uint32_t at = 0; at < ob.len; at += 128) {
        static uint8_t m[132];
        int n = r.read(m + 4, (int)min((uint32_t)128, ob.len - at));
        m[0] = at; m[1] = at >> 8; m[2] = at >> 16; m[3] = at >> 24;
        if ((st = fmAsk(13, m, 4 + n, 2000)) != 0) { bkErr = st; ok = false; break; }
        done += n; bkProgress("Writing samples", done, total);
      }
      if (ok && (st = fmAsk(14, nullptr, 0, 5000)) != 0) { bkErr = st; ok = false; }
      fmAsk(16, nullptr, 0);
      if (!ok) return false;
    } else {
      uint8_t kind = o >= 40 ? 4 : o, target = o >= 40 ? o - 40 : 0;
      uint8_t a[4] = { kind, target, (uint8_t)ob.len, (uint8_t)(ob.len >> 8) };
      if ((st = fmAsk(3, a, 4)) != 0) { bkErr = st; return false; }
      bool ok = true;
      for (uint32_t at = 0; at < ob.len; at += 64) {
        static uint8_t m[66];
        int n = r.read(m + 2, (int)min((uint32_t)64, ob.len - at));
        m[0] = at & 255; m[1] = at >> 8;
        if ((st = fmAsk(4, m, 2 + n)) != 0) { bkErr = st; ok = false; break; }
        done += n; bkProgress("Writing ...", done, total);
      }
      uint8_t c[4] = { (uint8_t)ob.crc, (uint8_t)(ob.crc >> 8), (uint8_t)(ob.crc >> 16), (uint8_t)(ob.crc >> 24) };
      if (ok && (st = fmAsk(5, c, 4, 5000)) != 0) { bkErr = st; ok = false; }
      fmAsk(6, nullptr, 0);
      if (!ok) return false;
    }
    Serial.printf("   object %d ok\n", o);
  }
  return true;
}

// ================================================================ Sequences for menu and serial
static int bkFamily = 0;   // 1 = Felucca, 2 = FM1 Open

static bool bkDetect() {
  bkInfo[0] = 0; bkFamily = 0;
  if (flDetect()) bkFamily = 1;
  else if (fmDetect()) bkFamily = 2;
  return bkFamily != 0;
}

static bool doBackup() {
  uiTitle = "BACKUP";
  strcpy(uiPkgName, "");
  Serial.println("\n=== Backup ===");
  uiFlash("Asking FM-1 ...", "", -1);
  if (midiIdx < 0) { setResult(false, "No FM-1 connected.", "", ""); return false; }
  if (!bkDetect()) {
    char id[32] = "";
    askIdentity(id, 1500);
    Serial.printf("This firmware (%s) has no backup function over USB.\n", id[0] ? id : "?");
    setResult(false, "This firmware has", "no backup function.", id);
    return false;
  }
  Serial.printf("Firmware: %s (%s family)\n", bkInfo, bkFamily == 1 ? "Felucca" : "FM1 Open");
  strncpy(uiPkgName, bkInfo, 21); uiPkgName[21] = 0;
  bool ok = bkFamily == 1 ? flBackup() : fmBackup();
  digitalWrite(PIN_LED, LOW);
  return ok;
}

// Backup files on the card
#define MAXBK 30
static char bkList[MAXBK][40];
static int bkCount = 0;
static void scanBackups() {
  bkCount = 0;
  File d = SD.open("/Backups");
  if (!d) return;
  while (bkCount < MAXBK) {
    File f = d.openNextFile();
    if (!f) break;
    const char *n = f.name();
    size_t l = strlen(n);
    if (!f.isDirectory() && n[0] != '.' && l > 5 && !strcasecmp(n + l - 5, ".json") && l < 40) strcpy(bkList[bkCount++], n);
    f.close();
  }
  d.close();
  // sort alphabetically
  for (int i = 1; i < bkCount; i++) for (int j = i; j > 0 && strcmp(bkList[j - 1], bkList[j]) > 0; j--) {
    char t[40]; strcpy(t, bkList[j]); strcpy(bkList[j], bkList[j - 1]); strcpy(bkList[j - 1], t);
  }
}

static bool doRestore(int idx) {
  uiTitle = "RESTORE";
  snprintf(uiPkgName, sizeof(uiPkgName), "%.21s", bkList[idx]);
  snprintf(bkFile, sizeof(bkFile), "/Backups/%s", bkList[idx]);
  Serial.printf("\n=== Restore %s ===\n", bkFile);
  uiFlash("Checking file ...", "", -1);
  File f = SD.open(bkFile, FILE_READ);
  if (!f || !bkIndex(f)) { if (f) f.close(); setResult(false, "Not a backup file", "or damaged.", ""); return false; }
  int fam = !strcmp(bkFormat, "sloop-backup") ? 1 : !strcmp(bkFormat, "fm1open-backup") ? 2 : 0;
  if (!fam) { f.close(); setResult(false, "Unknown backup", "format:", bkFormat); return false; }
  for (int i = 0; i < bkObjCount; i++) {
    if (!bkCheckObj(f, bkObjs[i])) { f.close(); Serial.printf("ERROR: object %d damaged\n", bkObjs[i].id); setResult(false, "Backup file is", "damaged. Nothing", "was written."); return false; }
  }
  Serial.printf("File ok: %s, firmware %s, %d objects\n", bkFormat, bkFirmware, bkObjCount);
  uiFlash("Asking FM-1 ...", "", -1);
  { char id[32]; if (!fm1Guard(id)) { f.close(); return false; } }
  if (!bkDetect() || bkFamily != fam) {
    f.close();
    setResult(false, "FM-1 runs another", "firmware. Backup is", "from:");
    strncpy(res3, bkFirmware, 21);
    return false;
  }
  // Same firmware? Felucca: first word ("SLOOP"), Open: same identity
  bool same;
  if (fam == 1) { int a = strcspn(bkInfo, " "), b = strcspn(bkFirmware, " "); same = a == b && !strncmp(bkInfo, bkFirmware, a); }
  else same = !strcmp(bkInfo, bkFirmware);
  if (!same) {
    f.close();
    Serial.printf("ERROR: backup is from %s, FM-1 runs %s\n", bkFirmware, bkInfo);
    setResult(false, "Backup is from", bkFirmware, "Flash that first.");
    return false;
  }
  bkErr = 0;
  bool ok = fam == 1 ? flRestore(f) : fmRestore(f);
  f.close();
  digitalWrite(PIN_LED, LOW);
  if (!ok) {
    if (fam == 1 && bkErr == 3) setResult(false, "Stop playback on", "the FM-1, then", "restore again.");
    else { char e[22]; snprintf(e, sizeof(e), "Error code %d", bkErr); setResult(false, "Restore failed!", e, "Try again."); }
    return false;
  }
  Serial.println("DONE! Backup restored.");
  if (fam == 2) setResult(true, "DONE! Restored.", "Project is loaded:", "save it on the FM-1.");
  else setResult(true, "DONE!", "Backup restored.", "");
  return true;
}
