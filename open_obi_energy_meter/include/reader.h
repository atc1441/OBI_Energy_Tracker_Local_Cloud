// reader.h — shared reader state (LoRa side fills it, web/MQTT side reads it)
#pragma once
#include <Arduino.h>
#include "energy_filter.h"   // obi_na() + the counter plausibility rules shared with the host tests
#include "tariff_window.h"   // minute-of-day tariff windows + their wire format, also host-tested
#include "reader_status.h"   // when a reader counts as broken -- one rule for web, API and MQTT

struct Reader {
  bool     used     = false;
  uint8_t  handle[3];            // 3-byte LoRa id (frame header)
  // pairing state
  bool     assigned = false;     // user accepted this reader onto THIS gateway (persisted); else it is only
                                 // shown greyed-out and NOT bound/keyed, so two gateways don't fight over it
  bool     haveKey  = false;
  bool     isOld    = false;
  bool     decoded  = false;
  uint8_t  decFails = 0;
  uint32_t lastBind = 0;
  float    lastRssi = -70;
  float    lastSnr  = 0;         // SX1262 packet SNR (dB) of the last frame from this reader
  uint8_t  key[16];
  // A key RESTORED from NVS (loadKey() in main.cpp) has not yet proven that it is still the key the reader
  // holds -- the reader may have been re-paired to another gateway or reset in the meantime, and nothing
  // says so until a frame decodes. For the 1.2.x layout the payload's own CRC16 settles that. The legacy
  // layout has no CRC (legacyValid() accepts ~11% of random plaintext, see energy_filter.h), so a restored
  // key must additionally reproduce the softver/hardver bytes stored next to it before it is trusted.
  bool     keyRestored = false;  // key came from NVS, no live ECDH behind it yet
  uint8_t  keySoftver  = 0;      // reader versions seen when this key was last persisted (0 = unknown)
  uint8_t  keyHardver  = 0;
  // identity (from the announce: cmd 17/35)
  bool     haveUuid = false;
  uint8_t  uuid[16];             // 16-byte device UUID
  uint8_t  devType  = 0x10;      // 0x10 meter, 0x11 outlet
  // latest telemetry (from the energy frame)
  bool     haveData = false;
  uint8_t  softver = 0, hardver = 0;
  uint16_t battery_mV = 0;
  uint8_t  flags = 0;            // b0 infrared, b1 lowpower, b2 timesync
  uint32_t import_ = 0, export_ = 0, power = 0;   // 0x7FFFFFFF = n/a
  // tariff registers 1.8.1 / 1.8.2 in Wh -- only from a reader running the TARIFF_REGS build
  // (reader_firmware_mod), which appends them after the CRC-covered [0:22] payload; 0x7FFFFFFF = n/a
  uint32_t importT1 = 0x7FFFFFFF, importT2 = 0x7FFFFFFF;
  uint32_t calcPower = 0x7FFFFFFF;   // avg W from the Wh-counter deltas alone (signed, like `power`),
                                      // over a rolling window (see calcAnchor* below); 0x7FFFFFFF = n/a
  bool     haveCalcAnchor = false;   // calcAnchor* below holds a valid window start
  uint32_t calcAnchorImport = 0, calcAnchorExport = 0;  // import_/export_ at the window start
  uint32_t calcAnchorMs = 0;         // millis() at the window start
  bool     legacy  = false;      // legacy (3x.x) layout
  bool     inBootloader = false;  // reader reset into its OTA bootloader (sends cmd 20/21/33, no energy)
  uint32_t lastSeenMs = 0;       // last ANY frame (announce/bootloader/energy/...) — used for "age"/staleness
  uint32_t lastEnergyMs = 0;     // last successfully decoded ENERGY frame specifically — calcPower's dt base;
                                  // must NOT reuse lastSeenMs, which other frame types also bump and would
                                  // otherwise make the delta window collapse to a few ms, not the real report interval
  // "new baseline" confirmation for the energy plausibility filter (see plausibleEnergyStep() in main.cpp):
  // a single implausible jump is rejected outright, but a reader physically moved to a different meter (or
  // a meter that got replaced) produces a LEGITIMATE large, permanent jump -- distinguished from a one-off
  // glitch by seeing the SAME new value repeat a few times in a row instead of just once.
  bool     havePendingJump = false;
  uint32_t pendingImport = 0, pendingExport = 0;   // most recent implausible (vs. import_/export_) candidate
  uint32_t pendingMs = 0;        // millis() the candidate above was seen
  uint8_t  pendingStreak = 0;    // consecutive readings landing close to the candidate above
  // config
  uint16_t setInterval = 0;      // last upload-interval requested (shown in UI)
  uint8_t  intervalTx  = 0;      // remaining cmd-14 retransmits to send
  char     name[25] = {0};       // user-set friendly name ("" = unset); persisted in NVS ns "obiname"
  // Free-text note, e.g. the meter's serial or the supplier's contract number (issue #127): the display
  // name above is usually spent on the location and only holds 24 characters. Persisted in NVS ns
  // "obinote"; shown on the card, in /api/readers and over MQTT, and never interpreted by the firmware.
  char     note[49] = {0};
  char     boxcfg[48] = {0};     // dashboard box order/visibility ("" = default); persisted in NVS ns "obibox".
                                 // Format: comma-list of the 6 box keys in display order, hidden ones "-"-prefixed,
                                 // e.g. "imp,-exp,pow,batt,opt,seen". Purely a web-UI cosmetic; never touches MQTT.
  bool     mqttDiscovered = false;  // HA discovery config already published (reset on each MQTT connect)
  uint32_t mqttPubEnergyMs = 0;     // lastEnergyMs value at the last MQTT publish — drives event-driven publishing
                                    // (publish the moment a fresh energy frame differs from this). Owned by the
                                    // web/MQTT task only; lastEnergyMs is written by the LoRa task (atomic uint32).
  uint8_t  mqttHealth = 0xFF;       // problem mask last published on <base>/<id>/health (0xFF = nothing
                                    // published yet, also reset on each MQTT connect). Publishes only on a
                                    // change, so a healthy reader costs one message, not one per pass.
  int8_t   mqttAvail = -1;          // last per-reader availability published on <base>/<id>/status:
                                    // 1 = online, 0 = offline, -1 = nothing published yet (also reset on each
                                    // MQTT connect so the retained state is re-asserted). Only publishes on a
                                    // change, so a quiet reader costs one message, not one per service pass.
  // Per-reader price override + optional day/night tariff (persisted in NVS ns "obiprice", see main.cpp).
  // -1 on either price field means "not set, use the global g_priceCent/g_exportCent" (gateway_web.cpp).
  // When nightTariffOn, energy is bucketed live into day/night sub-totals the moment it's recorded (see
  // historyService() in gateway_web.cpp) rather than derived after the fact -- the raw sample log this could
  // otherwise be reconstructed from is short-retention, but the daily rollup (where day_wh/night_wh live) is
  // permanent, so this is the only way to get an exact split that lasts as long as the rest of the history.
  float    priceCentOverride  = -1;
  float    exportCentOverride = -1;
  bool     nightTariffOn   = false;
  uint8_t  nightStartHour  = 22, nightEndHour = 6;   // hour-of-day [start,end); wraps past midnight if start>=end
  float    nightPriceCent  = -1;    // -1 = not set (falls back to the day rate if nightTariffOn is somehow on anyway)

  // §14a EnWG Modul 3 "HT/ST/NT" 3-zone tariff -- an opt-in ALTERNATIVE to the day/night 2-zone tariff
  // above, never both at once (see tariffMode). ST (Standardtarif) has no window of its own: like the day
  // rate above, it's simply "whatever isn't inside an HT or NT window". HT and NT each get up to 2
  // independent [start,end) windows (a slot with start==end is unused, same convention as
  // nightStartHour==nightEndHour above) -- covers the common real-world shape of a split HT window (morning
  // + evening peak) without needing dynamic storage. Bucketed live exactly like dayWh/nightWh -- see
  // htWh/stWh/ntWh in gateway_web.cpp's DailyState.
  uint8_t  tariffMode = 0;          // 0 = flat/off, 1 = day/night 2-zone (nightTariffOn fields above),
                                     // 2 = HT/ST/NT 3-zone (fields below). Kept as its own field rather than
                                     // folded into nightTariffOn so a firmware rollback still finds a sane
                                     // 2-zone-or-off config either way -- see savePriceCfg()/loadPriceCfg().
  float    htPriceCent = -1;        // Hochlast price ct/kWh; -1 = not set (falls back to priceCentOverride)
  float    ntPriceCent = -1;        // Niedriglast price ct/kWh; -1 = falls back to priceCentOverride
  // Window edges are MINUTES SINCE LOCAL MIDNIGHT (0..1439), not whole hours: grid operators define §14a
  // windows on quarter hours since metering moved to 15-minute intervals (e.g. HT 10:45-12:30). The two
  // conventions are unchanged -- start == end means the slot is unused, start > end wraps past midnight.
  // See tariff_window.h for the window/zone rules and obi_parse_minute() for the accepted spellings; a
  // config stored by a firmware that only knew hours loads as hour*60 (loadPriceCfg() in main.cpp).
  uint16_t htStart[2] = {0, 0}, htEnd[2] = {0, 0};   // up to 2 HT windows
  uint16_t ntStart[2] = {0, 0}, ntEnd[2] = {0, 0};   // up to 2 NT windows
  // Which weekdays each window applies on (bit 0 = Monday ... bit 6 = Sunday, see OBI_DAYS_ALL). Some grid
  // operators price Saturday afternoon and all of Sunday as NT (issue #132), which no all-week window can
  // express. Defaults to every day, so an existing configuration behaves exactly as before.
  uint8_t  htDays[2] = {OBI_DAYS_ALL, OBI_DAYS_ALL};
  uint8_t  ntDays[2] = {OBI_DAYS_ALL, OBI_DAYS_ALL};
};

// defined in main.cpp
extern Reader readers[];
extern const int MAX_READERS;
extern const uint8_t GWID[6];
// LoRa spreading factor actually applied at the last boot (7 or 9) -- loaded from NVS ("obigw"/"lora_sf")
// before radio.begin(), default 7. Read-only from gateway_web.cpp's perspective; changing it is a
// save-to-NVS-then-reboot operation (see /api/lora/sf in gateway_web.cpp) since the reader has to be
// re-flashed to match FIRST and both sides must never disagree in the meantime -- not something to hot-swap
// on a running radio. Both gateway and every affected reader must use the SAME SF or the link goes deaf.
extern uint8_t g_loraSF;
// What the radio is ACTUALLY configured to right now -- normally equal to g_loraSF, but can briefly differ
// during a reader-OTA (forced to SF7 for the bootloader, see gw_ota_arm() in main.cpp). This is the one to
// show on the dashboard/overview as "currently active SF" -- g_loraSF only reflects what boots next.
extern uint8_t g_liveSF;

// LoRa-side actions the web UI triggers (defined in main.cpp)
void gw_request_interval(const uint8_t handle[3], uint16_t seconds);  // set the reader's upload interval
bool gw_delete_reader(const uint8_t handle[3]);                       // drop a (phantom) reader; reappears on next RX
uint32_t gw_uptime_s();
// reader pairing gating (opt-in): a reader is only bound/keyed once assigned to this gateway
bool gw_assign_reader(const uint8_t handle[3], bool on);              // accept (or drop) a reader onto this gateway
bool gw_set_reader_name(const uint8_t handle[3], const char *name);   // set ("" clears) the friendly name; false = unknown reader
bool gw_set_reader_note(const uint8_t handle[3], const char *note);   // set ("" clears) the free-text note; false = unknown reader
bool gw_set_reader_boxcfg(const uint8_t handle[3], const char *cfg);  // set ("" clears) the dashboard box layout; false = unknown reader
// set (or clear, with a negative price) a reader's price override / day-night tariff / §14a HT-ST-NT tariff;
// false = unknown reader. nightStart/nightEnd are hours 0-23; every htXs/htXe/ntXs/ntXe is a MINUTE OF DAY
// 0-1439 (a pair with start==end means "unused", start>end wraps past midnight -- see tariff_window.h).
// The caller always sends the full set together (see /api/reader/price).
bool gw_set_reader_price(const uint8_t handle[3], float priceCent, float exportCent,
                          bool nightOn, uint8_t nightStart, uint8_t nightEnd, float nightPriceCent,
                          uint8_t tariffMode, float htPriceCent, float ntPriceCent,
                          uint16_t ht0s, uint16_t ht0e, uint16_t ht1s, uint16_t ht1e,
                          uint16_t nt0s, uint16_t nt0e, uint16_t nt1s, uint16_t nt1e,
                          uint8_t ht0d, uint8_t ht1d, uint8_t nt0d, uint8_t nt1d);
void gw_pair_all(uint16_t seconds);                                   // open a window that auto-assigns every reader
// A reader this gateway is BOUND to, as persisted in NVS -- including one that has not been heard from
// since boot and therefore has no live slot in readers[] at all. Needed to tell "this reader is silent"
// apart from "this reader was never here", which is what the dashboard's alert banner reports.
struct GwKnownReader {
  uint8_t  handle[3];
  char     name[25];    // the stored friendly name, "" if none was set (same bound as gw_set_reader_name)
  uint16_t interval;    // its effective upload interval in seconds (the stored one, or the default when
                        // none was ever configured) -- the dashboard needs it to know when a report from a
                        // missing reader is actually overdue
};
int gw_known_readers(GwKnownReader *out, int max);                    // count written; <= max
uint32_t gw_pair_remaining_s();                                       // seconds left in the auto-pair window (0 = off)

// live radio log (ring buffer) for the /radio web page
int    gw_radio_log(char dir, const uint8_t h[3], int cmd, int len, int rssi, int snr, const char *note,
                    const uint8_t *raw, int rawLen);                  // dir 'R'/'T'; raw = full packet bytes; returns log index
void   gw_radio_log_dec(int idx, const uint8_t *dec, int len, const String &info);  // attach a decrypted energy payload + field breakdown to a logged RX entry
// Streams {seq, e:[...]} (entries newer than `since`) in bounded-size chunks via sink(), rather than
// building the whole response as one String -- a since=0 request against a full 96-entry ring buffer (with
// the raw/decrypted/decoded-fields bytes each entry can carry) got large enough to exhaust/fragment heap
// and silently return an empty body when this built one giant String instead.
void   gw_radio_json(uint32_t since, void (*sink)(const String &chunk));

// ---- reader firmware OTA over LoRa (serve to the reader's bootloader) --------
bool     gw_ota_begin(const uint8_t handle[3], uint32_t total, uint8_t version);  // alloc + target a reader
void     gw_ota_write(const uint8_t *data, uint32_t len);                          // append an upload chunk
bool     gw_ota_arm();                                                             // finished upload -> start advertising
void     gw_ota_cancel();
// status for the dashboard
bool     gw_ota_active();
uint32_t gw_ota_size();
uint32_t gw_ota_progress();   // bytes served so far
uint32_t gw_ota_pos();        // end of last block, current pass
uint8_t  gw_ota_pass();       // pull passes so far (>1: reader restarted)
void     gw_ota_target(uint8_t out[3]);

// obi_na() -- "is this energy field a no-reading sentinel?" -- and the counter plausibility rules are in
// include/energy_filter.h, included above, so the host tests can exercise them without Arduino.
