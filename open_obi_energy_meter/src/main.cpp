// OBI / heyOBI LoRa mini-gateway  —  ESP32 + SX1262 (any board via board_config.h)
// ---------------------------------------------------------------------------
// Acts as the reader's gateway so it pairs & ECDH-key-exchanges with US, letting
// us hold the per-device TEA key and read the energy payload in the clear. Both reader
// generations do the same ECDH -> TEA-ECB (the old v32 reader / cloud "1.0.1" as well as
// 1.2.x); only the frame/command layout differs, NOT the crypto.
//
// Flow (all reversed from firmware 1.2.1):
//   - send the 1 Hz time beacon (cmd 15, broadcast) carrying OUR 6-byte gateway id
//   - send scan requests (cmd 36) -> readers answer with an announce (cmd 17)
//   - on announce: bind the reader (cmd 59 = [crc16(gwid)][gwid]) -> reader stores our id
//   - reader then starts ECDH (cmd 32, its 64-byte P-256 pubkey); we reply with ours
//     and derive TEA key = first 16 bytes of the shared X
//   - reader sends energy (cmd 37/39/19/22); we TEA-decrypt and print it
//
// OPERATIONAL: a reader syncs to ONE gateway beacon at a time. Power OFF the real
// Obi bridge (or move the reader out of its range) and factory-reset / re-pair the
// reader so it binds to this ESP32.
// ---------------------------------------------------------------------------

#include <Arduino.h>
#include <math.h>
#include <RadioLib.h>
#include "board_config.h"
#include "obi_proto.h"
#include "obi_ecdh.h"
#include "reader.h"
#include "gateway_web.h"
#include "flash_dbg.h"
#include "status_led.h"
#include "bthome_ble.h"
#include <Preferences.h>
#include <nvs.h>                  // enumerate the "obiassign" keys -- see gw_known_readers()

// ---- reversed OBI radio configuration --------------------------------------
#define OBI_FREQ_MHZ   869.5f
#define OBI_BW_KHZ     500.0f
#define OBI_SF_DEFAULT 7
#define OBI_CR         5
#define OBI_SYNCWORD   0x12          // RadioLib private -> SX126x 0x1424
#define OBI_TXPWR_DBM  22
#define OBI_PREAMBLE   12

// Spreading factor actually used -- normally SF7 (the reader's stock/default setting), user-selectable to
// SF9 for extra range via Settings (see reader.h for the full explanation). Loaded from NVS in setup()
// before radio.begin(); a user-initiated change there still requires a reboot to apply. g_liveSF (below) is
// separate: it's what the RADIO is ACTUALLY configured to RIGHT NOW, which can differ from g_loraSF for the
// DURATION of a reader-OTA -- the reader's bootloader only ever speaks SF7 (a separate flash region, never
// touched by the SF9 patch in reader_firmware_mod), regardless of what SF its app firmware runs at. See
// applyLiveSF()/gw_ota_arm() below.
uint8_t g_loraSF = OBI_SF_DEFAULT;
uint8_t g_liveSF = OBI_SF_DEFAULT;   // what the radio is ACTUALLY running right now (set in setup(), see above)

// ---- our gateway identity (any 6 bytes; the reader stores it on bind) -------
const uint8_t GWID[6] = { 'O', 'B', 'I', 'E', 'S', 'P' };

SX1262 radio = new Module(PIN_LORA_NSS, PIN_LORA_DIO1, PIN_LORA_RST, PIN_LORA_BUSY);

// ---- per-reader state (struct in reader.h, shared with the web/MQTT module) --
const int MAX_READERS = 64;   // ~117 B/entry -> ~7.5 KB RAM for 64; the real ceiling is LoRa airtime, not memory
Reader readers[MAX_READERS];

// Default upload interval (seconds) for a NEW reader that the user hasn't configured yet. A fresh reader is
// initialised to this (see addReader) so it's shown in the UI/MQTT AND actively pushed to the reader in the
// energy ACK. Defined up here so addReader can see it.
#define OBI_DEFAULT_INTERVAL 25

// An UNBOUND reader (never accepted onto this gateway) that goes silent this long is almost certainly a
// mis-decoded frame — bogus ids like FFFFFD that never really existed — so it is auto-pruned (see loop()).
static const uint32_t READER_STALE_MS = 400000;   // ~400 s

static uint8_t  g_ourPub[64];        // our static ECDH public key (generated once)
static bool     g_ecdhReady = false;

static Reader *findReader(const uint8_t h[3]) {
  for (auto &r : readers) if (r.used && !memcmp(r.handle, h, 3)) return &r;
  return nullptr;
}

// Handles that are never a real reader — mis-decode/noise artifacts that otherwise show up as phantom
// entries (e.g. FFFFFD). We drop these frames entirely instead of relying on the stale-prune timeout.
static inline bool isIgnoredHandle(const uint8_t h[3]) {
  return h[0] == 0xFF && h[1] == 0xFF && h[2] == 0xFD;   // FFFFFD
}
// UUIDs persist in NVS keyed by handle, so a reader keeps its UUID across ESP32 reboots
// once we've seen it announce (cmd 17/35) at least once.
static Preferences g_uuidStore;
static void uuidKey(const uint8_t h[3], char *out) { sprintf(out, "%02x%02x%02x", h[0], h[1], h[2]); }
static void saveUuid(const uint8_t h[3], const uint8_t uuid[16]) {
  char k[8]; uuidKey(h, k);
  g_uuidStore.begin("obiuuid", false); g_uuidStore.putBytes(k, uuid, 16); g_uuidStore.end();
}
static bool loadUuid(const uint8_t h[3], uint8_t uuid[16]) {
  char k[8]; uuidKey(h, k);
  g_uuidStore.begin("obiuuid", true);
  size_t n = g_uuidStore.getBytes(k, uuid, 16); g_uuidStore.end();
  return n == 16;
}

// The per-reader TEA key from the ECDH exchange, persisted in NVS keyed by handle like the UUID above.
// Without this it lives in RAM only: after every reboot or firmware update haveKey is false for every
// reader, and since both ack builders bail on !haveKey (see sendEnergyAck/sendLegacyAck) a bound 1.2.x
// reader then gets no ack at all -- no interval push either -- until it announces again and redoes the
// ECDH. That costs a battery-powered reader an extra pairing round on every restart and can need a manual
// re-bind if its announce never lands in our window. Our own ECDH keypair is regenerated on each boot
// (obi_ecdh_generate() in setup()), so the shared secret cannot be recomputed afterwards -- the derived
// 16-byte key is the only thing that CAN be kept.
// Stored as key[16] + softver + hardver: those two version bytes are what lets a restored key be checked
// against a reader whose payload carries no CRC (see the legacy gate in handleFrame()).
// NOTE: a stored key is readable by anyone who can reach the dashboard (NVS is not encrypted and /debug
// offers a flash dump) and it authenticates our acks -- same class of secret as the WiFi/MQTT credentials
// already in NVS, and the reason it is kept only for readers actually bound to this gateway.
// Local Preferences per call for the same cross-core reason as saveAssigned() below.
static void saveKey(const uint8_t h[3], const uint8_t key[16], uint8_t softver, uint8_t hardver) {
  char k[8]; uuidKey(h, k);
  uint8_t blob[18];
  memcpy(blob, key, 16); blob[16] = softver; blob[17] = hardver;
  Preferences p; p.begin("obikey", false);
  p.putBytes(k, blob, sizeof blob);
  p.end();
}
static bool loadKey(const uint8_t h[3], uint8_t key[16], uint8_t *softver, uint8_t *hardver) {
  char k[8]; uuidKey(h, k);
  uint8_t blob[18] = {0};
  Preferences p; p.begin("obikey", true);
  size_t n = p.getBytes(k, blob, sizeof blob); p.end();
  if (n != sizeof blob) return false;
  memcpy(key, blob, 16); *softver = blob[16]; *hardver = blob[17];
  return true;
}
static void eraseKey(const uint8_t h[3]) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obikey", false); p.remove(k); p.end();
}

// Which readers the user has accepted onto THIS gateway (persisted). Until a reader is assigned it is
// only tracked/shown (greyed) and NOT bound or key-exchanged, so two gateways don't fight over it.
// NOTE: use a LOCAL Preferences per call — saveAssigned runs on the web task (core 0) while loadAssigned
// runs on the LoRa task (core 1); a shared Preferences object's begin() returns false when already open on
// the other core, so the write would silently hit a read-only/closed handle and never persist.
//
// Separately: g_knownDirty below is set whenever something the bound-reader cache holds is written
// (binding, name, interval). It is written from either core -- the LoRa task auto-assigns during a pair
// window -- but it is only ever a plain bool, and the cache itself is read and refilled on the main/web
// task alone (see gw_known_readers()).
static volatile bool g_knownDirty = true;

static void saveAssigned(const uint8_t h[3], bool on) {
  char k[8]; uuidKey(h, k);
  g_knownDirty = true;
  Preferences p; p.begin("obiassign", false);
  if (on) p.putBool(k, true); else p.remove(k);
  p.end();
  Serial.printf("[assign] %s %s\n", on ? "bind" : "unbind", k);
}
static bool loadAssigned(const uint8_t h[3]) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obiassign", true);
  bool v = p.getBool(k, false); p.end();
  return v;
}

// Per-reader upload interval (seconds), PERSISTED in NVS so it survives both a gateway reboot AND a re-pair
// (the RAM reader slot is recreated on re-pair, which would otherwise reset the interval to the default).
// Local Preferences per call for the same cross-core reason as saveAssigned (web task core 0 / LoRa core 1).
static void saveInterval(const uint8_t h[3], uint16_t secs) {
  char k[8]; uuidKey(h, k);
  g_knownDirty = true;
  Preferences p; p.begin("obiival", false);
  if (secs) p.putUShort(k, secs); else p.remove(k);
  p.end();
}
static uint16_t loadInterval(const uint8_t h[3]) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obiival", true);
  uint16_t v = p.getUShort(k, 0); p.end();
  return v;
}

// Per-reader friendly name, persisted like the interval so it survives reboot AND re-pair.
static void saveName(const uint8_t h[3], const char *name) {
  char k[8]; uuidKey(h, k);
  g_knownDirty = true;
  Preferences p; p.begin("obiname", false);
  if (name && name[0]) p.putString(k, name); else p.remove(k);
  p.end();
}
static void loadName(const uint8_t h[3], char *out, size_t outsz) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obiname", true);
  out[0] = 0;
  p.getString(k, out, outsz);
  p.end();
}

// Per-reader free-text note (serial/contract number, see Reader::note), persisted like the name.
static void saveNote(const uint8_t h[3], const char *note) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obinote", false);
  if (note && note[0]) p.putString(k, note); else p.remove(k);
  p.end();
}
static void loadNote(const uint8_t h[3], char *out, size_t outsz) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obinote", true);
  out[0] = 0;
  p.getString(k, out, outsz);
  p.end();
}

// Per-reader dashboard box layout (order + visibility), persisted like the name so it survives reboot AND
// re-pair. Purely a web-UI cosmetic; the string is validated/built on the browser side (see gateway_web).
static void saveBoxCfg(const uint8_t h[3], const char *cfg) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obibox", false);
  if (cfg && cfg[0]) p.putString(k, cfg); else p.remove(k);
  p.end();
}
static void loadBoxCfg(const uint8_t h[3], char *out, size_t outsz) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obibox", true);
  out[0] = 0;
  p.getString(k, out, outsz);
  p.end();
}

// Per-reader price override + day/night tariff + §14a HT/ST/NT tariff, packed as one CSV string (like
// boxcfg) so the whole set stays atomic: "priceCent,exportCent,nightOn,nightStart,nightEnd,nightPriceCent,
// tariffMode,htPriceCent,ntPriceCent,ht0s,ht0e,ht1s,ht1e,nt0s,nt0e,nt1s,nt1e" (17 fields; the first 6 are the
// original day/night-only format), followed by the same 8 HT/NT window edges again as MINUTES since
// midnight, and then one weekday mask per window (29 fields in total; see OBI_DAYS_ALL).
// A blob with fewer fields is simply an older one -- the windows then apply on every day, as they did
// before weekdays existed. The windows are stored twice on purpose: minutes are what the firmware
// actually uses, while the hour fields in slots 10-17 stay a rounded approximation purely so a DOWNGRADE to
// a firmware that predates quarter-hour windows (issue #116) still finds a sane whole-hour config instead of
// reading 645 as an hour. Survives reboot AND re-pair, same as name/boxcfg.
// Backward/forward compat: loadPriceCfg() accepts any prefix of these fields (sscanf just stops matching
// once the string runs out, and every field already has a sane default), so a blob written by an OLDER
// firmware (only the first 6 fields) loads fine -- tariffMode defaults to 0 and gets derived from the old
// `nightOn` flag below. A blob written by a NEWER firmware that an OLDER firmware then reads back only sees
// its first 6 fields and silently ignores the rest, which is also fine (that older firmware has no idea
// HT/ST/NT exists in the first place).
static void savePriceCfg(const uint8_t h[3], const Reader &r) {
  char k[8]; uuidKey(h, k);
  uint8_t hh[8];   // the rounded hour approximation for the legacy slots (see the note above)
  obi_window_hours(r.htStart[0], r.htEnd[0], &hh[0], &hh[1]);
  obi_window_hours(r.htStart[1], r.htEnd[1], &hh[2], &hh[3]);
  obi_window_hours(r.ntStart[0], r.ntEnd[0], &hh[4], &hh[5]);
  obi_window_hours(r.ntStart[1], r.ntEnd[1], &hh[6], &hh[7]);
  char buf[220];
  snprintf(buf, sizeof buf,
           "%.2f,%.2f,%d,%u,%u,%.2f,%u,%.2f,%.2f,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u",
           r.priceCentOverride, r.exportCentOverride, r.nightTariffOn ? 1 : 0,
           r.nightStartHour, r.nightEndHour, r.nightPriceCent,
           r.tariffMode, r.htPriceCent, r.ntPriceCent,
           hh[0], hh[1], hh[2], hh[3], hh[4], hh[5], hh[6], hh[7],
           r.htStart[0], r.htEnd[0], r.htStart[1], r.htEnd[1],
           r.ntStart[0], r.ntEnd[0], r.ntStart[1], r.ntEnd[1],
           r.htDays[0], r.htDays[1], r.ntDays[0], r.ntDays[1]);
  Preferences p; p.begin("obiprice", false); p.putString(k, buf); p.end();
}
static void loadPriceCfg(const uint8_t h[3], Reader &r) {
  char k[8]; uuidKey(h, k);
  Preferences p; p.begin("obiprice", true);
  char buf[220]; buf[0] = 0;
  p.getString(k, buf, sizeof buf);
  p.end();
  r.priceCentOverride = -1; r.exportCentOverride = -1; r.nightTariffOn = false;
  r.nightStartHour = 22; r.nightEndHour = 6; r.nightPriceCent = -1;
  r.tariffMode = 0; r.htPriceCent = -1; r.ntPriceCent = -1;
  r.htStart[0] = r.htEnd[0] = r.htStart[1] = r.htEnd[1] = 0;
  r.ntStart[0] = r.ntEnd[0] = r.ntStart[1] = r.ntEnd[1] = 0;
  r.htDays[0] = r.htDays[1] = r.ntDays[0] = r.ntDays[1] = OBI_DAYS_ALL;
  if (!buf[0]) return;
  float pc = -1, ec = -1, np = -1, hp = -1, ntp = -1;
  int on = 0, sh = 22, eh = 6, mode = 0;
  int h0s = 0, h0e = 0, h1s = 0, h1e = 0, n0s = 0, n0e = 0, n1s = 0, n1e = 0;
  int m0s = 0, m0e = 0, m1s = 0, m1e = 0, q0s = 0, q0e = 0, q1s = 0, q1e = 0;
  int d0 = OBI_DAYS_ALL, d1 = OBI_DAYS_ALL, e0 = OBI_DAYS_ALL, e1 = OBI_DAYS_ALL;
  int got = sscanf(buf, "%f,%f,%d,%d,%d,%f,%d,%f,%f,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,%d,"
                        "%d,%d,%d,%d",
                    &pc, &ec, &on, &sh, &eh, &np, &mode, &hp, &ntp,
                    &h0s, &h0e, &h1s, &h1e, &n0s, &n0e, &n1s, &n1e,
                    &m0s, &m0e, &m1s, &m1e, &q0s, &q0e, &q1s, &q1e,
                    &d0, &d1, &e0, &e1);
  if (got < 2) return;
  r.priceCentOverride = pc; r.exportCentOverride = ec; r.nightTariffOn = on != 0;
  if (sh >= 0 && sh <= 23) r.nightStartHour = (uint8_t)sh;
  if (eh >= 0 && eh <= 23) r.nightEndHour = (uint8_t)eh;
  r.nightPriceCent = np;
  if (got >= 9) {   // this reader's blob was written by a firmware that already knows HT/ST/NT
    r.tariffMode = (mode == 1 || mode == 2) ? (uint8_t)mode : (r.nightTariffOn ? 1 : 0);
    r.htPriceCent = hp; r.ntPriceCent = ntp;
  } else {
    r.tariffMode = r.nightTariffOn ? 1 : 0;   // old blob -- derive from the day/night flag it does have
  }
  if (got >= 29) {        // ...and with weekday masks; anything missing stays "every day"
    auto d7 = [](int v) -> uint8_t { return (v >= 0 && v <= OBI_DAYS_ALL) ? (uint8_t)v : OBI_DAYS_ALL; };
    r.htDays[0] = d7(d0); r.htDays[1] = d7(d1); r.ntDays[0] = d7(e0); r.ntDays[1] = d7(e1);
  }
  if (got >= 25) {        // written by a firmware with minute-precise windows -- these are authoritative
    // an END of exactly 24:00 means "through the end of the day" and must survive the round trip
    auto m16 = [](int v) -> uint16_t { return (v >= 0 && v <= OBI_DAY_MINUTES) ? (uint16_t)v : 0; };
    r.htStart[0] = m16(m0s); r.htEnd[0] = m16(m0e); r.htStart[1] = m16(m1s); r.htEnd[1] = m16(m1e);
    r.ntStart[0] = m16(q0s); r.ntEnd[0] = m16(q0e); r.ntStart[1] = m16(q1s); r.ntEnd[1] = m16(q1e);
  } else if (got >= 17) {   // hour-only blob from an older firmware -- same windows, on the hour
    auto h60 = [](int v) -> uint16_t { return (v >= 0 && v <= 23) ? (uint16_t)(v * 60) : 0; };
    r.htStart[0] = h60(h0s); r.htEnd[0] = h60(h0e); r.htStart[1] = h60(h1s); r.htEnd[1] = h60(h1e);
    r.ntStart[0] = h60(n0s); r.ntEnd[0] = h60(n0e); r.ntStart[1] = h60(n1s); r.ntEnd[1] = h60(n1e);
  }
  // Re-sync to whatever tariffMode was actually resolved above -- normally already consistent (savePriceCfg
  // always writes nightTariffOn = (tariffMode==1)), but this keeps a hand-edited or otherwise inconsistent
  // stored blob from ever loading with both schemes' "active" flags disagreeing. Same invariant
  // gw_set_reader_price() enforces at write time; see its comment.
  r.nightTariffOn = (r.tariffMode == 1);
}

// Auto-pair window: while active, every reader that announces is accepted automatically.
static uint32_t g_pairUntil = 0;
static bool pairWindowActive() { return g_pairUntil && (int32_t)(millis() - g_pairUntil) < 0; }

static Reader *addReader(const uint8_t h[3]) {
  if (isIgnoredHandle(h)) return nullptr;   // never create a slot for a known phantom id
  Reader *r = findReader(h);
  if (r) return r;
  for (auto &x : readers) if (!x.used) {
    x = Reader{}; x.used = true; x.lastSeenMs = millis(); memcpy(x.handle, h, 3);   // stamp now so a fresh entry isn't instantly pruned
    if (loadUuid(h, x.uuid)) x.haveUuid = true;     // restore a previously-seen UUID
    x.assigned = loadAssigned(h);                   // restore the accept flag (auto-binds on sight)
    // Restore the persisted TEA key -- only for a reader actually bound to this gateway, so an unassigned
    // reader is never keyed from flash and "Remove" really does drop everything.
    if (x.assigned && loadKey(h, x.key, &x.keySoftver, &x.keyHardver)) {
      x.haveKey = true; x.keyRestored = true;       // unconfirmed until a frame decodes with it
      Serial.printf("[key] restored for %02X%02X%02X (sv %u hv %u)\n", h[0], h[1], h[2], x.keySoftver, x.keyHardver);
    }
    uint16_t iv = loadInterval(h);                  // persisted upload interval (0 = never configured)
    x.setInterval = iv ? iv : OBI_DEFAULT_INTERVAL; // new/unconfigured reader -> default, so it's shown in UI/MQTT AND pushed in the ACK
    loadName(h, x.name, sizeof x.name);             // restore the friendly name (empty = none set)
    loadNote(h, x.note, sizeof x.note);             // restore the free-text note (empty = none set)
    loadBoxCfg(h, x.boxcfg, sizeof x.boxcfg);        // restore the dashboard box layout (empty = default)
    loadPriceCfg(h, x);                              // restore the price override / day-night tariff (if any)
    return &x;
  }
  return nullptr;
}

// Should we bind/key/ack this reader? Only if it's assigned — or auto-accept it during a pair window.
static bool acceptReader(Reader *r) {
  if (!r) return false;
  if (r->assigned) return true;
  if (pairWindowActive()) {
    r->assigned = true; saveAssigned(r->handle, true);
    Serial.printf("  [pair] auto-assigned %02X%02X%02X (pair-all window)\n", r->handle[0], r->handle[1], r->handle[2]);
    return true;
  }
  return false;
}

// ---- radio RX flag + LoRa-task wakeup --------------------------------------
// The LoRa RX/TX runs in its OWN high-priority FreeRTOS task (not loop()), so on the single-core C3 it
// preempts the web/MQTT task and answers a reader's OTA block request inside its short RX window — the
// same reason the stock firmware is fast on the C3. The DIO1 ISR wakes the task immediately.
volatile bool g_rx = false;
volatile uint32_t g_reqMicros = 0;   // micros() at the last DIO1 IRQ (RxDone) — for measuring response latency
static SemaphoreHandle_t g_loraSem = nullptr;
void IRAM_ATTR onDio1() {
  g_rx = true;
  g_reqMicros = micros();
  if (g_loraSem) { BaseType_t hpw = pdFALSE; xSemaphoreGiveFromISR(g_loraSem, &hpw); if (hpw) portYIELD_FROM_ISR(); }
}

static void hexdump(const uint8_t *p, size_t n) {
  for (size_t i = 0; i < n; i++) { if (p[i] < 16) Serial.print('0'); Serial.print(p[i], HEX); Serial.print(' '); }
}

// ---- live radio log ring buffer (served by the /radio web page) ------------
static const int RAW_MAX = 255;   // store the whole packet (LoRa RX buffer is 256 B) so nothing is truncated
static const int DEC_MAX = 32;    // decrypted energy payload is at most ~24 B (1.2.x layout); some headroom
static const int DECINFO_MAX = 192;  // fits describeEnergy()'s longest formatted string, incl. the t1/t2 suffix
struct Rlog { uint32_t seq, ms; char dir; uint8_t h[3]; int16_t cmd, len, rssi, snr; char note[20];
              uint8_t rawLen; uint8_t raw[RAW_MAX];
              uint8_t decLen; uint8_t dec[DEC_MAX];      // dec: TEA-decrypted energy payload, if any (see gw_radio_log_dec)
              char decInfo[DECINFO_MAX]; };               // decInfo: byte-range-annotated field breakdown of dec, e.g. "[6:10]imp=..."
#ifndef OBI_RADIO_LOG_ENTRIES
#define OBI_RADIO_LOG_ENTRIES 32
#endif
static_assert(OBI_RADIO_LOG_ENTRIES > 0, "Radio log must retain entries");
static const int RLOG_N = OBI_RADIO_LOG_ENTRIES;
static Rlog g_rl[RLOG_N];
static volatile uint32_t g_rlSeq = 0;
static int g_rlHead = 0;
int gw_radio_log(char dir, const uint8_t h[3], int cmd, int len, int rssi, int snr, const char *note,
                 const uint8_t *raw, int rawLen) {
  int idx = g_rlHead;
  Rlog &e = g_rl[idx];
  uint32_t seq = g_rlSeq + 1;
  g_rlSeq = seq;
  e.seq = seq; e.ms = millis(); e.dir = dir;
  if (h) memcpy(e.h, h, 3); else { e.h[0] = e.h[1] = e.h[2] = 0; }
  e.cmd = (int16_t)cmd; e.len = (int16_t)len; e.rssi = (int16_t)rssi; e.snr = (int16_t)snr;
  strncpy(e.note, note ? note : "", sizeof e.note - 1); e.note[sizeof e.note - 1] = 0;
  int n = rawLen < 0 ? 0 : (rawLen > RAW_MAX ? RAW_MAX : rawLen);
  e.rawLen = (uint8_t)n;
  if (raw && n) memcpy(e.raw, raw, n);
  e.decLen = 0;
  e.decInfo[0] = 0;
  g_rlHead = (g_rlHead + 1) % RLOG_N;
  return idx;
}
// Attach the TEA-decrypted energy payload to an already-logged RX entry (called right after decryption
// succeeds, from the SAME handleRx invocation that logged it via gw_radio_log — idx is still valid, nothing
// else writes to g_rl between the two calls). Lets the /radio page show cleartext energy values alongside
// the still-encrypted raw frame bytes, without needing a separate one-off debug field (see git history:
// an earlier "dbgRaw" field on Reader served a similar purpose for the LATEST reading only; this instead
// shows it per-packet, live, for every reader, and doesn't linger in the Reader struct). `info`, if given,
// is a byte-range-annotated field breakdown (see describeEnergy()/describeEnergyOld()) shown next to the
// raw hex so it's clear which bytes produced which decoded value.
void gw_radio_log_dec(int idx, const uint8_t *dec, int len, const String &info) {
  if (idx < 0 || idx >= RLOG_N || !dec || len <= 0) return;
  Rlog &e = g_rl[idx];
  int n = len > DEC_MAX ? DEC_MAX : len;
  e.decLen = (uint8_t)n;
  memcpy(e.dec, dec, n);
  strncpy(e.decInfo, info.c_str(), DECINFO_MAX - 1);
  e.decInfo[DECINFO_MAX - 1] = 0;
}
void gw_radio_json(uint32_t since, void (*sink)(const String &chunk)) {
  String chunk; chunk.reserve(1500);
  chunk = "{\"seq\":" + String(g_rlSeq) + ",\"e\":[";
  bool first = true;
  for (int i = 0; i < RLOG_N; i++) {
    Rlog &e = g_rl[i];
    if (e.seq == 0 || e.seq <= since) continue;
    char hs[7]; snprintf(hs, sizeof hs, "%02X%02X%02X", e.h[0], e.h[1], e.h[2]);
    if (!first) chunk += ",";
    first = false;
    chunk += "{\"s\":" + String(e.seq) + ",\"t\":" + String(e.ms) + ",\"d\":\"" + String(e.dir) +
         "\",\"h\":\"" + String(hs) + "\",\"c\":" + String(e.cmd) + ",\"l\":" + String(e.len) +
         ",\"r\":" + String(e.rssi) + ",\"sn\":" + String(e.snr) + ",\"n\":\"" + String(e.note) + "\",\"b\":\"";
    char bb[3];
    for (int k = 0; k < e.rawLen; k++) { snprintf(bb, sizeof bb, "%02X", e.raw[k]); chunk += bb; }
    chunk += "\"";
    if (e.decLen) {
      chunk += ",\"dc\":\"";
      for (int k = 0; k < e.decLen; k++) { snprintf(bb, sizeof bb, "%02X", e.dec[k]); chunk += bb; }
      chunk += "\"";
      // decInfo is built entirely by us (describeEnergy()/describeEnergyOld(), only digits/letters/
      // "[]:()=,%" and the literal words "ok"/"BAD") -- never contains a quote or backslash, so it's
      // safe to embed directly without a JSON-escaping helper.
      if (e.decInfo[0]) chunk += ",\"di\":\"" + String(e.decInfo) + "\"";
    }
    chunk += "}";
    if (chunk.length() > 1400) { sink(chunk); chunk = ""; }
  }
  chunk += "]}";
  sink(chunk);
}

// transmit a frame, then go back to RX
static void txFrame(const uint8_t *buf, size_t len, const char *what) {
  int st = radio.transmit((uint8_t *)buf, len);
  radio.startReceive();
  g_rx = false;                 // discard the TxDone that also pulses DIO1
  gw_radio_log('T', buf, -1, (int)len, 0, 0, what, buf, (int)len);   // buf[0..2] = target handle (plaintext); no SNR on TX
  Serial.printf("  TX %-6s len=%d -> %d\n", what, (int)len, st);   // note carries offset+latency for OTA blocks
}

// pull the 16-byte UUID + type + version out of an announce (XOR-decoded payload).
//   cmd 35 (1.2.x): [0:2]crc16 [2]type [3:19]uuid [19]softver [20]hardver [21]battery
//   cmd 17 (legacy): [0:16]uuid [16]battery
static void storeAnnounce(Reader *r, uint8_t cmd, const uint8_t *pl, size_t plen) {
  if (!r) return;
  if (cmd == 35 && plen >= 22) {
    r->devType = pl[2];
    memcpy(r->uuid, pl + 3, 16); r->haveUuid = true; saveUuid(r->handle, r->uuid);
    r->softver = pl[19]; r->hardver = pl[20]; r->battery_mV = 20 * pl[21];
  } else if (cmd == OBI_CMD_READER_ANNOUNCE && plen >= 17) {
    memcpy(r->uuid, pl, 16); r->haveUuid = true; saveUuid(r->handle, r->uuid);
    r->battery_mV = 20 * pl[16];
  }
  r->lastSeenMs = millis();
}

// ---- web-UI hooks (declared in reader.h) -----------------------------------
uint32_t gw_uptime_s() { return millis() / 1000; }
void gw_request_interval(const uint8_t handle[3], uint16_t seconds) {
  saveInterval(handle, seconds);        // persist so it survives a reboot AND a re-pair (RAM slot is recreated)
  for (auto &r : readers)
    if (r.used && !memcmp(r.handle, handle, 3)) { r.setInterval = seconds; return; }
}
// Drop a reader from the list AND remove its binding, so deleting truly un-adopts it: the next frame
// re-creates it via addReader() as unassigned (greyed), not auto-bound. The persisted UUID is left in NVS
// so a real reader keeps its identity if you re-bind it later.
bool gw_delete_reader(const uint8_t handle[3]) {
  saveAssigned(handle, false);        // remove the persisted binding
  saveInterval(handle, 0);            // forget the persisted upload interval too
  eraseKey(handle);                   // and the persisted TEA key -- un-adopting must not leave it behind
  bool found = false;
  for (auto &r : readers)
    if (r.used && !memcmp(r.handle, handle, 3)) { r.assigned = false; r.haveKey = false; r.used = false; found = true; }
  bthome_forget(handle);
  return found;
}
// Accept (or drop) a reader onto this gateway. Persisted, so it auto-binds/keys on the next announce and
// after reboots. Dropping also forgets its key so it stops being maintained.
bool gw_assign_reader(const uint8_t handle[3], bool on) {
  saveAssigned(handle, on);
  if (!on) eraseKey(handle);   // drop the stored key too (also when the reader isn't in the live list)
  for (auto &r : readers)
    if (r.used && !memcmp(r.handle, handle, 3)) {
      r.assigned = on;
      if (!on) { r.haveKey = false; r.keyRestored = false; r.decoded = false; bthome_forget(handle); }
      return true;
    }
  return true;   // persisted even if the reader isn't currently in the live list
}
// Set (or clear, with "") a reader's user-visible friendly name. Bounded copy; a 24-byte cut can land
// inside a UTF-8 sequence, so trailing incomplete sequences are dropped. Control chars would break the
// hand-built JSON (jstr only escapes quote/backslash), so they become spaces.
// Only accepted for a known (live) reader; the HTTP layer turns a false return into a 400.
// Copy user text into a fixed buffer, fit for a hand-built JSON string and for display: control characters
// become spaces (jstr() only escapes quote/backslash), and a cut that would land inside a UTF-8 sequence
// drops that whole sequence instead of leaving half of it behind.
static void sanitizeText(char *buf, size_t cap, const char *in) {
  strlcpy(buf, in ? in : "", cap);
  for (char *c = buf; *c; c++) if ((uint8_t)*c < 0x20) *c = ' ';
  size_t n = strlen(buf), i = n;
  while (i && ((uint8_t)buf[i - 1] & 0xC0) == 0x80) i--;    // back over continuation bytes
  if (i && (uint8_t)buf[i - 1] >= 0xC0) {                   // lead byte: sequence complete?
    uint8_t lead = (uint8_t)buf[i - 1];
    size_t need = lead >= 0xF0 ? 4 : lead >= 0xE0 ? 3 : 2;
    if (n - (i - 1) < need) n = i - 1;                      // incomplete -> drop the whole sequence
  }
  buf[n] = 0;
}

bool gw_set_reader_name(const uint8_t handle[3], const char *name) {
  char buf[25];
  sanitizeText(buf, sizeof buf, name);
  for (auto &r : readers)
    if (r.used && !memcmp(r.handle, handle, 3)) {
      saveName(handle, buf);
      strlcpy(r.name, buf, sizeof r.name);
      r.mqttDiscovered = false;   // re-announce HA discovery so the device shows the new name
      return true;
    }
  return false;
}
// Set (or clear, with "") a reader's free-text note. Unlike the name this is not an HA device name, so no
// discovery re-announce is needed -- the note rides along in the reader's state JSON and its own sensor.
bool gw_set_reader_note(const uint8_t handle[3], const char *note) {
  char buf[49];
  sanitizeText(buf, sizeof buf, note);
  for (auto &r : readers)
    if (r.used && !memcmp(r.handle, handle, 3)) {
      saveNote(handle, buf);
      strlcpy(r.note, buf, sizeof r.note);
      r.mqttDiscovered = false;   // (re)publish or clear the Note sensor, see publishDiscovery()
      return true;
    }
  return false;
}

// Set (or clear, with "") a reader's dashboard box layout. Purely cosmetic web-UI state; the browser builds
// the string, but we keep only the allowed characters (box keys are [a-z], plus ',' and '-') and drop control
// chars so a malformed value can never break the hand-built JSON. NO MQTT re-publish — this touches nothing
// outside the web dashboard.
bool gw_set_reader_boxcfg(const uint8_t handle[3], const char *cfg) {
  char buf[sizeof(((Reader*)0)->boxcfg)];
  size_t j = 0;
  for (const char *c = cfg ? cfg : ""; *c && j + 1 < sizeof buf; c++)
    if ((*c >= 'a' && *c <= 'z') || *c == ',' || *c == '-') buf[j++] = *c;
  buf[j] = 0;
  for (auto &r : readers)
    if (r.used && !memcmp(r.handle, handle, 3)) {
      saveBoxCfg(handle, buf);
      strlcpy(r.boxcfg, buf, sizeof r.boxcfg);
      return true;
    }
  return false;
}
// Set (or clear, with a negative price) a reader's price override / day-night tariff / §14a HT-ST-NT tariff.
// Persisted like name/boxcfg. The caller always sends the full set together (see /api/reader/price in
// gateway_web.cpp), so there's no risk of ending up with a partially-updated, inconsistent combination.
// tariffMode is the sole switch between the two schemes (0 off, 1 day/night, 2 HT/ST/NT) -- nightTariffOn is
// still stored/persisted for firmware-rollback compatibility (see loadPriceCfg()) but every code path that
// decides live behavior (historyService()'s bucketing, the cost calc) checks tariffMode, never this flag
// directly, so setting nightOn=true with tariffMode=2 can never leave both schemes fighting over the same
// import delta.
bool gw_set_reader_price(const uint8_t handle[3], float priceCent, float exportCent,
                          bool nightOn, uint8_t nightStart, uint8_t nightEnd, float nightPriceCent,
                          uint8_t tariffMode, float htPriceCent, float ntPriceCent,
                          uint16_t ht0s, uint16_t ht0e, uint16_t ht1s, uint16_t ht1e,
                          uint16_t nt0s, uint16_t nt0e, uint16_t nt1s, uint16_t nt1e,
                          uint8_t ht0d, uint8_t ht1d, uint8_t nt0d, uint8_t nt1d) {
  (void)nightOn;   // superseded by the tariffMode-derived value below -- kept as a param for API stability
  for (auto &r : readers)
    if (r.used && !memcmp(r.handle, handle, 3)) {
      uint8_t oldMode = r.tariffMode;
      r.priceCentOverride = priceCent; r.exportCentOverride = exportCent;
      r.tariffMode = (tariffMode <= 2) ? tariffMode : 0;
      // Derived, not taken from the caller's nightOn -- this is what keeps switching modes (e.g. 1 -> 2 -> 0)
      // from ever leaving a stale "night active" flag that isNightNow()/historyService() would otherwise
      // still see for a reader that's no longer actually in day/night mode.
      r.nightTariffOn = (r.tariffMode == 1);
      r.nightStartHour = (uint8_t)(nightStart % 24); r.nightEndHour = (uint8_t)(nightEnd % 24);
      r.nightPriceCent = nightPriceCent;
      r.htPriceCent = htPriceCent; r.ntPriceCent = ntPriceCent;
      // a START is a minute of the day; an END may also be 24:00 = OBI_DAY_MINUTES (end of the day)
      auto st = [](uint16_t v) -> uint16_t { return (uint16_t)(v % OBI_DAY_MINUTES); };
      auto en = [](uint16_t v) -> uint16_t { return v > OBI_DAY_MINUTES ? (uint16_t)(v % OBI_DAY_MINUTES) : v; };
      auto dy = [](uint8_t v) -> uint8_t { return v & OBI_DAYS_ALL; };
      r.htStart[0] = st(ht0s); r.htEnd[0] = en(ht0e);
      r.htStart[1] = st(ht1s); r.htEnd[1] = en(ht1e);
      r.ntStart[0] = st(nt0s); r.ntEnd[0] = en(nt0e);
      r.ntStart[1] = st(nt1s); r.ntEnd[1] = en(nt1e);
      r.htDays[0] = dy(ht0d); r.htDays[1] = dy(ht1d);
      r.ntDays[0] = dy(nt0d); r.ntDays[1] = dy(nt1d);
      savePriceCfg(handle, r);
      // A tariff-mode change alters which zone-breakdown sensors are relevant (day/night vs HT/ST/NT) --
      // re-announce so HA drops the no-longer-relevant ones and picks up the newly-relevant ones (see
      // publishDiscovery() in gateway_web.cpp, which clears/(re)publishes each one based on tariffMode).
      // Same mechanism already used for a rename; harmless/idempotent if the mode didn't actually change.
      if (r.tariffMode != oldMode) r.mqttDiscovered = false;
      return true;
    }
  return false;
}
// Enumerating an NVS namespace is the one place the IDF 4 / IDF 5 APIs differ (iterator by return value
// vs. by out-parameter), so the difference is confined to these two wrappers.
#if defined(ESP_IDF_VERSION_MAJOR) && ESP_IDF_VERSION_MAJOR >= 5
static inline nvs_iterator_t nvsFirstKey(const char *ns) {
  nvs_iterator_t it = nullptr;
  return nvs_entry_find("nvs", ns, NVS_TYPE_ANY, &it) == ESP_OK ? it : nullptr;
}
static inline nvs_iterator_t nvsNextKey(nvs_iterator_t it) {
  // on anything but ESP_OK (including "no more entries") the iterator is released and nulled for us
  return nvs_entry_next(&it) == ESP_OK ? it : nullptr;
}
#else
static inline nvs_iterator_t nvsFirstKey(const char *ns) { return nvs_entry_find("nvs", ns, NVS_TYPE_ANY); }
static inline nvs_iterator_t nvsNextKey(nvs_iterator_t it) { return nvs_entry_next(it); }
#endif

// The "obiassign" namespace is the source of truth for which readers SHOULD be here, and its keys ARE the
// handles (6 hex chars, see uuidKey()), so they are enumerated directly rather than mirrored into a second
// list that could drift out of sync.
// Two passes on purpose: collect the handles while the iterator is open, then read the stored flag and the
// name through Preferences afterwards, so no NVS handle is ever opened underneath a live iterator.
// This costs ~16 flash reads plus three Preferences handles per reader, so it runs only when the list has
// actually changed (g_knownDirty) -- never per dashboard poll or MQTT publish.
#define GW_KNOWN_MAX 32
static GwKnownReader g_known[GW_KNOWN_MAX];
static int g_knownN = 0;

static void knownReadersRefresh() {
  uint8_t handles[GW_KNOWN_MAX][3];
  int found = 0;
  const int cap = GW_KNOWN_MAX;
  nvs_iterator_t it = nvsFirstKey("obiassign");
  while (it && found < cap) {
    nvs_entry_info_t info;
    nvs_entry_info(it, &info);
    if (strlen(info.key) == 6) {
      uint8_t h[3];
      bool ok = true;
      for (int i = 0; i < 3 && ok; i++) {
        char b[3] = {info.key[i * 2], info.key[i * 2 + 1], 0};
        if (!isxdigit((unsigned char)b[0]) || !isxdigit((unsigned char)b[1])) ok = false;
        else h[i] = (uint8_t)strtol(b, nullptr, 16);
      }
      if (ok && !isIgnoredHandle(h)) { memcpy(handles[found], h, 3); found++; }
    }
    it = nvsNextKey(it);
  }
  if (it) nvs_release_iterator(it);   // only reachable when we stopped at the cap
  int n = 0;
  for (int i = 0; i < found; i++) {
    if (!loadAssigned(handles[i])) continue;      // a stale or false entry is not a bound reader
    memcpy(g_known[n].handle, handles[i], 3);
    g_known[n].name[0] = 0;
    loadName(handles[i], g_known[n].name, sizeof g_known[n].name);
    // the EFFECTIVE interval, like addReader() gives a live slot: 0 in NVS just means "never configured"
    { uint16_t iv = loadInterval(handles[i]); g_known[n].interval = iv ? iv : OBI_DEFAULT_INTERVAL; }
    n++;
  }
  g_knownN = n;
}

// Every reader PERSISTED as bound to this gateway, whether or not it currently has a live slot.
// readers[] only ever holds readers that have transmitted since boot, so a reader whose battery died while
// the gateway was restarting is not in it -- it would silently vanish from the dashboard instead of being
// flagged, which is what this exists for. Served from the RAM cache above; call it from the main/web task.
int gw_known_readers(GwKnownReader *out, int max) {
  if (!out || max <= 0) return 0;
  if (g_knownDirty) { g_knownDirty = false; knownReadersRefresh(); }
  int n = 0;
  for (int i = 0; i < g_knownN && n < max; i++) out[n++] = g_known[i];
  return n;
}

// Open a window during which every announcing reader is auto-accepted (default 3 min from the web button).
void gw_pair_all(uint16_t seconds) {
  g_pairUntil = millis() + (uint32_t)seconds * 1000;
  Serial.printf("[pair] auto-pair window open for %u s\n", seconds);
}
uint32_t gw_pair_remaining_s() { return pairWindowActive() ? (g_pairUntil - millis()) / 1000 : 0; }

// Energy ACK (cmd 38 for cmd37-family, cmd 40 for the live/39 family). The reader WAITS for this
// after every report; without it, it retries every ~5-6 s. The ack carries the upload interval
// (reader applies it directly) and a firmware version (== current 57 = no OTA; != 57 triggers OTA).
// Wire (6 B) reversed from sub_4201471C / sub_5AE4: [crc_lo][crc_hi][version][int_hi][int_lo][flag],
// crc16 over bytes [2..6]. Not TEA — just the standard frame XOR on top.
static void sendEnergyAck(Reader *r, uint8_t rxcmd, uint8_t version) {
  if (!r->haveKey) return;                          // the ack is TEA-encrypted with the reader's key
  uint16_t interval = r->setInterval ? r->setInterval : OBI_DEFAULT_INTERVAL;
  // plaintext: 6 meaningful bytes padded to 8 (TEA block). CRC16 covers only bytes [2..6].
  //   [crc_lo][crc_hi][version][int_hi][int_lo][flag][pad][pad]
  uint8_t a[8] = {0};
  a[2] = version;
  a[3] = interval >> 8; a[4] = interval & 0xFF; a[5] = 0;
  uint16_t c = obi_crc16(a + 2, 4);
  a[0] = c & 0xFF; a[1] = c >> 8;
  obi_tea_ecb_encrypt(a, 8, r->key);                // reader TEA-decrypts it (sub_9C30) before the CRC check
  uint8_t cmd = (rxcmd == OBI_CMD_ENERGY_LIVE_D || rxcmd == OBI_CMD_ENERGY_RT || rxcmd == 25) ? 40 : 38;
  uint8_t f[16];
  size_t n = obi_build_frame(f, r->handle, cmd, a, sizeof(a));   // frame-level XOR on top
  txFrame(f, n, "ack");
}

// Legacy "_c" energy ACK — the OLD readers (cmd 24 / 25, softver 3x) ack on cmd 24->56, 25->57.
// FULLY reversed from the v1.0.1 reader handler sub_B7A0 (registered for cmd 56/57 via sub_5FD0):
// the reader REQUIRES the ack **TEA-encrypted**, length a multiple of 8 (it rejects anything else),
// decrypts with its ECDH key, then checks:
//   payload[0] = VERSION   -> ==0 or ==32(own) = no-op; != own for 3 consecutive acks => SCB_AIRCR reset
//                             into the bootloader to pull firmware (sub_A930).
//   payload[3..4] = crc16 (OBI split-table = obi_crc16) over payload[0..2]  (a1[3]=lo, a1[4]=hi).
// So: [version][0xFF][abs(rssi)][crc_lo][crc_hi][0][0][0], TEA-encrypt, send on cmd 56/57.
static void sendLegacyAck(Reader *r, uint8_t rxcmd, uint8_t version, float rssi) {
  if (!r->haveKey) return;                           // ack is TEA-encrypted with the reader's key
  uint8_t b[8] = {0};
  b[0] = version;
  // b[1] = interval byte. Both the v38-family reader (sub_600C) and the v1.0.1/v32 reader (ACK handler
  // sub_AFA0 -> sub_5A00, repo numbering) apply interval = 2 * b[1] seconds; byte 0 or 255 selects their
  // 300 s default. The stock value here was 0xFF (=300 s); send the user-configured interval instead so the
  // dashboard interval control works for the cmd-24/25 readers too. "Live" (1 s) arrives as b[1] = 1, i.e.
  // interval 2, which these readers treat as live mode: cmd-25 frames on every power change, a full cmd-24
  // frame every 300 s. The CRC below is recomputed over the new bytes either way.
  uint16_t secs = r->setInterval ? r->setInterval : OBI_DEFAULT_INTERVAL;
  uint16_t half = secs / 2;                            // firmware doubles it: interval = 2 * byte
  if (half < 1)   half = 1;                            // 0/255 would select the reader's 300 s default
  if (half > 254) half = 254;
  b[1] = (uint8_t)half;
  b[2] = (uint8_t)(rssi < 0 ? -rssi : rssi);
  uint16_t c = obi_crc16(b, 3);
  b[3] = c & 0xFF; b[4] = c >> 8;
  obi_tea_ecb_encrypt(b, 8, r->key);                 // reader TEA-decrypts (sub_A1E0) before the CRC check
  uint8_t cmd = (rxcmd == 25) ? 57 : 56;
  uint8_t f[16];
  size_t n = obi_build_frame(f, r->handle, cmd, b, sizeof(b));
  txFrame(f, n, "ack-v32");
}

// Raw (unencrypted) "completedata" ACK for a plaintext-generation reader (no ECDH / no TEA — payloads
// are only handle-XOR'd, key = (h0+h1+h2)&0xFF = obi_xor_key). Fully reversed from reader_v1.0.0
// sub_B8DC (softver 24) and reader_v31.0.0 completedata_on_ack_ota (softver 31): the handler is
// registered on wire cmd (energy_cmd | 0x20) — so v24 (energy cmd 22) listens on cmd 54, v31 (energy
// cmd 19) on cmd 51. Payload is EXACTLY 3 bytes [version][interval_byte][pad]:
//   - interval: applied as interval = 2 * interval_byte seconds (sub_63A0; byte 0 or 255 -> 300 s).
//   - version:  0 or the reader's own softver = no-op; ANY other value seen 3x in a row => the reader
//               arms the 0x3782 handoff record + SCB_AIRCR reset into the bootloader to pull an OTA.
// No key needed — the outer handle-XOR (obi_build_frame) already matches what the reader expects.
static void sendCompletedataRaw(Reader *r, uint8_t ackCmd, uint8_t version) {
  uint16_t secs = r->setInterval ? r->setInterval : OBI_DEFAULT_INTERVAL;
  uint16_t half = secs / 2;                          // firmware doubles it: interval = 2 * byte
  if (half < 1)   half = 1;                           // 0/255 would select the reader's 300 s default
  if (half > 254) half = 254;
  uint8_t pl[3] = { version, (uint8_t)half, 0x00 };   // [version][interval_byte][pad]
  uint8_t f[16];
  size_t n = obi_build_frame(f, r->handle, ackCmd, pl, sizeof(pl));
  txFrame(f, n, version ? "otaCd" : "intervalCd");
}

// ============ reader firmware OTA over LoRa (cmd 33 request -> cmd 34 serve) ============
// The reader's MAIN firmware, on 3 ACKs advertising a version != its current, resets into its
// BOOTLOADER, which then PULLS the image 64 bytes at a time (cmd 33). We serve cmd 34 exactly like
// the real gateway (lora_p0_cmd33_handler): metadata for offset 0xFFFFFFFF, else a 64-byte block.
// XOR-framed (not TEA). The reader's bootloader validates the image before flashing, so a wrong
// serve is rejected — it doesn't run a corrupt image.
static uint8_t *g_ota = nullptr;
static uint32_t g_otaSize = 0, g_otaGot = 0, g_otaServed = 0;
static uint32_t g_otaPos = 0;          // end of the last block served in the current pass
static uint8_t  g_otaPass = 0;         // pull passes; a restart from a lower offset starts a new one
static uint8_t  g_otaTarget[3] = {0};
static uint8_t  g_otaVersion = 1;
static bool     g_otaActive = false;
static bool     g_otaPulled = false;   // target actually requested a block (entered its bootloader for THIS OTA)
static uint32_t g_otaSfHoldMs = 0;     // keep the radio on SF7 this long past OTA completion (stray retries)
static uint32_t g_otaArmedMs = 0;      // millis() gw_ota_arm() was called -- see the SF7-switch grace period below

// Live-reconfigure the SX1262's spreading factor -- a plain SPI SetModulationParams write (RadioLib
// SX126x::setSpreadingFactor), NOT a reboot. standby() first because the datasheet only allows changing
// modulation params outside RX/TX; startReceive() resumes the normal listen loop right after. Used to jump
// to SF7 for the duration of a reader-OTA (see gw_ota_arm() below) and back to g_loraSF once it's done --
// separate from g_loraSF itself, which only changes what setup() applies on the NEXT boot.
static void applyLiveSF(uint8_t sf) {
  if (sf == g_liveSF) return;
  radio.standby();
  int st = radio.setSpreadingFactor(sf);
  radio.startReceive();
  if (st == RADIOLIB_ERR_NONE) { g_liveSF = sf; Serial.printf("[lora] live SF -> SF%d\n", sf); }
  else Serial.printf("[lora] setSpreadingFactor(%d) failed: %d\n", sf, st);
}

bool gw_ota_begin(const uint8_t handle[3], uint32_t total, uint8_t version) {
  if (g_ota) { free(g_ota); g_ota = nullptr; }
  if (!total || total > 512u * 1024) return false;
  g_ota = (uint8_t *)malloc(total);
  if (!g_ota) return false;
  g_otaSize = total; g_otaGot = 0; g_otaServed = 0; g_otaPulled = false;
  g_otaPos = 0; g_otaPass = 0;
  memcpy(g_otaTarget, handle, 3); g_otaVersion = version ? version : 1; g_otaActive = false;
  Serial.printf("[ota] begin %lu B -> %02X%02X%02X ver %u\n", (unsigned long)total, handle[0], handle[1], handle[2], g_otaVersion);
  return true;
}
void gw_ota_write(const uint8_t *data, uint32_t len) {
  if (g_ota && g_otaGot + len <= g_otaSize) { memcpy(g_ota + g_otaGot, data, len); g_otaGot += len; }
}
// How long to let the target's CURRENT app firmware keep running at its current SF after arming, before
// giving up and jumping the gateway to SF7 for the bootloader. The normal trigger (3 ACKs advertising a
// mismatched version) only reaches the reader over ITS current SF -- switching to SF7 immediately, before
// that has any chance to land, means an SF9-app reader never even sees the nudge to reset. Sized generously
// (45s) to cover a full announce->bind->ECDH handshake from scratch (e.g. right after a gateway reboot, ~
// 10-15s live-observed) PLUS a few report cycles for the mismatch nudge on a short upload_interval -- a
// tighter 15s was live-confirmed too short when the reader also had to re-pair from zero. A reader
// configured with a long interval (tens of seconds to minutes) may still need this OTA re-armed once it's
// actually had a chance to report and notice the mismatch -- this is a pragmatic default, not a guarantee
// for every interval.
static const uint32_t OTA_SF9_GRACE_MS = 45000;

bool gw_ota_arm() {
  if (!g_ota || g_otaGot != g_otaSize) { Serial.printf("[ota] arm fail %lu/%lu\n", (unsigned long)g_otaGot, (unsigned long)g_otaSize); return false; }
  g_otaActive = true;
  g_otaArmedMs = millis();
  g_otaSfHoldMs = 0;
  // Deliberately does NOT force SF7 here (see OTA_SF9_GRACE_MS above) -- stays on whatever SF is currently
  // live so the target's app firmware (if that's where it currently is) can receive the mismatched-version
  // ACK and reset into its bootloader on its own. The loraTask() loop below switches to SF7 once either the
  // grace period elapses or the target is confirmed already pulling (both handled there uniformly).
  Serial.println("[ota] armed — advertising new version in the ACK; reader will reset & pull");
  return true;
}
void gw_ota_cancel() {
  g_otaActive = false; g_otaPulled = false; if (g_ota) { free(g_ota); g_ota = nullptr; } g_otaSize = 0;
  g_otaSfHoldMs = millis() + 3000;   // give a few seconds for any in-flight retry before reverting SF
}
bool gw_ota_active() { return g_otaActive; }
uint32_t gw_ota_size() { return g_otaSize; }
uint32_t gw_ota_progress() { return g_otaServed > g_otaSize ? g_otaSize : g_otaServed; }
uint32_t gw_ota_pos() { return g_otaPos; }
uint8_t  gw_ota_pass() { return g_otaPass; }

// Track one served block. A request below the current pass (not a retry of the same block) means the
// reader started over: a legacy bootloader re-pulls the whole image when it rejects it (bad CRC, image too
// large), so a second pass is a warning sign and a third almost certainly a loop.
static void otaTrackBlock(uint32_t pos) {
  if (pos >= g_otaSize) return;
  if ((g_otaPass == 0 || pos + 64 < g_otaPos) && g_otaPass < 255) g_otaPass++;
  g_otaPos = pos + 64 > g_otaSize ? g_otaSize : pos + 64;
  if (g_otaPos > g_otaServed) g_otaServed = g_otaPos;
}
void gw_ota_target(uint8_t out[3]) { memcpy(out, g_otaTarget, 3); }

// serve one cmd-33 request. request payload = [f0][deviceType][f2][offset:4 big-endian]
static void serveOtaRequest(const uint8_t handle[3], const uint8_t *req, size_t rlen) {
  if (rlen < 7 || !g_ota) return;
  uint8_t type = req[1];
  const uint8_t *ob = req + 3;
  uint32_t pos = ((uint32_t)ob[0] << 24) | (ob[1] << 16) | (ob[2] << 8) | ob[3];
  if (pos == 0xFFFFFFFF) {                             // metadata
    uint8_t m[13] = {0};
    m[0] = type; m[1] = m[2] = m[3] = m[4] = 0xFF; m[5] = 0; m[6] = g_otaVersion;
    m[7] = g_otaSize >> 24; m[8] = g_otaSize >> 16; m[9] = g_otaSize >> 8; m[10] = g_otaSize;
    uint16_t hc = obi_crc16(g_ota, g_otaSize);
    m[11] = hc & 0xFF; m[12] = hc >> 8;
    uint8_t f[24]; size_t n = obi_build_frame(f, handle, 34, m, sizeof(m));
    txFrame(f, n, "ota-meta");
    Serial.printf("[ota] meta -> size %lu ver %u\n", (unsigned long)g_otaSize, g_otaVersion);
  } else {                                             // 64-byte block
    uint8_t b[72] = {0};
    b[0] = type; b[1] = ob[0]; b[2] = ob[1]; b[3] = ob[2]; b[4] = ob[3]; b[5] = g_otaVersion;
    uint32_t avail = pos < g_otaSize ? (g_otaSize - pos < 64 ? g_otaSize - pos : 64) : 0;
    if (avail) memcpy(b + 6, g_ota + pos, avail);
    uint16_t bc = obi_crc16(b + 6, 64);
    b[70] = bc & 0xFF; b[71] = bc >> 8;
    uint8_t f[80]; size_t n = obi_build_frame(f, handle, 34, b, sizeof(b));
    char note[16]; snprintf(note, sizeof note, "b@%u", (unsigned)pos);
    txFrame(f, n, note);
    otaTrackBlock(pos);
    if (g_otaServed >= g_otaSize) {                   // whole image served -> stop advertising the version
      g_otaActive = false;
      g_otaSfHoldMs = millis() + 3000;   // give the reader a few seconds to re-request a block if its own CRC check fails
      Serial.println("[ota] full image served — disarmed (reader will validate & flash)");
    }
  }
}

// Wait until this many µs after the reader's request (RxDone) before sending the OTA block, so the reader
// has finished its TX->RX turnaround and is actually listening. Answering too early (the C3 does it in
// ~1.8 ms) means the block preamble arrives before the reader's RX is open -> it misses it -> 1 s retry.
#ifndef OTA_RESP_DELAY_US
#define OTA_RESP_DELAY_US 8000
#endif
static inline void otaRespWait() { while ((uint32_t)(micros() - g_reqMicros) < OTA_RESP_DELAY_US) {} }

// LEGACY OTA used by the reader BOOTLOADER. Response cmd = reqCmd | 0x20 (cmd21->53, cmd20->52). type 0x10.
// request 6B = [f0][f1][offset:4 LE]; readPos = big-endian of those 4 bytes.
//   metadata (offset FFFFFFFF), 12B (both): [offset:4=FF][field][version][size:4 BE][crc16(image):2]
//   cmd21 block, 71B: [offset:4 echo][f1=req[1]][crc16(block):2][64B block]   (crc BEFORE block)
//   cmd20 block, 69B: [offset:4 echo][version][64B block]                      (NO crc)
static void serveOtaLegacy(const uint8_t handle[3], uint8_t reqCmd, const uint8_t *req, size_t rlen) {
  if (rlen < 6 || !g_ota) return;
  uint8_t rc = reqCmd | 0x20;
  const uint8_t *ob = req + 2;
  uint32_t pos = ((uint32_t)ob[0] << 24) | (ob[1] << 16) | (ob[2] << 8) | ob[3];   // BE read position
  if (pos == 0xFFFFFFFF) {                            // metadata (identical for cmd 20 & 21)
    uint8_t m[12] = {0};
    m[0] = m[1] = m[2] = m[3] = 0xFF; m[4] = 0; m[5] = g_otaVersion;
    m[6] = g_otaSize >> 24; m[7] = g_otaSize >> 16; m[8] = g_otaSize >> 8; m[9] = g_otaSize;
    uint16_t c = obi_crc16(g_ota, g_otaSize);
    m[10] = c & 0xFF; m[11] = c >> 8;
    uint8_t f[24]; size_t n = obi_build_frame(f, handle, rc, m, sizeof(m));
    txFrame(f, n, "ota-meta");
    Serial.printf("[ota%u] meta size %lu ver %u crc %04x\n", reqCmd, (unsigned long)g_otaSize, g_otaVersion, c);
  } else {
    uint32_t avail = pos < g_otaSize ? (g_otaSize - pos < 64 ? g_otaSize - pos : 64) : 0;
    uint8_t b[71] = {0}; size_t blen;
    b[0] = ob[0]; b[1] = ob[1]; b[2] = ob[2]; b[3] = ob[3];   // echo offset
    if (reqCmd == 21) {                                       // 71B: [off:4][f1][crc:2][64B]
      b[4] = req[1];
      if (avail) memcpy(b + 7, g_ota + pos, avail);
      uint16_t c = obi_crc16(b + 7, 64);
      b[5] = c & 0xFF; b[6] = c >> 8;
      blen = 71;
    } else {                                                  // cmd 20 -> 69B: [off:4][ver][64B]
      b[4] = g_otaVersion;
      if (avail) memcpy(b + 5, g_ota + pos, avail);
      blen = 69;
    }
    uint8_t f[80]; size_t n = obi_build_frame(f, handle, rc, b, blen);
    uint32_t lat = (uint32_t)(micros() - g_reqMicros);        // RxDone -> just before TX = our response latency
    char note[24]; snprintf(note, sizeof note, "b@%u %uus", (unsigned)pos, (unsigned)lat);
    txFrame(f, n, note);
    otaTrackBlock(pos);
    Serial.printf("[ota%u] @%lu  %lu/%lu\n", reqCmd, (unsigned long)pos, (unsigned long)g_otaServed, (unsigned long)g_otaSize);
  }
}

// ---- outgoing frames -------------------------------------------------------
static uint16_t g_beaconCtr = 0;

static void sendBeacon() {
  uint8_t pl[14];
  memcpy(pl, GWID, 6);
  pl[6] = 0xFF; pl[7] = 0x00; pl[8] = 0x00;
  uint32_t up = millis() / 1000;
  pl[9] = up >> 16; pl[10] = up >> 8; pl[11] = up;        // coarse uptime (reader only checks gwid)
  pl[12] = g_beaconCtr >> 8; pl[13] = g_beaconCtr; g_beaconCtr++;
  uint8_t f[32];
  size_t n = obi_build_frame(f, OBI_BROADCAST, OBI_CMD_TIME_BEACON, pl, sizeof(pl));
  txFrame(f, n, "beacon");
}

static void sendScan() {
  uint8_t f[8];
  size_t n = obi_build_frame(f, OBI_BROADCAST, OBI_CMD_SCAN_REQ, nullptr, 0);
  txFrame(f, n, "scan");
}

static void sendBind(Reader *r) {
  uint8_t pl[8];
  uint16_t crc = obi_crc16(GWID, 6);
  pl[0] = crc & 0xFF; pl[1] = crc >> 8;                   // reader checks (p0<<8|p1) == its crc16(gwid)
  memcpy(pl + 2, GWID, 6);
  uint8_t f[16];
  size_t n = obi_build_frame(f, r->handle, OBI_CMD_BIND, pl, sizeof(pl));
  txFrame(f, n, "bind");
  r->lastBind = millis();
}

// The legacy v32 reader (cloud "1.0.1") announces with cmd 17 and expects an empty cmd 49 ack
// ("dealBind old cmd"). This ack is a plaintext control frame (only the outer frame XOR) — the reader
// still runs the ECDH exchange (cmd 32) afterwards and TEA-encrypts its energy, exactly like 1.2.x.
// cmd 49 = OBI old-bind ack.
static void sendActivateOld(Reader *r) {
  uint8_t f[8];
  size_t n = obi_build_frame(f, r->handle, 49, nullptr, 0);
  txFrame(f, n, "act49");
  r->lastBind = millis();
}

// 1.0.x reconnect: reader sends cmd 18, gateway replies cmd 50 = [interval-map, rssi]
// (lora_p0_cmd18_handler). The map byte is 0 on a fresh gateway; rssi is what we measured.
static void sendReconnectAck(Reader *r, float rssi) {
  uint8_t pl[2] = { 0x00, (uint8_t)(int8_t)rssi };
  uint8_t f[8];
  size_t n = obi_build_frame(f, r->handle, 50, pl, sizeof(pl));
  txFrame(f, n, "recon50");
  r->lastBind = millis();
}

static void sendEcdhReply(Reader *r) {
  uint8_t f[80];
  size_t n = obi_build_frame(f, r->handle, OBI_CMD_ECDH, g_ourPub, 64);
  txFrame(f, n, "ecdh");
}

// addressed scan ack — a fresh 1.2.x reader announces (cmd 35) then waits ~300 ms for cmd 36
// to advance from its scan phase into the bind phase (reader sub_5968 -> sub_831C). Our periodic
// broadcast cmd 36 misses that window, so we send an addressed one right after the announce.
static void sendScanAck(Reader *r) {
  uint8_t f[8];
  size_t n = obi_build_frame(f, r->handle, OBI_CMD_SCAN_REQ, nullptr, 0);   // cmd 36
  txFrame(f, n, "scan36");
  r->lastBind = millis();
}

// A reader announces via one of several commands depending on generation + state:
//   cmd 17 (legacy announce), cmd 18 (legacy reconnect), cmd 35 (1.2.x DevicesScan announce),
//   cmd 58 (1.2.x reconnect). We don't always know which, so send every ack — the reader
//   acts on the one it understands and ignores the rest.
static void sendPairAcks(Reader *r, float rssi) {
  sendScanAck(r);            // cmd 36  (advance a fresh 1.2.x reader: scan phase -> bind phase)
  sendBind(r);               // cmd 59  (1.2.x bind: [crc16(gwid)][gwid])
  sendActivateOld(r);        // cmd 49  (legacy announce ack)
  sendReconnectAck(r, rssi); // cmd 50  (legacy reconnect ack)
}

// ---- energy parse (exact layout from gateway meter_parse_payload) ----------
// [0:2] crc16(pl[2:22]) BE  [2] softver  [3] hardver  [4] battery(*20 mV)
// [5] flags: b0 infrared, b1 lowpower   [6:10] import energy (BE u32)
// [10:14] export energy   [14:18] power (BE u32, 0x7FFFFFFF = n/a)  [18:22] time/interval
static uint32_t rd_be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | (p[1] << 16) | (p[2] << 8) | p[3];
}
// quiet CRC check (1.2.x layout): does this candidate plaintext have a valid internal crc16?
static bool energyValid(const uint8_t *pl, size_t n) {
  if (n < 22) return false;
  uint16_t stored = (pl[0] << 8) | pl[1];
  uint16_t calc   = obi_crc16(pl + 2, 20);
  return stored == calc || stored == (uint16_t)((calc << 8) | (calc >> 8));
}
// plausibility check for the legacy layout (no crc): sane hardver + battery in range
static bool legacyValid(const uint8_t *pl, size_t n) {
  if (n < 16) return false;
  uint16_t mv = 20 * pl[2];
  return pl[1] < 50 && mv >= 1500 && mv <= 4500;
}

// The energy VALUE sanity filter (issue #51) and the stuck-at-zero rule (issue #99) live in
// include/energy_filter.h, pulled in via reader.h: pure arithmetic, so the host tests can drive the
// very same predicates this applies below.

// legacy 3x.x / 1.0.x layout (gateway sub_4200BCFC): softver[0] hardver[1] battery[2]
// flags[3] (b0 ir, b1 lowpower, b2 timesync) pos[4:8]BE neg[8:12]BE power[12:16]BE. No leading crc.
static bool printEnergyOld(const uint8_t *pl, size_t n) {
  if (n < 16) return false;
  bool sane = pl[0] < 200 && pl[1] < 200;
  Serial.printf("    [legacy] softver=%u hardver=%u battery=%u mV infrared=%u lowpower=%u timesync=%u\n",
                pl[0], pl[1], 20 * pl[2], pl[3] & 1, (pl[3] >> 1) & 1, (pl[3] >> 2) & 1);
  Serial.printf("    [legacy] pos_power=%lu neg_power=%lu power=%lu\n",
                (unsigned long)rd_be32(pl + 4), (unsigned long)rd_be32(pl + 8),
                (unsigned long)rd_be32(pl + 12));
  return sane;
}
static bool printEnergy(const uint8_t *pl, size_t n) {
  if (n < 22) { Serial.println("    (payload too short)"); return false; }
  uint16_t crcStored = (pl[0] << 8) | pl[1];
  uint16_t crcCalc   = obi_crc16(pl + 2, 20);
  bool crcOk = crcStored == crcCalc || crcStored == (uint16_t)((crcCalc << 8) | (crcCalc >> 8));
  uint8_t  flags   = pl[5];
  uint32_t import  = rd_be32(pl + 6);
  uint32_t export_ = rd_be32(pl + 10);
  uint32_t power   = rd_be32(pl + 14);
  Serial.printf("    crc=%s softver=%u hardver=%u battery=%u mV infrared=%u lowpower=%u\n",
                crcOk ? "ok" : "BAD", pl[2], pl[3], 20 * pl[4], flags & 1, (flags >> 1) & 1);
  Serial.printf("    import=%lu export=%lu ", (unsigned long)import, (unsigned long)export_);
  if (power == 0x7FFFFFFF) Serial.println("power=n/a");
  else                     Serial.printf("power=%ld\n", (long)power);
  return crcOk;
}

// Byte-range-annotated breakdown of a decrypted energy payload, for the /radio live view (see
// gw_radio_log_dec) -- "[byte range]label=value" per field, so it's visible at a glance which bytes of
// the cleartext produce which decoded value. Mirrors the exact field layout printEnergy()/printEnergyOld()
// above already use; kept as separate functions (rather than having those return a String) so the
// Serial-log path stays untouched.
static String describeEnergy(const uint8_t *pl, size_t n) {
  if (n < 22) return "(payload too short)";
  uint16_t crcStored = (pl[0] << 8) | pl[1];
  uint16_t crcCalc   = obi_crc16(pl + 2, 20);
  bool crcOk = crcStored == crcCalc || crcStored == (uint16_t)((crcCalc << 8) | (crcCalc >> 8));
  uint8_t  flags   = pl[5];
  uint32_t import  = rd_be32(pl + 6);
  uint32_t export_ = rd_be32(pl + 10);
  uint32_t power   = rd_be32(pl + 14);
  char buf[150];
  if (power == 0x7FFFFFFF)
    snprintf(buf, sizeof buf,
      "[0:2]crc=%s [2]sv=%u [3]hv=%u [4]batt=%umV [5]flags=0x%02X(ir=%u,lp=%u) [6:10]imp=%lu [10:14]exp=%lu [14:18]pow=n/a",
      crcOk ? "ok" : "BAD", pl[2], pl[3], 20 * pl[4], flags, flags & 1, (flags >> 1) & 1,
      (unsigned long)import, (unsigned long)export_);
  else
    snprintf(buf, sizeof buf,
      "[0:2]crc=%s [2]sv=%u [3]hv=%u [4]batt=%umV [5]flags=0x%02X(ir=%u,lp=%u) [6:10]imp=%lu [10:14]exp=%lu [14:18]pow=%ld",
      crcOk ? "ok" : "BAD", pl[2], pl[3], 20 * pl[4], flags, flags & 1, (flags >> 1) & 1,
      (unsigned long)import, (unsigned long)export_, (long)power);
  String s(buf);
  if (n >= 30) {   // TARIFF_REGS reader build: 1.8.1 / 1.8.2 appended after the CRC-covered block
    uint32_t t1 = rd_be32(pl + 22), t2 = rd_be32(pl + 26);
    char tb[64];
    snprintf(tb, sizeof tb, " [22:26]t1=%s [26:30]t2=%s",
             obi_na(t1) ? "n/a" : String((unsigned long)t1).c_str(),
             obi_na(t2) ? "n/a" : String((unsigned long)t2).c_str());
    s += tb;
  }
  return s;
}
static String describeEnergyOld(const uint8_t *pl, size_t n) {
  if (n < 16) return "(payload too short)";
  char buf[130];
  snprintf(buf, sizeof buf,
    "[0]sv=%u [1]hv=%u [2]batt=%umV [3]flags=0x%02X(ir=%u,lp=%u,ts=%u) [4:8]pos=%lu [8:12]neg=%lu [12:16]pow=%lu",
    pl[0], pl[1], 20 * pl[2], pl[3], pl[3] & 1, (pl[3] >> 1) & 1, (pl[3] >> 2) & 1,
    (unsigned long)rd_be32(pl + 4), (unsigned long)rd_be32(pl + 8), (unsigned long)rd_be32(pl + 12));
  return String(buf);
}

// ---- RX handling -----------------------------------------------------------
static void handleRx() {
  uint8_t buf[256];
  int len = radio.getPacketLength();
  int st  = radio.readData(buf, len);
  radio.startReceive();
  if (st != RADIOLIB_ERR_NONE || len < 4) return;

  if (!web_night_mode()) led_blip(); // brief LED flash on any received LoRa frame (activity indicator)
  float rssi = radio.getRSSI();
  float snr  = radio.getSNR();       // SX1262 packet SNR (dB) — link margin, more telling than RSSI near the limit
  uint8_t handle[3] = { buf[0], buf[1], buf[2] };

  if (isIgnoredHandle(handle)) return;   // phantom id FFFFFD — drop entirely: no radio log, no reader, no reply

  // XOR-decode the whole frame (byte3..end) with the handle key — recovers cmd
  // and, for control frames, the plaintext payload (energy payload stays TEA).
  uint8_t d[256]; memcpy(d, buf, len);
  obi_xor(d, len, handle, 3);
  uint8_t cmd = d[3] & 0x3F;

  int rlogIdx = gw_radio_log('R', handle, cmd, len, (int)rssi, (int)snr, "", d, len);   // live radio view (/radio) — d = XOR-decoded frame; idx used below to attach the decrypted energy payload, if any
  // Always mark a known reader "seen" on ANY frame it sends (even ones we can't decode / don't ack),
  // so the UI keeps it fresh whether or not it's assigned/keyed.
  { Reader *seen = findReader(handle);
    if (seen) { seen->lastSeenMs = millis(); seen->lastRssi = rssi; seen->lastSnr = snr; } }

  Serial.printf("\nRX %02X%02X%02X cmd=%u len=%d rssi=%.0f\n", handle[0], handle[1], handle[2], cmd, len, rssi);

  // The reader (bootloader AND main firmware) needs a few ms to turn its radio TX->RX after sending; answer
  // any request too early and it isn't listening yet. Wait here so EVERY response (bind/ECDH/ack/OTA block)
  // lands in the reader's RX window — same fix that made the reader OTA fast, applied to all replies.
  // (skip for a foreign beacon: we never reply to it, so no need to burn the delay.)
  if (cmd != OBI_CMD_TIME_BEACON) otaRespWait();

  switch (cmd) {
    // The reader keeps sending its "find gateway" frame between energy reports and needs the
    // matching reply EVERY time (even when already keyed) or it stalls in the announce phase.
    // Reply per-command; do NOT touch an existing key here (a reset shows up as failed decrypts).
    case OBI_CMD_READER_ANNOUNCE: {                         // 17 legacy announce -> cmd 49
      Reader *r = addReader(handle); if (!r) break; r->lastRssi = rssi; r->lastSnr = snr;
      storeAnnounce(r, cmd, d + 4, len - 4);                 // legacy announce carries the UUID too
      Serial.printf("  %02X%02X%02X announce(17)%s\n", handle[0], handle[1], handle[2],
                    acceptReader(r) ? " -> cmd49" : " (unassigned — greyed, not bound)");
      if (r->assigned) { sendActivateOld(r); } break;
    }
    case 18: {                                              // legacy reconnect -> cmd 50
      Reader *r = addReader(handle); if (!r) break; r->lastRssi = rssi; r->lastSnr = snr;
      Serial.printf("  %02X%02X%02X reconnect(18)\n", handle[0], handle[1], handle[2]);
      if (acceptReader(r)) { sendReconnectAck(r, rssi); } break;
    }
    case 35: {                                              // 1.2.x DevicesScan announce -> cmd 36 + bind
      Reader *r = addReader(handle); if (!r) break; r->lastRssi = rssi; r->lastSnr = snr;
      storeAnnounce(r, cmd, d + 4, len - 4);                 // grab the 16-byte UUID + type + version
      Serial.printf("  %02X%02X%02X announce(35)%s\n", handle[0], handle[1], handle[2],
                    acceptReader(r) ? " -> cmd36+bind" : " (unassigned — greyed, not bound)");
      if (r->assigned) { sendScanAck(r); sendBind(r); } break;
    }
    case 58: {                                              // 1.2.x reconnect -> bind
      Reader *r = addReader(handle); if (!r) break; r->lastRssi = rssi; r->lastSnr = snr;
      Serial.printf("  %02X%02X%02X reconnect(58)\n", handle[0], handle[1], handle[2]);
      if (acceptReader(r)) { sendBind(r); } break;
    }
    case OBI_CMD_ECDH: {                                    // reader's 64-byte pubkey (XOR-decoded in d[])
      Reader *r = addReader(handle);
      if (!r) break;
      if (!acceptReader(r)) { Serial.println("  ecdh from unassigned reader — ignoring"); break; }
      if (len - 4 < 64) { Serial.println("  ecdh: short pubkey"); break; }
      uint8_t secret[32];
      if (obi_ecdh_compute(d + 4, secret)) {
        memcpy(r->key, secret, 16);                         // TEA key = first 16 of shared X
        r->haveKey = true;
        r->keyRestored = false;                             // freshly negotiated -- nothing to prove
        r->keySoftver = r->softver; r->keyHardver = r->hardver;   // 0/0 if this reader never decoded yet
        saveKey(r->handle, r->key, r->keySoftver, r->keyHardver); // survive the next reboot / firmware update
        Serial.print("  ECDH ok, TEA key = "); hexdump(r->key, 16); Serial.println();
        sendEcdhReply(r);                                   // send our pubkey back
      } else {
        Serial.println("  ECDH compute failed");
      }
      break;
    }
    case 33: {                                             // reader bootloader OTA pull (metadata/block)
      Reader *r = addReader(handle);                         // show a stuck-in-bootloader reader in the UI
      if (r) { r->lastRssi = rssi; r->lastSnr = snr; r->lastSeenMs = millis(); r->inBootloader = true; }
      if (g_otaActive && !memcmp(handle, g_otaTarget, 3)) { g_otaPulled = true; serveOtaRequest(handle, d + 4, len - 4); }
      else Serial.printf("  cmd33 (OTA pull) but no armed image for %02X%02X%02X\n", handle[0], handle[1], handle[2]);
      break;
    }
    case 20: case 21: {                                    // LEGACY bootloader OTA pull (cmd 20/21)
      Reader *r = addReader(handle);
      if (r) { r->lastRssi = rssi; r->lastSnr = snr; r->lastSeenMs = millis(); r->inBootloader = true; }
      if (g_otaActive && !memcmp(handle, g_otaTarget, 3)) { g_otaPulled = true; serveOtaLegacy(handle, cmd, d + 4, len - 4); }
      else Serial.printf("  cmd%u (OTA pull) but no armed image for %02X%02X%02X\n", cmd, handle[0], handle[1], handle[2]);
      break;
    }
    case OBI_CMD_ENERGY_U16: case OBI_CMD_ENERGY_U32: case OBI_CMD_ENERGY_RT:
    case 24: case 25:                                       // energy with trailing CRC16 (legacy reader)
    case OBI_CMD_ENERGY_D:   case OBI_CMD_ENERGY_LIVE_D: {
      Reader *r = addReader(handle);                        // learn its handle even from energy frames
      // ACK immediately — the reader is waiting for it and retries at ~5-6 s without it.
      // Normally advertise version 57 (no upgrade); when an OTA is armed for THIS reader, advertise
      // the new version so it resets after 3 acks and pulls the firmware.
      // Only ack ASSIGNED readers — an unassigned one is left to search (so another gateway can take it).
      if (r && acceptReader(r)) {
        // no-op version = 0, the UNIVERSAL no-op: every reader generation treats 0 (and its own softver)
        // as "no OTA available". Advertising a fixed 57 / the reader's softver is unsafe for a reader whose
        // no-op magic differs — e.g. the v38 meter reader treats only 0 or 38 as no-op, so a stray 57 (sent
        // in the window before we've decoded its softver, or by a plain default) looks like a real firmware
        // offer; after 3 such acks it arms its OTA marker and resets into the bootloader to pull an image
        // that isn't there, getting stuck in a cmd-33 loop (IR never reads -> no values). 0 avoids that for
        // all generations. The OTA target still gets the real new version to trigger a genuine update.
        uint8_t ver = (g_otaActive && !memcmp(r->handle, g_otaTarget, 3)) ? g_otaVersion : 0;
        if (cmd == 24 || cmd == 25) sendLegacyAck(r, cmd, ver, rssi);   // old v32 _c reader: cmd 56/57 TEA
        else                        sendEnergyAck(r, cmd, ver);          // 1.2.x _d reader: cmd 38/40 TEA
        // A keyless v3x reader (plaintext energy, never did ECDH) never gets the TEA ack above — both
        // ack builders bail on !haveKey. Drive it via the plaintext completedata ACK (cmd 51) instead:
        // carries the interval, and advertises the OTA version (0 = no-op) so an armed OTA still resets
        // the reader into the bootloader after 3 acks — no key needed.
        if (!r->haveKey && (cmd == OBI_CMD_ENERGY_U16 || cmd == OBI_CMD_ENERGY_U32 || cmd == OBI_CMD_ENERGY_RT)) {
          uint8_t rawver = (g_otaActive && !memcmp(r->handle, g_otaTarget, 3)) ? g_otaVersion : 0;
          sendCompletedataRaw(r, cmd | 0x20, rawver);    // ack cmd = energy_cmd | 0x20 (v24: 22->54)
        }
        // Just assigned a reader that is TEA-paired (has a key on its side from a previous gateway/session)
        // but we hold no key: nudge it to re-bind + re-ECDH right here in its RX window (the 3 s loop often
        // misses it). This is what turns "Add" into an actual re-pair on the air.
        if (!r->haveKey) sendPairAcks(r, rssi);
      }
      size_t plen = (len - 4) & ~0x7u;
      if (r && plen) {
        uint8_t p[256];
        const char *how = nullptr;  bool legacy = false;
        // The energy payload is always TEA-ECB with the per-device ECDH key — on the old v32 reader
        // (cloud "1.0.1") just as on 1.2.x (confirmed by pairing real hardware; the earlier "old readers
        // send a plaintext / 1-byte-XOR energy payload" assumption did NOT hold). So we only ever
        // TEA-decrypt: try the 1.2.x CRC layout first, then the legacy layout (no crc -> plausibility).
        if (r->haveKey) { memcpy(p, d + 4, plen); obi_tea_ecb_decrypt(p, plen, r->key);
                          if (energyValid(p, plen)) how = "tea/1.2.x"; }
        if (!how && r->haveKey) { memcpy(p, d + 4, plen); obi_tea_ecb_decrypt(p, plen, r->key);
                                  if (legacyValid(p, plen)) { how = "tea/legacy"; legacy = true; } }
        // Plaintext fallback — a reader that never completed the ECDH key exchange (e.g. an old firmware
        // freshly out of the bootloader) sends its energy UNENCRYPTED. ONLY for readers with no key, so a
        // paired reader's TEA ciphertext is never touched. The legacy layout has NO internal CRC — only a
        // loose plausibility check that WOULD false-match ciphertext — so restrict it to the legacy energy
        // commands (19/22/23); a 1.2.x reader (cmd 37/39) is never plaintext-legacy-decoded. The 1.2.x
        // layout carries its own CRC16, so that variant is safe to try on any command.
        bool legacyCmd = (cmd == OBI_CMD_ENERGY_U16 || cmd == OBI_CMD_ENERGY_U32 || cmd == OBI_CMD_ENERGY_RT);
        if (!how && !r->haveKey) { memcpy(p, d + 4, plen);
                                   if (energyValid(p, plen)) how = "plain/1.2.x"; }
        if (!how && !r->haveKey && legacyCmd) { memcpy(p, d + 4, plen);
                                   if (legacyValid(p, plen)) { how = "plain/legacy"; legacy = true; } }
        // A key restored from NVS that only matched the LEGACY layout has proved nothing: that check has no
        // CRC behind it and passes on ~11% of random plaintext, so a key the reader no longer holds could
        // publish garbage counters -- which would then STICK, because a repeating implausible value is
        // deliberately adopted as a new baseline (see energy_filter.h). Require the frame to reproduce the
        // softver/hardver stored with the key as well: random plaintext manages that about once in 600k
        // frames. Stored versions of 0 (ECDH done but no frame decoded before the reboot) never match, so
        // such a key is dropped a few frames down and re-negotiated -- i.e. exactly the behaviour of every
        // reboot before the key was persisted at all. A reader that updated its own firmware lands here
        // once too, and re-pairs.
        const char *held = nullptr;
        if (how && legacy && r->keyRestored && (p[0] != r->keySoftver || p[1] != r->keyHardver)) {
          held = how; how = nullptr;
        }
        if (how) {
          Serial.printf("  energy [%s]: ", how); hexdump(p, plen); Serial.println();
          if (legacy) printEnergyOld(p, plen); else printEnergy(p, plen);
          // show the cleartext payload + a byte-range-annotated field breakdown on /radio, next to the
          // still-TEA raw frame
          gw_radio_log_dec(rlogIdx, p, (int)plen, legacy ? describeEnergyOld(p, plen) : describeEnergy(p, plen));
          r->decoded = true; r->decFails = 0; r->inBootloader = false;   // back to normal app operation
          // The key behind this frame is confirmed now (CRC16 for 1.2.x, softver/hardver match for legacy).
          r->keyRestored = false;
          // Keep the stored version bytes current -- first decode after an ECDH, or the reader updated its
          // own firmware -- so the next restore can still check itself.
          if (r->haveKey) {
            uint8_t ksv = legacy ? p[0] : p[2], khv = legacy ? p[1] : p[3];
            if (ksv != r->keySoftver || khv != r->keyHardver) {
              r->keySoftver = ksv; r->keyHardver = khv;
              saveKey(r->handle, r->key, ksv, khv);
            }
          }
          // OTA auto-finish: if THIS reader pulled our armed image (was in its bootloader for the OTA) and is
          // now decoding energy again, it has flashed + rebooted into the new firmware -> the update is done.
          // Disarm so the GUI/MQTT stop showing "OTA in progress" and we stop advertising the update version.
          if (g_otaActive && g_otaPulled && !memcmp(r->handle, g_otaTarget, 3)) {
            Serial.printf("  [ota] %02X%02X%02X back in app after pull — update complete, disarming\n",
                          r->handle[0], r->handle[1], r->handle[2]);
            gw_ota_cancel();
          }
          // store telemetry for the dashboard / MQTT
          uint32_t nowMs = millis();
          uint8_t  nSoftver, nHardver, nFlags; uint16_t nBattery_mV; uint32_t nImport, nExport, nPower;
          if (legacy) { nSoftver = p[0]; nHardver = p[1]; nBattery_mV = 20 * p[2]; nFlags = p[3];
                        nImport = rd_be32(p + 4); nExport = rd_be32(p + 8); nPower = rd_be32(p + 12); }
          else        { nSoftver = p[2]; nHardver = p[3]; nBattery_mV = 20 * p[4]; nFlags = p[5];
                        nImport = rd_be32(p + 6); nExport = rd_be32(p + 10); nPower = rd_be32(p + 14); }
          // Power: instantaneous, not cumulative -- a wild reading (e.g. the DWSB20.2TH 24-bit sign bug)
          // gets clamped to n/a rather than gating the whole frame on it; negative is perfectly normal
          // (feed-in) and is NOT what this bound is about.
          int32_t nPowerS = (int32_t)nPower;
          bool powerSane = obi_na(nPower) ||
                           (nPowerS >= -(int32_t)OBI_MAX_PLAUSIBLE_W && nPowerS <= (int32_t)OBI_MAX_PLAUSIBLE_W);
          if (!powerSane) Serial.printf("  [energy] %02X%02X%02X: implausible power=%ld, showing n/a\n",
                                        r->handle[0], r->handle[1], r->handle[2], (long)nPowerS);
          // Import/export: cumulative counters, should only crawl. Reject a single wild jump outright (see
          // plausibleEnergyStep(), energy_filter.h) -- keeps showing the last known-good reading, not a spike.
          // Compare each counter that has a baseline. Import-only meters report export as n/a.
          // A lone 0 from a reader whose counters were already non-zero is no reading at all (issue
          // #99) and has to be caught before the step filter, because it holds however much time has
          // passed since the last frame -- and, unlike a wild jump, it must never become a new baseline.
          bool zeroDrop = r->haveData && (zeroedOutCounter(r->import_, nImport) ||
                                          zeroedOutCounter(r->export_, nExport));
          bool plausible = !zeroDrop;
          if (!zeroDrop && r->haveData && r->lastEnergyMs) {
            uint32_t dtMs = nowMs - r->lastEnergyMs;
            bool importOk = obi_na(r->import_) || obi_na(nImport) || plausibleEnergyStep(r->import_, nImport, dtMs);
            bool exportOk = obi_na(r->export_) || obi_na(nExport) || plausibleEnergyStep(r->export_, nExport, dtMs);
            plausible = importOk && exportOk;
          }
          if (zeroDrop)
            Serial.printf("  [energy] %02X%02X%02X: counter fell to zero -- imp %lu->%lu exp %lu->%lu -- rejecting, keeping last known values\n",
                          r->handle[0], r->handle[1], r->handle[2],
                          (unsigned long)r->import_, (unsigned long)nImport,
                          (unsigned long)r->export_, (unsigned long)nExport);
          // A single implausible jump is rejected above, but a reader moved to a different meter (or a
          // meter that got replaced) produces a LEGITIMATE, permanent jump -- distinguished from a one-off
          // corrupted/mis-keyed frame by seeing the SAME new value repeat CONFIRM_STREAK times in a row,
          // each one plausible relative to the PREVIOUS candidate (not the old, now-obsolete baseline).
          bool newBaseline = false;
          if (!plausible && !zeroDrop && (!obi_na(nImport) || !obi_na(nExport))) {
            static const uint8_t CONFIRM_STREAK = 3;
            uint32_t pendingDt = nowMs - r->pendingMs;
            bool matchesPending = r->havePendingJump &&
                obi_na(r->pendingImport) == obi_na(nImport) && obi_na(r->pendingExport) == obi_na(nExport) &&
                (obi_na(nImport) || plausibleEnergyStep(r->pendingImport, nImport, pendingDt)) &&
                (obi_na(nExport) || plausibleEnergyStep(r->pendingExport, nExport, pendingDt));
            r->pendingStreak = matchesPending ? r->pendingStreak + 1 : 1;
            r->havePendingJump = true;
            r->pendingImport = nImport; r->pendingExport = nExport; r->pendingMs = nowMs;
            if (r->pendingStreak >= CONFIRM_STREAK) {
              Serial.printf("  [energy] %02X%02X%02X: jump confirmed after %u matching readings -- adopting as new baseline (meter swap?)\n",
                            r->handle[0], r->handle[1], r->handle[2], r->pendingStreak);
              newBaseline = true;
              r->havePendingJump = false; r->pendingStreak = 0;
            } else {
              Serial.printf("  [energy] implausible jump from %02X%02X%02X -- imp %lu->%lu exp %lu->%lu (streak %u/%u) -- rejecting, keeping last known values\n",
                            r->handle[0], r->handle[1], r->handle[2],
                            (unsigned long)r->import_, (unsigned long)nImport,
                            (unsigned long)r->export_, (unsigned long)nExport, r->pendingStreak, CONFIRM_STREAK);
            }
          } else if (plausible) {
            r->havePendingJump = false; r->pendingStreak = 0;   // healthy reading -- drop any stale candidate
          }
          r->haveData = true; r->legacy = legacy; r->lastSeenMs = nowMs; r->lastRssi = rssi; r->lastSnr = snr;
          if (plausible || newBaseline) {
            r->lastEnergyMs = nowMs;
            r->softver = nSoftver; r->hardver = nHardver; r->battery_mV = nBattery_mV; r->flags = nFlags;
            r->import_ = nImport; r->export_ = nExport; r->power = powerSane ? nPower : 0x7FFFFFFF;
            // Tariff registers 1.8.1/1.8.2: the TARIFF_REGS reader build appends them at [22:26]/[26:30]
            // (big-endian Wh) after the CRC-covered block, turning the 24-byte payload into 32. Outside the
            // CRC, so they only count when they add up to this very frame's 1.8.0 (see energy_filter.h).
            if (!legacy && plen >= 30) {
              uint32_t t1 = rd_be32(p + 22), t2 = rd_be32(p + 26);
              bool sumOk = plausibleTariffRegs(t1, t2, nImport);
              bool upOk  = newBaseline || tariffRegsAdvance(r->importT1, r->importT2, t1, t2);
              if (sumOk && upOk) {
                bool first = obi_na(r->importT1);
                r->importT1 = t1; r->importT2 = t2;
                if (first) r->mqttDiscovered = false;   // announce the two tariff sensors to HA
              } else if (!(obi_na(t1) && obi_na(t2))) {
                Serial.printf("  [energy] %02X%02X%02X: tariff registers rejected -- 1.8.1=%lu 1.8.2=%lu 1.8.0=%lu%s\n",
                              r->handle[0], r->handle[1], r->handle[2], (unsigned long)t1, (unsigned long)t2,
                              (unsigned long)nImport, sumOk ? " (went backwards)" : " (sum mismatch)");
              }
            } else {
              // No extension in this frame (reader flashed back to a build without TARIFF_REGS): drop the
              // registers instead of freezing their last value in /api/readers and MQTT.
              r->importT1 = r->importT2 = 0x7FFFFFFF;
            }
            bthome_capture(*r);
            if (newBaseline) {   // don't let calcPower average across the jump -- restart its window here
              r->calcAnchorImport = nImport; r->calcAnchorExport = obi_na(nExport) ? 0 : nExport;
              r->calcAnchorMs = nowMs; r->haveCalcAnchor = true;
            }
          }
          // calculated power: average W from the Wh-counter deltas alone — stays correct even when the
          // meter's own power reading is garbage (e.g. the broken 24-bit sign extension on feed-in some
          // DWSB20-2TH units hit, see reader_firmware_mod/README.md). Same idea the history page's
          // client-side dashed "calculated" series already used; now also computed here so it can go out
          // over MQTT/HA on every publish, not just the history page.
          //
          // Averaged over a rolling >= CALC_POWER_WINDOW_MS window, not just frame-to-frame: the Wh
          // counters only tick in whole Wh, so at short report intervals a lone +/-1 Wh tick swings the
          // frame-to-frame result by hundreds of W (see Unbenannt.png). Anchoring the window to a sample
          // that's actually old enough shrinks that quantization error relative to the real delta while
          // still reporting a true average over real counter movement, not a lagging/blended estimate.
          //
          // A zero counter delta is NOT a real 0 W measurement: with coarse whole-Wh counters it only means
          // "the meter has not advanced yet". Do not emit 0 W and, crucially, do not move the anchor in that
          // case. The next real counter tick is then averaged over the full elapsed time instead of over the
          // short gap since a zero-delta sample, avoiding artificial multi-kW spikes in MQTT/Home Assistant.
          static const uint32_t CALC_POWER_WINDOW_MS = 60000UL;
          // A missing EXPORT counter must not block this. An import-only meter (e.g. the DZG WS7412, see
          // issue #34) never reports one, and some of those cannot report power either -- there the
          // calculated power is the only power value that exists at all, so requiring both counters left
          // MQTT/HA and the EcoTracker emulation with nothing (issue #130). Treated as 0 here, exactly as
          // the History page's own client-side calculation has always done. Only import has to be real.
          uint32_t expNow = obi_na(r->export_) ? 0 : r->export_;
          if (!r->haveCalcAnchor || obi_na(r->import_)) {
            if (!obi_na(r->import_)) {
              r->calcAnchorImport = r->import_; r->calcAnchorExport = expNow;
              r->calcAnchorMs = nowMs; r->haveCalcAnchor = true;
            }
            r->calcPower = 0x7FFFFFFF;
          } else {
            uint32_t dtMs = nowMs - r->calcAnchorMs;
            int64_t dImp = (int64_t)r->import_ - (int64_t)r->calcAnchorImport;
            int64_t dExp = (int64_t)expNow - (int64_t)r->calcAnchorExport;
            // counters only ever increase; a negative delta means a reset/rollover -> restart the window
            // here. also restart (rather than average over) absurd gaps -- reboot, long silence.
            if (dImp < 0 || dExp < 0 || dtMs >= 3600000UL) {
              r->calcAnchorImport = r->import_; r->calcAnchorExport = expNow;
              r->calcAnchorMs = nowMs;
              r->calcPower = 0x7FFFFFFF;
            } else if (dtMs >= CALC_POWER_WINDOW_MS && (dImp != 0 || dExp != 0)) {
              double w = (double)(dImp - dExp) * 3600000.0 / (double)dtMs;
              r->calcPower = (uint32_t)(int32_t)lround(w);
              r->calcAnchorImport = r->import_; r->calcAnchorExport = expNow;
              r->calcAnchorMs = nowMs;
            }
            // else: window not full yet OR counters unchanged -- keep the previous calcPower and anchor
          }
        } else {
          if (held)
            Serial.printf("  energy [%s] rejected: restored key unconfirmed (sv %u!=%u / hv %u!=%u)\n",
                          held, p[0], r->keySoftver, p[1], r->keyHardver);
          else { Serial.print("  energy undecoded. raw: "); hexdump(d + 4, plen); Serial.println(); }
          // a keyed reader whose frames stop decrypting was reset -> drop the stale key and re-pair
          if (r->haveKey && ++r->decFails >= 3) {
            r->haveKey = false; r->decoded = false; r->decFails = 0; r->keyRestored = false;
            eraseKey(r->handle);   // and the persisted copy, or the next boot would restore the stale key
            Serial.println("  (key stale — reader was reset; will re-pair on next announce)");
          }
        }
      }
      break;
    }
    case OBI_CMD_TIME_BEACON:
      Serial.println("  (another gateway's beacon — is the real Obi bridge still on?)");
      break;
    default:
      Serial.print("  payload(xor): "); hexdump(d + 4, len - 4); Serial.println();
      break;
  }
}

// ============ case button — factory reset (closed-case units) ============
// The original OBI gateway (OBI_BOARD_OBI_C3) is a sealed enclosure with a single button and a locked
// bootloader: once custom firmware is delivered over the cloud OTA path there is no UART/JTAG to fix a
// wrong WiFi/MQTT config. So the button is the escape hatch: hold it >= 5 s to wipe WiFi + MQTT + the
// stored reader UUIDs and reboot into the 'OpenOBI-<MAC>' captive portal. A short tap (<1 s) reopens
// the setup-AP window (OBI_SETUP_AP_MS) when the AP limit is on (see setup_ap.h).
// Compiled only when the selected board defines PIN_BUTTON (see board_config.h).
#ifdef PIN_BUTTON
#ifndef OBI_RESET_HOLD_MS
#define OBI_RESET_HOLD_MS 5000
#endif

volatile bool g_btnArming = false;   // true while the reset button is held past the "arming" point

static inline bool buttonPressed() {
#if defined(BUTTON_ACTIVE_LOW) && BUTTON_ACTIVE_LOW
  return digitalRead(PIN_BUTTON) == LOW;
#else
  return digitalRead(PIN_BUTTON) == HIGH;
#endif
}

static void doFactoryReset() {
  Serial.println("\n[btn] factory reset — wiping WiFi + MQTT + reader list + assignments + history");
  web_factory_reset();                             // WiFi + MQTT + login + reader UUIDs/bindings/intervals + history
  for (int i = 0; i < 20; i++) { led_write(i & 1); delay(100); }                // ~2 s blink = confirmed
  Serial.println("[btn] done — rebooting into setup portal");
  delay(200);
  ESP.restart();
}

static void buttonSetup() {
#if defined(BUTTON_ACTIVE_LOW) && BUTTON_ACTIVE_LOW
  pinMode(PIN_BUTTON, INPUT_PULLUP);
#else
  pinMode(PIN_BUTTON, INPUT_PULLDOWN);
#endif
  Serial.printf("button: GPIO%d (tap -> setup AP, hold %ds -> factory reset)\n", PIN_BUTTON, OBI_RESET_HOLD_MS / 1000);
}

static void buttonLoop() {
  static uint32_t pressStart = 0;
  static bool triggered = false;
  // A PIN_BUTTON that actually belongs to something else reads "pressed" forever, and the hold below then
  // wipes the configuration and reboots on a loop every few seconds -- silently, which is what made GitHub
  // issue #98 so hard to place (GPIO21 is the OLED reset on the Heltec WiFi LoRa 32 V3, not a button). So
  // require the pin to have been seen RELEASED at least once before a hold can arm anything, and say so on
  // the console. The documented gesture, holding ~5 s on a running gateway, is unaffected; only keeping the
  // button held from power-on no longer counts, which was never the way in.
  static bool everReleased = false;
  static bool warned = false;
  if (!everReleased) {
    if (!buttonPressed()) everReleased = true;
    else if (!warned && millis() > 10000) {
      warned = true;
      Serial.printf("button: GPIO%d has read pressed ever since boot -- ignoring it until it goes idle. "
                    "Wrong PIN_BUTTON for this board?\n", PIN_BUTTON);
    }
    return;
  }
  if (buttonPressed()) {
    uint32_t now = millis();
    if (!pressStart) { pressStart = now; triggered = false; }
    uint32_t held = now - pressStart;
    g_btnArming = held > 1000;                         // LED shows the "about to reset" fast blink
    if (!triggered && held >= OBI_RESET_HOLD_MS) { triggered = true; doFactoryReset(); }
  } else {
    uint32_t held = pressStart ? millis() - pressStart : 0;
    if (held >= 50 && held < 1000) web_open_setup_ap();   // short tap -> setup AP for OBI_SETUP_AP_MS
    pressStart = 0;
    g_btnArming = false;
  }
}
#endif // PIN_BUTTON

// Dedicated LoRa task: blocks on the DIO1 IRQ (via g_loraSem), so it wakes instantly to answer a reader
// and yields the core to web/MQTT when idle. High priority => on the single-core C3 it preempts the web
// task and hits the reader's tight OTA request→block window (fixes the slow reader OTA on the C3).
static void loraTask(void *) {
  static uint32_t lastBeacon = 0, lastScan = 0;
  for (;;) {
    xSemaphoreTake(g_loraSem, pdMS_TO_TICKS(20));   // wake on RX/TX IRQ, else tick every 20 ms for the beacon
    if (g_rx) { g_rx = false; handleRx(); }
    uint32_t now = millis();
    bool ota = gw_ota_active();
    if (now - lastBeacon >= 1000u) { lastBeacon = now; sendBeacon(); }   // keep 1 Hz beacon (readers pace to it)
    if (!ota && now - lastScan >= 3000) { lastScan = now; sendScan(); }
    if (!ota)                                         // re-pair safety net for assigned, not-yet-keyed readers
      for (auto &r : readers)
        if (r.used && r.assigned && !r.haveKey && now - r.lastBind >= 3000) sendPairAcks(&r, r.lastRssi);
    // OTA armed but the target hasn't started pulling yet: give its current app firmware OTA_SF9_GRACE_MS
    // to notice the mismatched-version ACK (over whatever SF it's currently running) and reset into its
    // bootloader on its own, THEN jump to SF7 -- the bootloader's only SF -- to actually catch that pull.
    // If the target was already sitting in its bootloader (SF7 already), this fires immediately (elapsed
    // time since arming is already past the grace window in that case... no -- see gw_ota_arm(): it simply
    // doesn't force SF7 anymore, so an already-in-bootloader target is instead caught by this same check
    // once the grace period elapses, same as a fresh reset).
    if (ota && !g_otaPulled && g_liveSF != 7 && (now - g_otaArmedMs >= OTA_SF9_GRACE_MS))
      applyLiveSF(7);
    // an OTA forced the radio to SF7 for the reader's bootloader -- once it's fully finished (not just
    // served -- g_otaSfHoldMs also covers a few seconds for a stray retry) and the desired steady-state SF
    // differs, switch back.
    if (!ota && g_liveSF != g_loraSF && (g_otaSfHoldMs == 0 || (int32_t)(now - g_otaSfHoldMs) >= 0))
      applyLiveSF(g_loraSF);
  }
}

// ---------------------------------------------------------------------------
void setup() {
  Serial.begin(115200);
  uint32_t t0 = millis();
  while (!Serial && millis() - t0 < 3000) {}
  delay(200);
  flash_dbg_force_dio();   // OBI board: switch esp_flash to DIO before anything reads flash/NVS/OTA
  led_setup(); led_set(LED_BOOT);   // status LED (boards with PIN_STATUS_LED, e.g. OBI gateway GPIO0)

  // LoRa spreading factor: NVS-persisted, default SF7 (stock). Read directly here (own short-lived
  // Preferences handle) rather than waiting for gateway_web's own -- this runs well before the web/WiFi
  // task starts, and radio.begin() right below is the only place this value gets applied.
  { Preferences p; p.begin("obigw", true); g_loraSF = p.getUChar("lora_sf", OBI_SF_DEFAULT); p.end(); }
  if (g_loraSF != 7 && g_loraSF != 9) g_loraSF = OBI_SF_DEFAULT;   // sanitize a corrupt/unexpected NVS value

  Serial.println("\n=== OBI LoRa mini-gateway ===");
  Serial.printf("gwid: %.6s   radio: %.1f MHz BW%.0f SF%d CR4/%d +%ddBm\n",
                (const char *)GWID, OBI_FREQ_MHZ, OBI_BW_KHZ, g_loraSF, OBI_CR, OBI_TXPWR_DBM);

  SPI.begin(PIN_LORA_SCK, PIN_LORA_MISO, PIN_LORA_MOSI, PIN_LORA_NSS);
  int st = radio.begin(OBI_FREQ_MHZ, OBI_BW_KHZ, g_loraSF, OBI_CR,
                       OBI_SYNCWORD, OBI_TXPWR_DBM, OBI_PREAMBLE, LORA_TCXO_V, false);
  if (st != RADIOLIB_ERR_NONE) { Serial.printf("radio.begin FAILED %d — halt\n", st); while (1) delay(1000); }
  g_liveSF = g_loraSF;   // matches what begin() just applied; see applyLiveSF()/gw_ota_arm() for later changes
#if LORA_DIO2_RFSW
  radio.setDio2AsRfSwitch(true);
#endif
  radio.setCRC(2);
  // --- max out the SX1262 PA to match the stock firmware's range -------------------------------------
  // OBI_TXPWR_DBM is already at the SX1262 ceiling (+22 dBm), but RadioLib's begin() clamps the PA
  // over-current protection (OCP) to 60 mA. The SX1262 draws ~118 mA at +22 dBm, so a 60 mA limit trips
  // the PA and the REAL output/range falls well short of +22 dBm — this is why range was worse than the
  // stock firmware, which leaves OCP at the SX1262 140 mA reset default. Raise it to the datasheet max so
  // the PA can actually reach full +22 dBm.
  radio.setCurrentLimit(140.0);
  // Range is bidirectional: also enable the SX126x RX boosted-gain LNA (~+2 dB sensitivity) so the gateway
  // HEARS distant readers better. The gateway is mains-powered, so the extra RX current costs nothing.
  radio.setRxBoostedGainMode(true);
  g_loraSem = xSemaphoreCreateBinary();
  radio.setDio1Action(onDio1);

  g_ecdhReady = obi_ecdh_generate(g_ourPub);
  Serial.printf("ECDH keypair: %s\n", g_ecdhReady ? "ready" : "FAILED");
  Serial.printf("bind crc16(gwid)=0x%04X\n", obi_crc16(GWID, 6));

  radio.startReceive();
  Serial.println("listening + beaconing...");

#ifdef PIN_BUTTON
  buttonSetup();   // case button: hold to factory-reset (closed-case OBI_BOARD_OBI_C3)
#endif
  flash_dbg_uart_begin();   // UART flash console, runs alongside the log (type 'help')
  // LoRa in its own task, priority ABOVE the TCP/IP stack (18) + web task (1) so on the single-core C3 the
  // WiFi/HTTP/MQTT work can't delay a reader's OTA block response past its short RX window (this is the
  // real reason the C3 was slow vs the dual-core S3). Below the WiFi driver (23) so WiFi stays healthy.
  xTaskCreatePinnedToCore(loraTask, "lora", 8192, nullptr, 20, nullptr, CONFIG_ARDUINO_RUNNING_CORE);
  web_setup();     // WiFi config portal + web dashboard + MQTT (non-fatal if WiFi is unavailable)
  // web_setup() is what reads the night-mode flag out of NVS, so this is the first moment we know: drop
  // the boot blink right here instead of letting it run on until loop()'s first LED tick.
  if (web_night_mode()) led_set(LED_OFF);
}

// loop() is now just the low-priority housekeeping — the radio/LoRa lives in loraTask (high priority),
// so nothing here can delay a reader's OTA response. Yields the core to web/MQTT + LoRa.
void loop() {
  uint32_t now = millis();

#ifdef PIN_BUTTON
  buttonLoop();   // case button: poll for a >=5 s hold -> factory reset
#endif
  flash_dbg_uart_poll();   // service the UART flash console (non-blocking)

  // status LED: pick the steady pattern (reset-arming > OTA > night mode > WiFi > setup-portal), then
  // service it.
  static uint32_t ledTick = 0;
  if (now - ledTick >= 100) {
    ledTick = now;
    bool arming = false;
#ifdef PIN_BUTTON
    arming = g_btnArming;
#endif
    // Night mode keeps the LED dark whether or not WiFi is up. It used to be consulted only in the
    // "connected" branch, so losing the connection fell through to the setup-AP pattern and blinked all
    // night -- exactly what happens when a router switches its WiFi off on an overnight schedule (reported
    // from the field). The two surviving indications are both ones a person is standing in front of: the
    // button held toward a factory reset, and a running OTA ("don't cut the power now"), which is over in
    // seconds. A gateway that was never configured still blinks for attention, since night mode is off by
    // default and a factory reset clears it along with the rest of the "obigw" settings.
    if      (arming)                led_set(LED_RESET_ARMED);
    else if (gw_ota_active())       led_set(LED_OTA);
    else if (web_night_mode())      led_set(LED_OFF);
    else if (web_wifi_connected())  led_set(LED_WIFI);
    else                            led_set(LED_PORTAL);
  }
  led_loop();

  // Prune stale phantom readers: an UNBOUND entry (never accepted onto this gateway) that hasn't been heard
  // from in READER_STALE_MS is dropped so the list/UI/MQTT don't fill with ghosts (bad-decode ids like
  // FFFFFD). A real, still-present reader simply reappears on its next transmission. Assigned readers are
  // kept regardless — a bound reader going quiet is a signal we want to keep showing, not hide.
  static uint32_t lastPrune = 0;
  if (now - lastPrune >= 10000) {
    lastPrune = now;
    for (auto &r : readers)
      if (r.used && !r.assigned && now - r.lastSeenMs >= READER_STALE_MS) {
        Serial.printf("[prune] drop stale unbound reader %02X%02X%02X (unseen %lus)\n",
                      r.handle[0], r.handle[1], r.handle[2], (unsigned long)((now - r.lastSeenMs) / 1000));
        r.haveKey = false; r.used = false;
      }
  }

  web_loop();     // service the web dashboard + MQTT (both non-blocking)
  delay(5);       // don't busy-spin — free the single core for the LoRa + web tasks
}
