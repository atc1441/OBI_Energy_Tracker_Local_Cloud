<a id="english"></a>
# Open OBI Energy Meter — ESP32 + SX1262 LoRa gateway

Optional encrypted BLE power output in normal gateway builds (disabled by default):
[BTHome build, configuration and validation](BTHOME.md).
Experimental; physical OBI hardware validation is pending.

A **standalone firmware** for any ESP32 + Semtech SX1262 that fully **replaces the OBI/heyOBI bridge**.
It speaks the reader's proprietary LoRa protocol directly (pairing, ECDH, TEA decryption, energy decode),
serves a **web dashboard + MQTT**, lets you **set each reader's upload interval**, and can **flash reader
firmware over the air** — including rescuing a reader that is stuck in its bootloader. No vendor bridge, no
vendor cloud.

> ✅ **You don't need any new hardware — it also runs on the *original* OBI/heyOBI ESP32-C3 gateway.**
> Flash the stock unit you already own (env `obi_gateway_c3`) and your **entire** setup — readers, gateway
> and Home Assistant — becomes **100 % local, with no cloud ever again.** See
> [**Run it on the original OBI gateway**](#stock-c3) below.

**🌐 Language:** **English** (below) · **[Deutsch ↓](#deutsch)**

> ⚠️ **Use on your own devices only.** Region-regulated RF — operate within your local 868 MHz ISM rules
> (duty cycle etc.). No vendor firmware binaries are shipped here; reader images you flash must come from a
> device you own (see [`../firmware/`](../firmware/)).

---

## Screenshots — the Custom firmware running on a stock OBI Gateway

Everything below is served straight from the ESP32 — no app, no cloud. Open `http://<gateway-ip>/` in any
browser (phone or desktop), pick DE/EN with the toggle top-right.

### Dashboard — live readers
![Dashboard with live reader cards](images/Overview_main.png)

The home page. A status strip up top shows **WiFi**, **MQTT** (broker + message count + last publish),
**Radio** (869.5 MHz · SF7 · BW500), reader count and the C3's die temperature. Each meter reader gets a
card with its **import / export / power**, **battery** (with a charge bar), **optical-sensor** state and
**last-seen** age. New readers show up greyed-out until you press **Bind** (or *Bind all for 3 min*); a
bound reader also exposes a **Set interval** field and a **Flash firmware** picker right on its card.
Behind the pencil, next to the display name, sits a free-text **note** (up to 48 characters) for whatever
the name has no room for — a meter serial or the supplier's contract number. It shows up on the card, in
`/api/readers`, in the reader's MQTT payload and as a diagnostic *Note* sensor in Home Assistant.

**Alerts.** A bound reader that stops reporting is called out in a red banner above the cards, naming the
reader and what is wrong: *no signal* (after 15 minutes, or five missed reports for a longer interval),
*battery low* (the reader's own low-power flag, or below 2.6 V), *stuck in bootloader mode*, and *not seen
since the gateway started* — that last one matters because a reader whose battery died while the gateway
was restarting has no live slot at all and would otherwise just be missing from the list without a word
(the bound set comes straight out of NVS for exactly this, and the warning waits until a report from that
reader is genuinely overdue, so a restart alone never raises it). Each message can be dismissed with ✕ when the
outage is intentional; the dismissal covers that one episode, so the warning returns if the reader recovers
and then fails again.

### History — daily kWh & cost
![Per-reader energy history](images/Overview_history.png)

Per-reader history built on-device from the meter counters. Stat tiles for **consumed total**, **fed-in
total**, **today's consumption**, **today's cost** (at a ct/kWh price you set), and today's feed-in.
Below: **consumption per day** and **feed-in per day** bar charts, plus the raw **cumulative import** and
**export** meter-reading curves. All computed from the counter deltas, so it's independent of the
instantaneous Watt value.

### Radio live — raw LoRa traffic
![Live LoRa frame monitor](images/Overview_radio.png)

A live monitor of every LoRa frame the gateway sends and receives — the master's 1 Hz **beacon** and
**scan**, and the readers' **reconnect / energy / ack** frames — with direction, reader id, command
name+number, length, **RSSI/SNR** and the raw bytes. Invaluable for watching a reader pair or debugging
range. Filter by id/cmd, pause, or clear.

### Settings — WiFi, MQTT(S), login, time, firmware
![Settings page](images/Overview_settings.png)

One page for everything: **WiFi** (scan/join or captive AP, plus an optional **password for the setup
hotspot** itself — blank/open by default), **MQTT** with optional **MQTTS/TLS**, a CA field and *Send
discovery*, a **web-access login** to lock the dashboard, **timezone**, and the **Firmware** block — *check
for updates* / pull a GitHub release / manually flash a `.bin` / an **automatic update schedule** (off by
default — hours or days, pulls from this repo or your own fork), plus a **factory reset**.

### Debug — raw flash tool, flash map & full backup
![Flash debug hex tool](images/Overview_debug.png)

A power-user flash inspector: browse raw flash as hex, read **eFuses**, and — most importantly — **Dump
full flash** to pull a complete backup of the device (bootloader + partition table + both OTA app slots +
NVS). Because the partition table is dual-OTA, your **original stock firmware is still intact in the other
slot** after conversion, so this is how you grab a full stock backup straight from the device — the history
store recognizes that image and leaves the slot alone until you say otherwise, so the page also carries the
**Release the slot for history** button that trades it for the full raw-sample capacity ([#100](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/100)). Below
the hex editor, a **flash map** section renders the whole chip as a defrag-style grid — which OTA bank is
active, how much of it is firmware vs. history data, and how full each history region is (see
[Energy history & storage](#energy-history--storage) below).

---

## What it does

The OBI system is a star network: a mains-powered **bridge** is the master, and battery **readers**
(BAT32G135, sitting on your electricity meter's optical port) are clients that wake up on a beacon-synced
schedule and report energy. This firmware **is that master.** It is not LoRaWAN — the modules are LoRa PHY
only, the protocol on top is a proprietary OBI protocol (own framing, command dispatch, XOR + TEA crypto,
bind + ECDH). Everything was reverse-engineered from firmware `1.2.1`; details in
[`../03-reverse-engineering/lora-protocol.md`](../03-reverse-engineering/lora-protocol.md).

## Features

| # | Feature | Notes |
|---|---|---|
| 1 | **Full bridge replacement** | 1 Hz time beacon, scan, announce/reconnect, bind, mutual **ECDH (P-256)** key exchange |
| 2 | **Both reader generations** | `1.2.x` and the legacy v32 reader (cloud "1.0.1"/softver `32`) — **both TEA-ECB with a per-device ECDH key**, only the frame layout differs; auto-detected |
| 3 | **Energy decode** | import / export / power, battery, firmware/hardware version, infrared & low-power flags |
| 4 | **Set upload interval** | per reader, from the web UI **or** MQTT — rides the encrypted energy-ACK the reader already waits for |
| 5 | **Reader firmware OTA over LoRa** | flash your own reader image; all three pull protocols served; can **un-brick** a reader stuck in its bootloader |
| 6 | **Web dashboard** | WiFi captive-portal setup, live reader cards, interval + firmware controls, DE/EN toggle |
| 7 | **MQTT + Home Assistant** | publishes each reader as JSON; **HA auto-discovery** (sensors, binary sensors, availability + a settable interval `number`) so devices appear automatically; **command topic** to set the interval remotely |
| 8 | **Persistence** | reader UUIDs + MQTT settings saved in NVS, survive reboots |
| 9 | **Board-generic** | any ESP32 / ESP32-S3 + SX1262 via `board_config.h`; not tied to one vendor board |
| 10 | **On-board e-paper** | Heltec Vision Master E290 2.9″ display shows live gateway + reader status (auto-detected via the board flag; other boards unaffected) |
| 11 | **Auto-update from GitHub** | pulls the newest release on a schedule (hours or days) — **off by default**, points at this repo or your own fork |
| 12 | **Large on-device history** | daily summaries always in the small 128 KB partition; on the stock C3 gateway, raw samples use up to **~1.6 MB** of otherwise-unused OTA-partition space, and still survive a firmware update via a small guaranteed reserve |
| 13 | **EcoFlow STREAM grid meter** | emulates an **everHome EcoTracker IR** (mDNS `_everhome._tcp` + `GET /v1/json`), so an EcoFlow STREAM Ultra / Ultra X / AC Pro adopts a reader **directly and fully locally** as its grid meter — no cloud, no extra device; off by default ([details](#ecoflow-stream)) |

## Hardware & wiring

Any ESP32 (classic or S3) plus a **Semtech SX1262** module. You need seven GPIOs plus the TCXO voltage.
Presets live in [`include/board_config.h`](include/board_config.h); pick one with a build flag.

| Signal | Heltec Vision Master E290 / T190 (`OBI_BOARD_HELTEC_S3`)<br>Heltec WiFi LoRa 32 V3 / Wireless Stick V3 (`OBI_BOARD_HELTEC_LORA32_V3`) | LILYGO T-Beam / T3 (`OBI_BOARD_TTGO_TBEAM_SX1262`) |
|---|---|---|
| NSS  | 8  | 18 |
| SCK  | 9  | 5  |
| MOSI | 10 | 27 |
| MISO | 11 | 19 |
| RST  | 12 | 23 |
| BUSY | 13 | 32 |
| DIO1 | 14 | 33 |
| TCXO | DIO3 @ 1.8 V | DIO3 @ 1.8 V |
| RF switch | DIO2 | DIO2 |

The two Heltec presets share the radio pins above and differ only around them: the Vision Master drives the
2.9″ e-paper and has its factory-reset button on GPIO21, while on the WiFi LoRa 32 V3 that GPIO is the OLED's
reset line and the button is PRG on GPIO0. Building the V3 with the Vision Master preset made it wipe its
settings and reboot every ~11 s ([#98](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/98)).

For any other wiring, edit the `OBI_BOARD_CUSTOM` block (set `LORA_TCXO_V 0.0f` if your module has a plain
crystal, not a TCXO).

### Radio parameters (reversed from `reader_v1.2.1`, exact)

| Frequency | Modem | BW | SF | CR | Preamble | Header | CRC | IQ | Sync word | TX power |
|---|---|---|---|---|---|---|---|---|---|---|
| **869.500 MHz** | LoRa | **500 kHz** | **7** | **4/5** | **12** | explicit | on | normal | **0x1424** (private / `0x12`) | +22 dBm |

## Quick start

```bash
# 1. Install PlatformIO (once)
pip install platformio

# 2. Build + flash for your board (from this folder)
pio run -e vision_master_e290 -t upload      # Heltec Vision Master E290 / T190 (ESP32-S3 + SX1262)
pio run -e heltec_wifi_lora32_v3 -t upload   # Heltec WiFi LoRa 32 V3 / Wireless Stick V3
pio run -e ttgo_tbeam_sx1262  -t upload      # LILYGO T-Beam / T3
pio run -e generic_esp32s3    -t upload      # your own wiring (edit board_config.h → OBI_BOARD_CUSTOM)
pio run -e generic_esp32      -t upload      # classic ESP32 + your own wiring
pio run -e obi_gateway_c3                    # ★ the ORIGINAL OBI/heyOBI C3 gateway — flashed differently, see below

# 3. Watch the serial log
pio device monitor -b 115200
```

> ★ The stock `obi_gateway_c3` build has **no `-t upload`** — the original gateway's bootloader is locked,
> so it's flashed over the network instead. See [**Run it on the original OBI gateway**](#stock-c3).

**First boot:** the device opens a WiFi setup portal named **`OpenOBI-<MAC>`** (e.g. `OpenOBI-3AF4C2`, the
last 3 bytes of the device MAC so two gateways never clash) at `192.168.4.1`. Join it,
enter your WiFi (and optionally MQTT), save. The dashboard is then at the IP printed on the serial log
(`http://<device-ip>/`). LoRa runs immediately — turn the vendor bridge **off** and the readers will
re-pair to this gateway on their own within a minute.

## Run it on the *original* OBI gateway (locked C3) → fully local <a id="stock-c3"></a>

**No extra hardware needed:** this firmware also runs on the **stock OBI/heyOBI ESP32-C3 gateway** you
already bought. Convert it once and the whole chain — readers → gateway → Home Assistant — is **100 %
local, no cloud, ever.**

The stock C3 has a **locked bootloader** (ROM download mode fused off → **no UART/JTAG flashing**), so the
open image is delivered **one time** over the device's **own cloud-OTA path — pointed at *your* server, not
the vendor's.** OTA on the stock firmware is unsigned (integrity CRC only), which is exactly what makes this
self-update possible. The full step-by-step (bring the device onto your own cloud → get the `.bin` → push it →
optionally back up the stock image afterward from the device's Debug page) is in the top-level README:

- 🇬🇧 / 🇩🇪 **[Stock gateway → custom firmware, step by step](../README.md#stock-to-custom)**

You don't even need the toolchain — **download the prebuilt C3 image from the
[Releases page](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/releases)**, or build it yourself:

```bash
pio run -e obi_gateway_c3     # -> .pio/build/obi_gateway_c3/firmware.bin  (no -t upload: the C3 can't take UART)
```

**After that first cloud-OTA it is 100 % local — it never needs a cloud again.** The firmware carries its
own web updater, so every later update just goes through **Settings → Firmware** (upload a `.bin` or pull a
GitHub release), or a `POST /api/selfupdate` with the new `firmware.bin`. A wrong image is rejected and the
running firmware kept (brick-safe dual-OTA). The build → flash → verify loop and endpoint details live in
[`PROJECT_NOTES.md`](PROJECT_NOTES.md).

## Web dashboard

- **WiFi captive portal** (WiFiManager) — no hard-coded credentials; reconfigurable any time. If the
  connection drops, the gateway retries the saved network every 30 s in the background, so it recovers on
  its own instead of needing a manual reboot. While WiFi is down the setup hotspot (`OpenOBI-<MAC>`) comes up.
  Opt-in **Settings → Hotspot only 10 min after boot or button tap** limits it to 10 min after boot or a
  short case-button tap (`OBI_SETUP_AP_MS`); a later WiFi drop then never reopens it. It still stays up
  while a client is connected or no WiFi is saved yet. It can optionally
  be given a password in Settings — blank/open by default.
- **Live reader cards**: 3-byte id, 16-byte **UUID**, device type, firmware/hardware version, RSSI,
  battery, infrared (meter-reading) status, and import / export / power.
- **Per reader**: set the **upload interval**, **flash firmware** (`.bin` picker → over-the-air update), and
  **delete** the reader (✕) — handy for a phantom created by a bad RX. Delete only frees the slot (and clears
  its Home Assistant entities); it is **not** a permanent block, so a real reader reappears on its next frame.
- **Bootloader badge**: a reader that reset into its OTA bootloader is shown with a ⚙ *"Bootloader mode —
  ready to flash"* badge so you can (re)arm firmware for it even though it isn't sending energy.
- **MQTT panel** (⚙): configure host/port/user/pass/base-topic and see live status (connected, last
  publish, message count); a **Send discovery** button re-publishes all Home Assistant discovery configs.
- **DE/EN toggle**, remembered in the browser.
- **Night mode** in Settings keeps the status LED dark in normal operation: the WiFi heartbeat, the LoRa receive flashes *and* the no-WiFi / setup-AP pattern are all muted, so a router that switches its WiFi off overnight no longer leaves the LED blinking until morning. Two indications stay, both for someone standing at the device: a running OTA (over in seconds, and it means "don't cut the power") and the fast blink while the case button is held toward a factory reset. A gateway with no WiFi configured yet always blinks for attention — night mode is off by default and a factory reset clears it.
- The web/MQTT stack runs on **core 0** while LoRa runs on **core 1**, so HTTP traffic never stutters the
  radio timing.

### On-board e-paper display (Heltec Vision Master E290)

If you build the `vision_master_e290` env, the 2.9″ e-paper (DEPG0290BNS800 / SSD1680, 296×128) shows a live
status page: **WiFi IP** (or the setup-AP hint), **MQTT** state, reader count, and a line per reader with its
id, import/export (kWh), infrared status, RSSI and battery. It runs on **core 0** on its **own SPI bus**
(pins in [`include/board_config.h`](include/board_config.h)), so it never touches the LoRa timing. To spare the
slow, wear-prone panel it only redraws when the shown values change (flicker-free partial refresh, with an
occasional full refresh to clear ghosting). Other boards are unaffected — the display code is gated behind the
`OBI_HAS_EPD` board flag and the GxEPD2 library is only pulled for the Heltec env.

## Energy history & storage <a id="energy-history--storage"></a>

Every reader's energy counters are logged **on-device** — no cloud, no SD card. The `/history` page shows
cumulative import/export, daily consumption/feed-in bar charts (with cost, at a settable ct/kWh price you
set once for all readers), and a raw Watt table with both the meter's own power reading and one calculated
purely from the import/export counter deltas — useful when a meter's own Watt value is missing or wrong
(e.g. a broken 24-bit sign extension on negative power some DWSB20-2TH units hit).

- **How much is written is a setting.** *Settings → Misc → History storage* has three levels, for setups
  that already archive every reading elsewhere (MQTT → InfluxDB, Home Assistant long-term statistics) and
  would rather not have the gateway write a second copy:
  **Full** (the default) keeps both logs as described below. **Daily rows only** drops the raw-sample log —
  that is the only frequent writer, at most one sample per reader per 30 s, while a daily row is *one*
  write per reader per day — and still keeps the daily bar charts plus the start-of-day baseline the MQTT
  `today_*` fields recover from after a restart. **Off** writes nothing at all; be aware that without that
  durable baseline the `today_*` fields stay `null` after a restart until the next midnight
  ([#108](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/108)), which is harmless when
  the real archive lives elsewhere. In both reduced levels the `/history` page keeps working from an
  in-RAM ring of the most recent ~512 samples (about 4 h for a single reader; ~10 KB of heap, allocated
  only while the level is not *Full*), and the page's storage line says so instead of showing flash
  figures that no longer move. Nothing already stored is ever deleted — switching only stops and resumes
  the writes. `POST /api/histmode` with `mode=0|1|2` does the same from a script; `/api/status` reports it
  as `hist_fs.mode` along with `hist_fs.ram`/`ram_cap`.
- **Daily summaries** (one row per calendar day) always live in the small 128 KB "userdata" data partition
  every board ships — the one storage location that's never resized or reformatted, so long-term totals
  are never at risk. Retention isn't a fixed day count: the partition's capacity is split fairly across
  however many readers currently have daily history, recalculated on every write. A single reader gets
  almost the whole 128 KB to itself (rows are ~30 bytes, so that's thousands of days); adding another
  reader automatically shrinks both readers' shares going forward, with no separate rebalance step needed.
- **Raw samples** (every logged reading) use that same 128 KB partition on most boards, but on the
  **stock OBI C3 gateway** (env `obi_gateway_c3`) they instead use the free space of whichever OTA app
  partition isn't currently booted — up to **~1.6 MB**, many times the old capacity, at no extra hardware
  cost. See [`PROJECT_NOTES.md`](PROJECT_NOTES.md) for the exact partition layout and byte offsets.
  That space is **shared between the readers**, the same way the daily summaries share their partition: each
  reader's log may grow to the store's capacity divided by however many readers have history, capped at
  **256 KB** — about three weeks for one reader reporting every five minutes, and the point at which
  `/api/history` can still stream the whole thing to a browser in reasonable time. Nothing on this path
  ever holds a whole file in RAM: reading, exporting and compacting all work line by line, so the limit is
  the store, not the gateway's largest free heap block
  ([#131](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/131)).
  Right after a conversion that slot still holds the stock image the cloud OTA replaced, and formatting a
  store over it would destroy the only copy of it on a device whose bootloader is fused shut — so the
  firmware checks what is physically in the slot, leaves a firmware image it never wrote there alone, and
  stays on the 128 KB partition until either `/debug` → **Release the slot for history** or the first
  self-update overwrites that image anyway ([#100](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/100)). Whatever was already logged moves across at the
  switch.
- **A day that went backwards repairs itself.** The daily rollup is read everywhere as a chronological
  list — each day's energy is the difference to the row before it — so a single row dated earlier than
  its predecessor shows up as an empty day *and* dumps the whole gap into the day after it
  ([#149](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/149)). A gateway whose raw sample log had stopped
  growing (history storage on *daily rows only*, or a store that came back empty after a firmware
  update) used to recover the same months-old “previous day close” from it at every reboot and append
  exactly that. Two rules now hold the file in order: a recovered close counts only when it is in the
  past **and** newer than everything already stored, and a row older than the newest one is refused.
  A file that already carries such rows is put right on the next read and written back clean at the next
  day rollover — nothing to wipe. The same pass drops rows stamped outside 2025–2100, which a gateway
  that once ran with a corrupt clock can leave behind.
- **Monthly and yearly tables** sit above the daily charts: consumption, cost, feed-in and earnings per
  calendar month and year, and each row ends with the **meter reading at the close of that period**
  ([#148](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/148)) — the number you write down for the utility, not a
  delta. Both are grouped from the same daily rollup the day charts use, so nothing extra is written
  to flash and they reach exactly as far back as that rollup still does. The period you are currently
  in is marked `*`: its reading is the latest one so far, not a month/year end.
- Export **CSV** any time — raw samples or daily values — via the ⬇ buttons on `/history`.
- A reader that's gone out of range (or been removed) still keeps its history reachable and deletable: the
  reader picker also lists "offline" ids that only exist in stored history, not the live radio list.
- `/debug` has a **flash map** below the hex editor — a defrag-style visualization of the whole chip
  showing which OTA bank is active, how much of it is firmware vs. history data, and how full each region
  currently is.

### Surviving a firmware update (stock C3 gateway only)

An OTA update always overwrites the *inactive* OTA partition with the new firmware image — including
whatever raw-sample data happened to be using that free space. To not lose everything on every single
update, a small **256 KB reserve** at the very end of that partition is placed far enough past any
realistic firmware size that the flash write never reaches it — so it survives the update untouched,
automatically, without any special handling during the flash itself. Right *before* the flash starts, the
whole main store is snapshotted into that reserve in one shot, fair-shared across however many readers
currently have raw data (a single reader gets the *entire* 256 KB; several readers split it evenly, with
any spare share from small readers handed to the ones that need more) — so as much of the *current* data
survives as will actually fit, rather than a small fixed per-reader slice being kept in sync continuously
on every sample. On the next boot, that reserve is read back from what is now the *active* partition
(read-only) and copied into the new inactive partition, which then re-seeds the large main store from it
so history keeps flowing right where it left off. Net effect: nearly all of the OTA partition's free space
goes to day-to-day capacity, and only the newest slice is *guaranteed* to survive an update — not zero,
and not everything either.

## Setting the upload interval

Two ways, same effect (the value is delivered inside the TEA-encrypted energy-ACK that the reader already
waits ~300 ms for after each report):

- **Web UI** — type seconds into a reader card and press *Interval*.
- **MQTT** — publish the seconds as the payload to `‹base›/‹id›/set_interval`:

  ```bash
  mosquitto_pub -h 192.168.1.91 -u USER -P PASS \
    -t obi/gateway/238d4e/set_interval -m 30
  ```
  `‹base›` is your configured base topic (default `obi/gateway`), `‹id›` the 6-hex reader id. The gateway
  logs `mqtt rx set_interval 238d4e -> 30 s` and applies it on the reader's next report.

**How fast "Live" really is.** The interval is a floor, not a promise. Measured with a meter that pushes
SML every second:

| Reader | "Live" (1 s) in practice | Why |
|---|---|---|
| legacy v32 (cloud 1.0.1) | ~3–4 s stock, **~1 s** patched | arrives as interval 2; the reader pauses one interval between meter reads → [`../reader_firmware_mod/legacy_v32/`](../reader_firmware_mod/legacy_v32/) |
| v57 / v90 mods | ~10 s (expected, not measured here) | the reader only transmits in a LoRa window ~10 s after the last beacon it heard → experimental **~1 s** variant (verified on one reader) [`../reader_firmware_mod/live_v57/`](../reader_firmware_mod/live_v57/) |

For BTHome, the receiving Bluetooth proxy matters too: ESPHome's default passive scan window (30 ms of
320 ms) dropped 25–45 % of 1-s values in a live test; a LAN proxy can scan almost continuously
(`window: 300ms`).

## MQTT integration

- **Publish**: every reader is published as JSON to `‹base›/‹id›` (e.g. `obi/gateway/d70c9a`):
  ```json
  {"id":"d70c9a","uuid":"…","type":"meter","battery_mV":3080,"battery_pct":98,"rssi":-74,
   "infrared":true,"import":83049758,"export":875840,"power":null,
   "softver":57,"hardver":6,"paired":true,"legacy":false,"bootloader":false,"interval":30,"age_s":5}
  ```
- **Battery**: `battery_mV` is what the reader reports; `battery_pct` maps it linearly onto the two AA
  cells it runs on (2200 mV empty, 3000 mV full, clamped, `null` while none was ever reported). Home
  Assistant gets both: the voltage, and a **Battery level** with device class `battery` that it shows as
  the reader's battery ([#137](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/137)).
- **Availability**: an LWT topic `‹base›/status` carries `online` / `offline` (the broker publishes
  `offline` if the gateway drops), so Home Assistant marks the entities *unavailable* automatically.
- **Per-reader availability**: each reader additionally gets a retained `‹base›/‹id›/status` topic. A reader
  that misses **4 reports in a row** (its own upload interval, floor 2 min / ceiling 1 h) is published as
  `offline`, and `online` again on its next frame — so a reader with a flat battery or out of range shows up
  as *unavailable* in HA instead of freezing on its last value or dropping a bogus reading into the
  statistics. HA entities require **both** topics to be `online` (`availability_mode: all`).
- **Reader health**: a retained `‹base›/‹id›/health` topic carries one word — `ok`, `no_signal`,
  `battery_low` or `bootloader` — and is published whenever that verdict changes, *not* only when a frame
  arrives (which is exactly what stops happening when a reader dies). Home Assistant gets it as a **Status**
  sensor per reader. The same word is in the reader's JSON as `status`, and the mask behind it drives the
  dashboard's alert banner, so web, API and MQTT can never disagree — the rule lives in one place
  (`include/reader_status.h`): silent after five missed reports (floor 15 min, ceiling 1 h), battery low on
  the reader's own low-power flag or below 2.6 V. This is a slower, calmer question than the per-reader
  availability above, which answers "is this value still current?" and may flap on a weak link.
- **Gateway summary**: the gateway's own state topic carries `readers_problem` (bound readers in trouble
  right now) and `readers_missing` (bound, overdue, and not heard from at all since the gateway booted — a
  reader that went flat while the gateway restarted has no live entity of its own to report it). HA gets
  `readers_problem` as a **Reader problems** sensor, which is the single entity to put an automation on.
- **Subscribe**: `‹base›/+/set_interval` (see above).
- **Status** is exposed on `/api/status` (`connected`, `state`, `pub_count`, `last_pub_s`) and shown in the
  dashboard MQTT panel.
- **Keepalive** — how long the link may stay quiet, in *Settings → MQTT*. The default is 15 s, which is
  PubSubClient's: the gateway pings every 15 s and a broker gives up after 1.5× that, 22.5 s. The
  gateway's own state topic also goes out every 15 s, so a single late or lost publish is enough to be
  dropped. Raising it (60 s is a common broker default) rides out a dozing radio, a long flash write or a
  blocking HTTPS call; the cost is noticing a genuinely dead link later. The value is sent in CONNECT, so
  it applies from the next connect ([#146](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/146)).
- **Still dropping off the broker?** *Settings → WiFi* has a **WiFi power save** switch. On — the default,
  and the Arduino core's — the receiver only wakes for the access point's DTIM beacons: measured on a
  stock C3 gateway, 69 ms median ping and 122 ms at the 90th percentile. Off, it stays awake: 10 ms median,
  20 ms at p90. Some access points lose buffered traffic for a sleeping station for much longer than that,
  which is what this is for. It costs idle current and so a little heat — the gateway is mains powered, so
  not battery life. While BTHome advertising runs, WiFi and BLE share one antenna and "off" is only partly
  honoured: the radio still sleeps outside its WiFi time slices.
- All settings are configurable in the web UI and persisted in NVS.

### MQTTS (TLS) — what is checked, and how to debug it

The CA field holds a **trust anchor**, nothing else: the PEM you paste is handed to mbedTLS as the CA the
*broker's* certificate must chain up to (`setCACert`). The gateway never sends a client certificate — mutual
TLS is not implemented — so a broker log line like

```
OpenSSL Error[0]: error:0A000412:SSL routines::ssl/tls alert bad certificate
Client <unknown> disconnected: Protocol error.
```

is **the gateway rejecting the broker**, not the broker rejecting the gateway. The alert is all the broker
gets to see; the reason stays on the ESP32.

Two things decide whether verification succeeds:

- **The name you dialled must be in the certificate.** mbedTLS matches the exact string from the *Server*
  field against the certificate's **`dNSName` SANs**, and falls back to the **CN** only when the certificate
  carries no SAN extension at all. An **`iPAddress` SAN is not matched** by this build — so if you connect
  by IP, the certificate needs that IP spelled out as a `dNSName` (or no SAN extension and `CN = <the IP>`).
  Using a hostname that resolves on your LAN and putting it in the SAN is the clean route.
- **The chain must be complete.** If the broker's certificate is signed by an intermediate, the broker has to
  send that intermediate too (mosquitto: concatenate leaf + intermediate in `certfile`); pasting the root
  alone is not enough.

Validity dates are a separate story: ESP-IDF builds mbedTLS with `MBEDTLS_HAVE_TIME_DATE` **unset**, so
`notBefore`/`notAfter` are **not** part of the verification — an expired broker certificate is accepted.

**Debugging it:** *Settings → MQTT → Check TLS* (`POST /api/mqtt/tlsdiag`). It repeats the handshake with
verification switched off, so it can show the chain the broker really sends — subject, issuer, validity,
SANs — and then verifies that chain against the CA by hand and prints the decoded reason:

```
192.168.1.152:8883 — TLS handshake ok
#1 CN=obi-broker.local
   issued by: CN=My home CA
   valid: 2026-11-11 08:39:10 UTC … 2026-12-13 08:39:10 UTC
   SAN: obi-broker.local
verification failed:
   ! The certificate Common Name (CN) does not match with the expected CN
```

It takes whatever is currently typed into the host/port/CA fields, so a certificate can be tested before it
is saved, and it also distinguishes *nothing listening there* from *TLS did not come up* (e.g. MQTTS ticked
against a plaintext port) from *the certificate does not verify*. The date check in that output is done by
the page itself, not by mbedTLS, and an expired certificate is flagged there.

The last failed connect attempt is kept too: `/api/status` reports it as `mqtt.last_err` (PubSubClient's
state plus the mbedTLS error behind it, e.g. `connect failed | TLS -9984: X509 - Certificate verification
failed`), and the Settings page shows it next to the MQTT status.

### Home Assistant auto-discovery

The gateway also publishes **retained MQTT discovery configs** under the `homeassistant/…/config` prefix, so
every reader shows up **automatically** as a Home Assistant device — no manual YAML. The state stays the single
JSON above; each discovery entity just points a `value_template` at one of its fields.

- **Prefix is fixed** to `homeassistant/` and is **independent of your base topic** — leave the base topic at
  its default (`obi/gateway`); do **not** set it to `homeassistant/…`.
- Entities created per reader (grouped under one device *"OBI meter ‹id›"*):
  - **Sensors**: Import, Export (energy, **Wh**, `total_increasing`), Power (W); plus diagnostics Battery (V),
    RSSI (dBm), Last seen (s), UUID, Type, Firmware and Hardware (shown separately, e.g. FW 57 / HW 6).
  - **Import T1 (1.8.1), Import T2 (1.8.2)** (energy, **Wh**, `total_increasing`) — the meter's own tariff
    registers, only for a reader running `reader_modded_89mock_v90_TARIFF.bin` on a two-tariff meter —
    the reader image has to be flashed too (see [Reader firmware OTA over LoRa](#reader-firmware-ota-over-lora)
    and "Using it" in [reader_firmware_mod](../reader_firmware_mod/README.md#using-it)). Announced once the first valid pair
    arrives; also in the MQTT state and `/api/readers` as `import_t1` / `import_t2` (`null` otherwise).
  - **Binary sensors** (diagnostic): Optical sensor, Paired, Legacy protocol, Bootloader mode.
  - **Number — Upload interval**: writes seconds to `‹base›/‹id›/set_interval`, so you can change the interval
    straight from Home Assistant (1–65535 s).
- The gateway itself shows up as its own device *"OBI Gateway ‹gwid›"* (diagnostics, Restart button, …) and
  carries an **Update — Firmware update** entity: HA shows *installed* vs. *latest* release and an **Install**
  button that pulls the newest GitHub release for this board — the same path as **Settings → Firmware**
  (it honours the repo set there, e.g. your fork). The latest release is looked up one minute after MQTT
  connects and then every auto-update interval (default 24 h); this is only a lookup, nothing is installed
  unless you press Install (or turned on auto-update). State JSON is retained on
  `‹base›/gateway/‹gwid›/update`, Install publishes `install` to `‹base›/gateway/‹gwid›/update/install`.
  MQTT is paused while the image downloads, so HA shows the install as running (no %) until the gateway is
  back on the new version.
- **One topic per value, if you want it** (*Settings → MQTT → Measurement format*): **JSON** (default, one
  document per reader on `‹base›/‹id›` — what Home Assistant discovery reads), **individual topics**, or
  **both**. Individual topics put every measurement on its own topic carrying a plain number, so ioBroker,
  InfluxDB or Grafana get numeric data points without a script splitting the JSON first
  ([#143](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/143)):
  ```text
  ‹base›/‹id›/import 835045   export 44035   power 155   power_calc 174   import_t1   import_t2
            battery_mV 3200   battery_pct 100   rssi -67   snr 12.5   infrared 1
            today_wh 2452   today_exp_wh 0   today_cost 0.760   today_earn 0.000
            tariff_zone flat   tariff_rate_cent 31.00   day_wh/night_wh or ht_wh/st_wh/nt_wh
  ```
  Booleans go out as `1`/`0`, and **a value the gateway does not have is left out, never sent as `0`** — a
  meter without export, a reader that has not reported a battery, or the tariff registers of a reader that
  does not have them simply have no topic. Each value is **retained**, so a subscriber that connects between
  two reader reports starts with the last reading instead of nothing; one set goes out per reader report, so
  the rate follows that reader's upload interval. `‹base›/‹id›/status` (availability) and
  `‹base›/‹id›/health` (the reader's own verdict) keep their meaning and are not touched. The metadata —
  type, firmware and hardware version, UUID, note, pairing flags — stays in the JSON document.
- **Home Assistant discovery can be switched off** (*Settings → MQTT*) for installations that do not use HA.
  Switching it off **removes** the entities it created (empty retained configs) instead of leaving them
  behind with no data, and switching it back on re-announces everything. It is also skipped while the format
  is *individual topics* only, since discovery describes entities that read the JSON topic. Deleting a
  reader removes all of its entities too — that list had quietly fallen a dozen entities behind the one that
  creates them, so a few always stayed in HA as ghosts.
- **Command topics only act on their exact payload, and never on a replay.** The Restart button publishes
  `reboot` to `‹base›/gateway/‹gwid›/reboot` and Install publishes `install` — anything else on those topics
  (an empty payload, `0`, `false`, `null`) is logged and ignored. A command that arrives in the first 5
  seconds after the gateway subscribed is ignored as well and cleared from the topic if it was retained:
  brokers replay stored values when a client connects (ioBroker's *"publish own states on connect"*), and a
  replayed `reboot` used to put the gateway in a reboot loop
  ([#142](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/142)). Pressing the button in
  Home Assistant is unaffected — it sends exactly that payload, just not in that window.
- **Why the gateway last came up** is in `/api/status` as `last_reboot` and in the dashboard footer next to
  the uptime: a restart this firmware does itself names its reason (*"reboot command over MQTT"*, *"restart
  pressed in the dashboard"*, *"firmware update from GitHub"*, …), and otherwise the chip's reset reason is
  reported (*"crash (panic)"*, *"watchdog"*, *"brownout (power supply)"*, *"power-on"*) — so an unexpected
  reboot can be told apart from a commanded one.
- Discovery is (re)sent automatically after every MQTT (re)connect and when a new reader first reports. The
  MQTT panel also has a **"Send discovery"** button next to *Save* to push all configs on demand.
- Import/export are reported as raw **Wh** (`total_increasing`), matching the meter's native unit — divide by
  1000 in HA if you prefer kWh. Null/`n/a` readings are guarded, so a missing value never pushes a bogus `0`.

## EcoFlow STREAM as a consumer — EcoTracker emulation <a id="ecoflow-stream"></a>

An EcoFlow **STREAM (Ultra / Ultra X / AC Pro)** needs a grid meter at the house connection point to run its
zero-export / self-consumption control loop. If your OBI reader already sits on that meter, the gateway can
**be** that grid meter for the STREAM — with no other hardware and no cloud on either side:

- Settings → **EcoFlow STREAM (EcoTracker emulation)** → enable, pick the reader (or leave it on *automatic*).
  If the reader has no reading yet (fresh setup), press **Pairing mode** first — see below.
- In the EcoFlow app: STREAM → add an **external power meter** → type **"ECOTRACKER IR"**. Phone, gateway and
  STREAM must share one network/broadcast domain during pairing (mDNS). The app does **not** ask for an IP —
  discovery is mDNS-only, which is exactly what the emulation advertises.
- After adoption the STREAM itself polls `GET /v1/json` on the gateway about once a second, straight from its
  own ESP32 — the readings never leave your LAN.

Why EcoTracker and not the officially advertised Shelly 3EM? EcoFlow reads a Shelly through **Shelly's cloud**
(a proprietary, encrypted uplink that cannot be emulated) — a virtual Shelly gets discovered, added, and then
sits at "connection pending" forever. The EcoTracker path is **local by design**: recent EcoFlow firmware pairs
it exclusively over mDNS. The emulation follows everHome's published Local API (`power` in W, positive =
importing; `energyCounter*` in Wh, monotonic — the exact units the reader already reports, so nothing is
converted or guessed).

Notes:

- `GET /v1/json` is served **without login** even when the dashboard has a password — the STREAM's
  microcontroller can't authenticate. It exposes only that one reader's W/Wh readings, and answers 404 while
  the feature is disabled (which is the default). If you want to narrow it anyway, the settings card takes an
  optional **client allowlist** — comma-separated IPv4 addresses and/or CIDR ranges (e.g. the STREAM's IP);
  everyone else gets **403**. Give the STREAM a fixed address in your router first, or a DHCP change locks it out.
- The payload's `powerPhase1..3` fields are what the STREAM shows per phase; the settings card lets you put the
  reading on L1 (default), L2 or L3. The total `power` it regulates on is unchanged either way.
- A reader reports on an interval (minutes), the STREAM polls every second — that's fine: the payload's
  `agePower` field carries the reading's age. Once a reading is older than the configurable staleness limit
  (default 300 s) the gateway answers **503** instead of a stale value, so the STREAM never regulates against
  fiction. For a snappier loop, lower the reader's upload interval and give the reader USB power (its optical
  readout must be active — short-press the reader button so `infrared` is 1).
- **Pairing mode**: the EcoFlow app rejects the meter on any error during adoption, so pairing fails while the
  gateway has no usable reading (fresh setup, stale meter). The settings card's **Pairing mode** button arms a
  15-minute window during which `/v1/json` answers a neutral **all-zeros** payload instead of an error — real
  readings still win over the zeros. It disarms itself after 15 minutes (or on the button, or on reboot), so a
  forgotten switch can't leave the STREAM regulating against fiction.
- The app's meter status dot is an "in active use" flag, not a reachability check — judge success by the
  **"being polled"** status line in the settings card, not by the app.
- The emulated identity (serial + MAC under everHome's `B4:3A:45` OUI) is generated once and persisted, so the
  pairing survives reboots and firmware updates. The published energy counters are kept monotonic even across
  a reader switch, because a consumer that sees its meter run backwards may reject it.

## Reader firmware OTA over LoRa

Pick a reader's `.bin`, press **Flash firmware**, confirm the warning. The gateway advertises the new
version in the energy-ACK; after three acks the reader resets into its **bootloader** and pulls the image
block-by-block, which the gateway serves. The reader validates the image (CRC) **before** writing, so a
bad file is rejected, not bricked.

Three pull protocols are implemented and verified — the gateway answers whichever the reader uses:

| Reader request | Gateway response | Block layout |
|---|---|---|
| cmd 33 (newer) | cmd 34 | `[type][offset:4][ver][64 B][crc16]` (crc after block) |
| cmd 21 (bootloader) | cmd 53 | `[offset:4][f1][crc16][64 B]` (crc before block) |
| cmd 20 | cmd 52 | `[offset:4][ver][64 B]` (no crc) |

A reader that is **already stuck in its bootloader** (begging with cmd 20/21/33) is picked up
automatically: it appears on the dashboard in bootloader mode, so you can arm an image and recover it.
This was verified live — a reader that would not boot was pulled to a known-good version and came back
online. Reader images must be dumped from a device you own; see [`../firmware/`](../firmware/).

## Architecture & source files

The firmware is split so the radio state machine and the network stack never block each other.

| File | Responsibility |
|---|---|
| [`src/main.cpp`](src/main.cpp) | LoRa state machine: RX dispatch, beacon/scan/bind TX, ECDH, energy decode + ACK, OTA serving |
| [`include/obi_proto.h`](include/obi_proto.h) | Frame build/parse, `obi_crc16` (MODBUS split-table), `obi_xor`, TEA-ECB encrypt/decrypt (little-endian words) |
| [`include/obi_ecdh.h`](include/obi_ecdh.h) · [`src/obi_ecdh.cpp`](src/obi_ecdh.cpp) | mbedTLS secp256r1 key-pair + shared secret (TEA key = first 16 bytes of shared X) |
| [`include/reader.h`](include/reader.h) | Shared `Reader` state (identity, key, telemetry, interval, bootloader flag) + the web↔LoRa API |
| [`include/gateway_web.h`](include/gateway_web.h) · [`src/gateway_web.cpp`](src/gateway_web.cpp) | WiFiManager portal, HTTP dashboard, REST API, MQTT client (publish + command RX) — pinned to core 0 |
| [`include/board_config.h`](include/board_config.h) | Pin presets per board |
| [`platformio.ini`](platformio.ini) | Build envs + library deps (RadioLib, WiFiManager, PubSubClient) |

**Key functions in `main.cpp`:** `sendBeacon` (cmd 15), `sendScan` (36), `sendBind` (59),
`sendEcdhReply` (32), `sendEnergyAck` (38/40, TEA-encrypted, carries interval + version), `serveOtaRequest`
(cmd 33→34), `serveOtaLegacy` (cmd 20/21→52/53), `handleRx` (the command dispatch), and the
`gw_ota_*` / `gw_request_interval` bridge that the web UI calls.

**How pairing works** (all handled automatically): the reader is passive and waits for the gateway. It
accepts our 1 Hz beacon (it only checks the gateway id), announces (cmd 17/35) or reconnects (cmd 18/58);
we scan-ack + bind (cmd 59); the reader runs a mutual **ECDH P-256** exchange (cmd 32) and from then on
TEA-encrypts its energy payloads with the derived key. The legacy **v32** reader (cloud firmware "1.0.1")
does the **same** ECDH + TEA-ECB dance — it even *requires* its acks TEA-encrypted (reversed from its
`sub_B7A0` handler) — just with the older command numbers (cmd 24/25 energy → 56/57 acks) and the legacy
energy layout. It is **not** XOR-only. Turn the vendor bridge off and it happens on its own — no factory
reset required.

## Notes & limits

- **Reader button:** a *short* press activates the infrared/optical readout (values start flowing,
  `infrared` flips to 1); a **~10-second** hold factory-resets/re-pairs the reader.
- Smart-outlet devices (type `0x11`, cmd 41/43) are identified in the protocol but not decoded here — the
  dashboard targets meter readers.
- OTA is unsigned on the analyzed firmware (integrity CRC only), which is what makes custom reader firmware
  possible; re-verify on your own unit, firmware can change.

## Reference

- LoRa frame + commands: [`../03-reverse-engineering/lora-protocol.md`](../03-reverse-engineering/lora-protocol.md)
- Talking to the reader passively (sniffer): [`../05-lora-direct-868mhz/`](../05-lora-direct-868mhz/)
- Reader = BAT32G135, OBIS / IEC-62056: [`../02-hardware/`](../02-hardware/)
- Reader firmware in IDA (bring your own dump): [`../firmware/`](../firmware/)

---
<a id="deutsch"></a>
# Open OBI Energy Meter — ESP32 + SX1262 LoRa-Gateway  🇩🇪

Eine **eigenständige Firmware** für beliebige ESP32 + Semtech SX1262, die die **OBI/heyOBI-Bridge komplett
ersetzt**. Sie spricht direkt das proprietäre LoRa-Protokoll der Reader (Kopplung, ECDH, TEA-Entschlüsselung,
Energie-Dekodierung), bietet ein **Web-Dashboard + MQTT**, lässt das **Upload-Intervall je Reader** einstellen
und kann **Reader-Firmware über die Luft flashen** — inklusive Rettung eines Readers, der in seinem Bootloader
festhängt. Keine Hersteller-Bridge, keine Hersteller-Cloud.

> ✅ **Du brauchst keine neue Hardware — sie läuft auch auf dem *originalen* OBI/heyOBI-ESP32-C3-Gateway.**
> Flashe das Stock-Gerät, das du ohnehin besitzt (Env `obi_gateway_c3`), und dein **gesamtes** Setup —
> Reader, Gateway und Home Assistant — wird **zu 100 % lokal, ganz ohne Cloud.** Siehe
> [**Auf dem originalen OBI-Gateway betreiben**](#stock-c3-de) unten.

**🌐 Sprache:** [English ↑](#english) · **Deutsch** (unten)

> ⚠️ **Nur an eigenen Geräten verwenden.** Regulierte Funkfrequenzen — halte die lokalen 868-MHz-ISM-Regeln
> (Duty-Cycle usw.) ein. Es werden keine Hersteller-Firmware-Binaries mitgeliefert; Reader-Images müssen von
> einem eigenen Gerät stammen (siehe [`../firmware/`](../firmware/)).

---

## Screenshots — die Custom Firmware auf einem originalen OBI Gateway

Alles unten kommt direkt vom ESP32 — keine App, keine Cloud. Öffne `http://‹gateway-ip›/` in einem beliebigen
Browser (Handy oder Desktop), oben rechts per Umschalter DE/EN wählen.

### Dashboard — Live-Reader
![Dashboard mit Live-Reader-Karten](images/Overview_main.png)

Die Startseite. Eine Statusleiste oben zeigt **WLAN**, **MQTT** (Broker + Nachrichtenzahl + letztes Publish),
**Radio** (869,5 MHz · SF7 · BW500), Reader-Anzahl und die Chip-Temperatur des C3. Jeder Zähler-Reader
bekommt eine Karte mit **Bezug / Einspeisung / Leistung**, **Batterie** (mit Ladebalken), **Optik-Sensor**-
Status und **Zuletzt gesehen**. Neue Reader erscheinen ausgegraut, bis du **Bind** drückst (oder *Bind all
for 3 min*); ein gekoppelter Reader zeigt zusätzlich ein **Intervall setzen**-Feld und einen **Firmware
flashen**-Auswähler direkt auf der Karte. Hinter dem Stift steht neben dem Anzeigenamen ein freies
**Notizfeld** (bis 48 Zeichen) für das, wofür im Namen kein Platz ist — Zählernummer oder Vertragsnummer
des Versorgers. Es erscheint auf der Karte, in `/api/readers`, im MQTT-Payload des Readers und als
Diagnose-Sensor *Note* in Home Assistant.

**Warnungen.** Meldet ein gebundener Reader nicht mehr, steht das in einem roten Banner über den Karten —
mit Reader-Name und Problem: *kein Signal* (nach 15 Minuten, bei längerem Intervall nach fünf verpassten
Meldungen), *Batterie schwach* (das Low-Power-Flag des Readers selbst oder unter 2,6 V), *steckt im
Bootloader-Modus* und *seit dem Start des Gateways nicht gesehen*. Letzteres ist der wichtige Fall: ein
Reader, dessen Batterie während eines Gateway-Neustarts leer wurde, hat gar keinen Live-Eintrag und
würde sonst einfach kommentarlos in der Liste fehlen (die gebundene Menge kommt deshalb direkt aus dem
NVS; die Warnung wartet, bis eine Meldung dieses Readers wirklich überfällig ist, ein Neustart allein
löst sie also nie aus). Jede Meldung lässt sich mit ✕ ausblenden, wenn der Ausfall gewollt ist; das gilt für genau diesen
Vorfall, die Warnung kommt also wieder, wenn der Reader sich erholt und später erneut ausfällt.

### History — kWh & Kosten pro Tag
![Energie-Verlauf je Reader](images/Overview_history.png)

Verlauf je Reader, auf dem Gerät aus den Zählerständen berechnet. Kacheln für **Bezug gesamt**,
**Einspeisung gesamt**, **Verbrauch heute**, **Kosten heute** (zu einem selbst gesetzten ct/kWh-Preis) und
Einspeisung heute. Darunter Balkendiagramme **Verbrauch pro Tag** und **Einspeisung pro Tag** sowie die
kumulierten **Bezugs-** und **Einspeise**-Zählerkurven. Alles aus den Zähler-Deltas — unabhängig vom
Momentan-Watt-Wert.

### Radio live — roher LoRa-Verkehr
![Live-LoRa-Frame-Monitor](images/Overview_radio.png)

Ein Live-Monitor jedes LoRa-Frames, das das Gateway sendet und empfängt — das 1-Hz-**Beacon** und der
**Scan** des Masters sowie die **reconnect / energy / ack**-Frames der Reader — mit Richtung, Reader-ID,
Command-Name+Nummer, Länge, **RSSI/SNR** und den Rohbytes. Unbezahlbar, um eine Kopplung zu beobachten oder
die Reichweite zu debuggen. Nach id/cmd filtern, pausieren oder leeren.

### Einstellungen — WLAN, MQTT(S), Login, Zeit, Firmware
![Einstellungsseite](images/Overview_settings.png)

Eine Seite für alles: **WLAN** (Scan/Verbinden oder Captive-AP, dazu ein optionales **Passwort für den
Einrichtungs-Hotspot** selbst — standardmäßig offen/ohne Passwort), **MQTT** mit optionalem **MQTTS/TLS**,
CA-Feld und *Discovery senden*, ein **Web-Zugang-Login** zum Sperren des Dashboards, **Zeitzone** und der
**Firmware**-Block — *nach Updates suchen* / GitHub-Release ziehen / manuell eine `.bin` flashen / ein
**automatischer Update-Zeitplan** (standardmäßig aus — Stunden oder Tage, zieht aus diesem Repo oder einem
eigenen Fork), dazu ein **Werksreset**.

### Debug — Roh-Flash-Tool, Speicherkarte & Voll-Backup
![Flash-Debug-Hex-Tool](images/Overview_debug.png)

Ein Flash-Inspektor für Power-User: Roh-Flash als Hex ansehen, **eFuses** lesen und — am wichtigsten —
**Dump full flash**, um ein vollständiges Backup des Geräts zu ziehen (Bootloader + Partitionstabelle +
beide OTA-App-Slots + NVS). Da die Partitionstabelle Dual-OTA ist, liegt deine **originale Stock-Firmware
nach dem Umflashen weiter unangetastet im anderen Slot** — so holst du ein volles Stock-Backup direkt vom
Gerät; der History-Speicher erkennt dieses Image und lässt den Slot in Ruhe, bis du etwas anderes sagst,
weshalb dieselbe Seite den Button **Slot für die History freigeben** anbietet ([#100](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/100)). Unter dem Hex-Editor zeigt eine **Speicherkarte** den ganzen Chip als Defragmentierungs-artige
Übersicht — welche OTA-Bank aktiv ist, wie viel davon Firmware bzw. History-Daten sind, und wie voll jeder
History-Bereich gerade ist (siehe [Energie-Historie & Speicher](#energie-historie--speicher) unten).
Gerät.

---

## Was es macht

Das OBI-System ist ein Sternnetz: eine netzbetriebene **Bridge** ist der Master, und batteriebetriebene
**Reader** (BAT32G135, am optischen Port deines Stromzählers) sind Clients, die beacon-synchron aufwachen und
Energie melden. Diese Firmware **ist dieser Master.** Es ist kein LoRaWAN — die Module sind nur LoRa-PHY, das
Protokoll darüber ist ein proprietäres OBI-Protokoll (eigenes Framing, Command-Dispatch, XOR- + TEA-Krypto,
Bind + ECDH). Alles wurde aus Firmware `1.2.1` reversed; Details in
[`../03-reverse-engineering/lora-protocol.md`](../03-reverse-engineering/lora-protocol.md).

## Funktionen

| # | Funktion | Hinweise |
|---|---|---|
| 1 | **Vollständiger Bridge-Ersatz** | 1-Hz-Zeit-Beacon, Scan, Announce/Reconnect, Bind, gegenseitiger **ECDH (P-256)**-Schlüsseltausch |
| 2 | **Beide Reader-Generationen** | `1.2.x` und der Legacy-v32-Reader (Cloud „1.0.1"/softver `32`) — **beide TEA-ECB mit Pro-Gerät-ECDH-Schlüssel**, nur das Frame-Layout unterscheidet sich; automatisch erkannt |
| 3 | **Energie-Dekodierung** | Bezug / Einspeisung / Leistung, Batterie, Firmware-/Hardware-Version, Infrarot- & Low-Power-Flags |
| 4 | **Upload-Intervall setzen** | je Reader, über die Web-UI **oder** MQTT — reist im verschlüsselten Energie-ACK mit, auf den der Reader ohnehin wartet |
| 5 | **Reader-Firmware-OTA über LoRa** | eigenes Reader-Image flashen; alle drei Pull-Protokolle bedient; kann einen im Bootloader festhängenden Reader **wiederbeleben** |
| 6 | **Web-Dashboard** | WLAN-Einrichtung per Captive-Portal, Live-Reader-Karten, Intervall- + Firmware-Steuerung, DE/EN-Umschalter |
| 7 | **MQTT + Home Assistant** | publiziert jeden Reader als JSON; **HA-Auto-Discovery** (Sensoren, Binärsensoren, Verfügbarkeit + einstellbares Intervall-`number`), sodass Geräte automatisch erscheinen; **Command-Topic** zum Fern-Setzen des Intervalls |
| 8 | **Persistenz** | Reader-UUIDs + MQTT-Einstellungen im NVS gespeichert, überstehen Neustarts |
| 9 | **Board-generisch** | beliebiger ESP32 / ESP32-S3 + SX1262 via `board_config.h`; nicht an ein Hersteller-Board gebunden |
| 10 | **On-Board-E-Ink** | Heltec Vision Master E290 2,9″-Display zeigt Live-Status von Gateway + Readern (über das Board-Flag automatisch; andere Boards unberührt) |
| 11 | **Auto-Update von GitHub** | zieht das neueste Release nach Zeitplan (Stunden oder Tage) — **standardmäßig aus**, zeigt auf dieses Repo oder einen eigenen Fork |
| 12 | **Große On-Device-History** | Tageswerte liegen immer in der kleinen 128-KB-Partition; auf dem Stock-C3-Gateway nutzen Rohdaten bis zu **~1,6 MB** sonst ungenutzten OTA-Partitionsspeicher und überstehen trotzdem ein Firmware-Update über eine kleine garantierte Reserve |
| 13 | **EcoFlow-STREAM-Netzanschlusszähler** | emuliert einen **everHome EcoTracker IR** (mDNS `_everhome._tcp` + `GET /v1/json`), sodass ein EcoFlow STREAM Ultra / Ultra X / AC Pro einen Reader **direkt und komplett lokal** als Netzanschluss-Messgerät übernimmt — ohne Cloud, ohne Zusatzgerät; standardmäßig aus ([Details](#ecoflow-stream-de)) |

## Hardware & Verdrahtung

Beliebiger ESP32 (klassisch oder S3) plus ein **Semtech SX1262**-Modul. Du brauchst sieben GPIOs plus die
TCXO-Spannung. Presets liegen in [`include/board_config.h`](include/board_config.h); per Build-Flag wählen.

| Signal | Heltec Vision Master E290 / T190 (`OBI_BOARD_HELTEC_S3`)<br>Heltec WiFi LoRa 32 V3 / Wireless Stick V3 (`OBI_BOARD_HELTEC_LORA32_V3`) | LILYGO T-Beam / T3 (`OBI_BOARD_TTGO_TBEAM_SX1262`) |
|---|---|---|
| NSS  | 8  | 18 |
| SCK  | 9  | 5  |
| MOSI | 10 | 27 |
| MISO | 11 | 19 |
| RST  | 12 | 23 |
| BUSY | 13 | 32 |
| DIO1 | 14 | 33 |
| TCXO | DIO3 @ 1,8 V | DIO3 @ 1,8 V |
| RF-Schalter | DIO2 | DIO2 |

Die beiden Heltec-Presets teilen die obigen Funk-Pins und unterscheiden sich nur drumherum: der Vision
Master treibt das 2,9″-E-Ink und hat seinen Werksreset-Taster auf GPIO21, beim WiFi LoRa 32 V3 ist dieser
GPIO die Reset-Leitung des OLED und der Taster ist PRG auf GPIO0. Den V3 mit dem Vision-Master-Preset zu
bauen ließ ihn alle ~11 s seine Einstellungen löschen und neu starten ([#98](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/98)).

Für andere Verdrahtung den `OBI_BOARD_CUSTOM`-Block anpassen (`LORA_TCXO_V 0.0f`, falls dein Modul einen
Quarz statt eines TCXO hat).

### Funkparameter (aus `reader_v1.2.1` reversed, exakt)

| Frequenz | Modem | BW | SF | CR | Präambel | Header | CRC | IQ | Sync-Wort | Sendeleistung |
|---|---|---|---|---|---|---|---|---|---|---|
| **869,500 MHz** | LoRa | **500 kHz** | **7** | **4/5** | **12** | explizit | an | normal | **0x1424** (privat / `0x12`) | +22 dBm |

## Schnellstart

```bash
# 1. PlatformIO installieren (einmalig)
pip install platformio

# 2. Für dein Board bauen + flashen (aus diesem Ordner)
pio run -e vision_master_e290 -t upload      # Heltec Vision Master E290 / T190 (ESP32-S3 + SX1262)
pio run -e heltec_wifi_lora32_v3 -t upload   # Heltec WiFi LoRa 32 V3 / Wireless Stick V3
pio run -e ttgo_tbeam_sx1262  -t upload      # LILYGO T-Beam / T3
pio run -e generic_esp32s3    -t upload      # eigene Verdrahtung (board_config.h → OBI_BOARD_CUSTOM)
pio run -e generic_esp32      -t upload      # klassischer ESP32 + eigene Verdrahtung
pio run -e obi_gateway_c3                    # ★ das ORIGINALE OBI/heyOBI-C3-Gateway — anders geflasht, siehe unten

# 3. Serielles Log ansehen
pio device monitor -b 115200
```

> ★ Der Stock-Build `obi_gateway_c3` hat **kein `-t upload`** — der Bootloader des Originals ist gesperrt,
> deshalb wird es übers Netzwerk geflasht. Siehe [**Auf dem originalen OBI-Gateway betreiben**](#stock-c3-de).

**Erster Start:** das Gerät öffnet ein WLAN-Einrichtungsportal namens **`OpenOBI-<MAC>`** (z. B.
`OpenOBI-3AF4C2`, die letzten 3 Bytes der Geräte-MAC, damit sich zwei Gateways nie in die Quere kommen)
unter `192.168.4.1`. Verbinde dich damit, gib dein WLAN (und optional MQTT) ein, speichern. Das Dashboard ist
dann unter der im seriellen Log ausgegebenen IP erreichbar (`http://‹geräte-ip›/`). LoRa läuft sofort —
schalte die Hersteller-Bridge **aus**, und die Reader koppeln sich innerhalb einer Minute von selbst an
dieses Gateway.

## Auf dem *originalen* OBI-Gateway betreiben (gesperrter C3) → komplett lokal <a id="stock-c3-de"></a>

**Keine zusätzliche Hardware nötig:** diese Firmware läuft auch auf dem **originalen OBI/heyOBI-ESP32-C3-
Gateway**, das du bereits gekauft hast. Einmal umgeflasht ist die ganze Kette — Reader → Gateway → Home
Assistant — **zu 100 % lokal, ohne Cloud.**

Der Stock-C3 hat einen **gesperrten Bootloader** (ROM-Download-Modus per eFuse deaktiviert → **kein Flashen
über UART/JTAG**). Die offene Firmware wird deshalb **einmalig** über den **geräteeigenen Cloud-OTA-Weg
aufgespielt — gerichtet auf *deinen* Server, nicht den des Herstellers.** Das OTA der Stock-Firmware ist
unsigniert (nur Integritäts-CRC), was dieses Self-Update überhaupt erst möglich macht. Die vollständige
Schritt-für-Schritt-Anleitung (Gerät auf eigene Cloud → `.bin` besorgen → Image pushen → danach optional das
Stock-Image über die Debug-Seite des Geräts sichern) steht im Haupt-README:

- 🇩🇪 / 🇬🇧 **[Stock-Gateway → eigene Firmware, Schritt für Schritt](../README.md#stock-to-custom)**

Du brauchst nicht mal die Toolchain — **lade das fertige C3-Image von der
[Releases-Seite](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/releases)**, oder bau es selbst:

```bash
pio run -e obi_gateway_c3     # -> .pio/build/obi_gateway_c3/firmware.bin  (kein -t upload: der C3 nimmt kein UART)
```

**Nach diesem ersten Cloud-OTA ist es zu 100 % lokal — nie wieder eine Cloud nötig.** Die Firmware bringt
einen eigenen Web-Updater mit, jedes spätere Update läuft einfach über **Einstellungen → Firmware** (`.bin`
hochladen oder GitHub-Release ziehen) oder ein `POST /api/selfupdate` mit der neuen `firmware.bin`. Ein
falsches Image wird abgelehnt, die laufende Firmware bleibt erhalten (brick-sicheres Dual-OTA). Der
Build-→-Flash-→-Verify-Ablauf und die Endpoint-Details stehen in [`PROJECT_NOTES.md`](PROJECT_NOTES.md).

## Web-Dashboard

- **WLAN-Captive-Portal** (WiFiManager) — keine fest verdrahteten Zugangsdaten; jederzeit neu konfigurierbar.
  Bricht die Verbindung ab, versucht das Gateway im Hintergrund alle 30 s erneut das gespeicherte Netz — erholt
  sich also von selbst, ohne manuellen Neustart. Ohne WLAN öffnet der Einrichtungs-Hotspot (`OpenOBI-<MAC>`).
  Optional begrenzt **Einstellungen → Hotspot nur 10 min nach Start oder Tastendruck** ihn auf 10 min nach dem
  Start oder nach kurzem Tippen auf die Gehäusetaste (`OBI_SETUP_AP_MS`); ein späterer WLAN-Ausfall öffnet ihn
  dann nicht erneut. Er bleibt offen, solange ein Client verbunden ist oder noch kein WLAN gespeichert ist. Optional mit Passwort in den Einstellungen — standardmäßig offen/ohne.
- **Live-Reader-Karten**: 3-Byte-ID, 16-Byte-**UUID**, Gerätetyp, Firmware-/Hardware-Version, RSSI,
  Batterie, Infrarot-(Zähler-Lese-)Status sowie Bezug / Einspeisung / Leistung.
- **Je Reader**: **Upload-Intervall** setzen, **Firmware flashen** (`.bin`-Auswahl → Over-the-Air-Update) und
  den Reader **löschen** (✕) — praktisch bei einem Phantom aus fehlerhaftem RX. Löschen gibt nur den Slot frei
  (und entfernt seine Home-Assistant-Entities); es ist **keine** dauerhafte Sperre, ein echter Reader taucht
  beim nächsten Frame wieder auf.
- **Bootloader-Badge**: ein Reader, der in seinen OTA-Bootloader neu gestartet ist, wird mit einem
  ⚙ *"Bootloader-Modus — bereit zum Flashen"* angezeigt, damit du auch dann Firmware für ihn scharfschalten
  kannst, wenn er keine Energie sendet.
- **MQTT-Panel** (⚙): Host/Port/Benutzer/Passwort/Basis-Topic konfigurieren und Live-Status sehen
  (verbunden, zuletzt gesendet, Anzahl); ein **Discovery senden**-Button publiziert alle
  Home-Assistant-Discovery-Configs neu.
- **DE/EN-Umschalter**, im Browser gemerkt.
- **Nachtmodus** in den Einstellungen hält die Status-LED im Normalbetrieb dunkel: WLAN-Heartbeat, LoRa-Empfangsblitze **und** das Muster für „kein WLAN / Setup-AP" sind stumm — ein Router, der sein WLAN nachts abschaltet, lässt die LED damit nicht mehr bis zum Morgen blinken. Zwei Anzeigen bleiben, beide für jemanden, der direkt am Gerät steht: ein laufendes OTA (nach Sekunden vorbei, Bedeutung „jetzt nicht vom Strom trennen") und das schnelle Blinken, während die Gehäusetaste in Richtung Werksreset gehalten wird. Ein Gateway ohne konfiguriertes WLAN blinkt weiterhin — der Nachtmodus ist standardmäßig aus und wird vom Werksreset gelöscht.
- Der Web-/MQTT-Stack läuft auf **Core 0**, LoRa auf **Core 1**, damit HTTP-Verkehr das Funk-Timing nie stört.

### On-Board-E-Ink-Display (Heltec Vision Master E290)

Beim `vision_master_e290`-Build zeigt das 2,9″-E-Paper (DEPG0290BNS800 / SSD1680, 296×128) eine Live-Statusseite:
**WLAN-IP** (bzw. den Setup-AP-Hinweis), **MQTT**-Zustand, Reader-Anzahl und je Reader eine Zeile mit ID,
Bezug/Einspeisung (kWh), Infrarot-Status, RSSI und Batterie. Es läuft auf **Core 0** an einem **eigenen
SPI-Bus** (Pins in [`include/board_config.h`](include/board_config.h)) und rührt das Funk-Timing nie an. Um das
langsame, verschleißende Panel zu schonen, wird nur neu gezeichnet, wenn sich die Werte ändern (flackerfreier
Partial-Refresh, gelegentlich ein Full-Refresh gegen Ghosting). Andere Boards sind unberührt — der Display-Code
hängt am Board-Flag `OBI_HAS_EPD`, und GxEPD2 wird nur im Heltec-Env eingebunden.

## Energie-Historie & Speicher <a id="energie-historie--speicher"></a>

Die Energiezähler jedes Readers werden **direkt auf dem Gerät** protokolliert — keine Cloud, keine SD-Karte.
Die `/history`-Seite zeigt kumulierten Bezug/Einspeisung, Balkendiagramme für Verbrauch/Einspeisung pro Tag
(mit Kosten, zu einem einmal für alle Reader gesetzten ct/kWh-Preis) und eine rohe Watt-Tabelle mit sowohl
dem Leistungswert des Zählers selbst als auch einem rein aus den Import/Export-Zählerstand-Deltas berechneten
— nützlich, wenn der eigene Watt-Wert eines Zählers fehlt oder falsch ist (z. B. eine fehlerhafte 24-Bit-
Vorzeichenerweiterung bei negativer Leistung, die manche DWSB20-2TH-Einheiten betrifft).

- **Wie viel geschrieben wird, ist einstellbar.** *Einstellungen → Sonstiges → Verlaufsspeicher* kennt drei
  Stufen — gedacht für Setups, die jeden Messwert ohnehin anderswo archivieren (MQTT → InfluxDB,
  Home-Assistant-Langzeitstatistik) und dem Gateway die zweite Kopie ersparen wollen:
  **Vollständig** (Standard) schreibt beide Logs wie unten beschrieben. **Nur Tageswerte** lässt das
  Rohdaten-Log weg — das ist der einzige häufige Schreiber, höchstens ein Messpunkt pro Reader und 30 s,
  während eine Tageszeile *ein* Schreibvorgang pro Reader und Tag ist — und behält damit die Tagesbalken
  und die Tagesbasis, aus der sich die MQTT-`today_*`-Felder nach einem Neustart wiederherstellen.
  **Aus** schreibt gar nichts mehr; ohne diese Basis bleiben `today_*` nach einem Neustart bis zum
  nächsten Mitternacht `null` ([#108](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/108)) —
  unkritisch, wenn das eigentliche Archiv woanders liegt. In beiden reduzierten Stufen arbeitet die
  `/history`-Seite mit einem RAM-Ring der letzten ~512 Messpunkte weiter (bei einem einzelnen Reader etwa
  4 h; ~10 KB Heap, nur belegt solange die Stufe nicht *Vollständig* ist), und die Speicherzeile der Seite
  sagt das auch, statt Flash-Zahlen zu zeigen, die sich nicht mehr bewegen. Schon gespeicherte Daten werden
  nie gelöscht — Umschalten stoppt bzw. setzt nur die Schreibvorgänge fort. Per Skript macht
  `POST /api/histmode` mit `mode=0|1|2` dasselbe; `/api/status` liefert die Stufe als `hist_fs.mode`
  zusammen mit `hist_fs.ram`/`ram_cap`.
- **Tageswerte** (eine Zeile pro Kalendertag) liegen immer in der kleinen 128-KB-„userdata"-Datenpartition,
  die jedes Board mitbringt — der eine Speicherort, der nie in der Größe verändert oder neu formatiert wird,
  sodass Langzeit-Summen nie in Gefahr sind. Die Aufbewahrung ist keine feste Tagesanzahl: die Kapazität der
  Partition wird bei jedem Schreibvorgang neu fair auf die Anzahl der Reader mit Tageswerten aufgeteilt. Ein
  einzelner Reader bekommt fast die gesamte 128 KB für sich (Zeilen sind ~30 Byte groß, also tausende Tage);
  kommt ein weiterer Reader dazu, schrumpft der Anteil beider automatisch bei ihrem nächsten Schreibvorgang —
  ohne separaten Ausgleichsschritt.
- **Rohdaten** (jede geloggte Messung) nutzen auf den meisten Boards dieselbe 128-KB-Partition, aber auf dem
  **Stock-OBI-C3-Gateway** (Env `obi_gateway_c3`) stattdessen den freien Speicher der jeweils nicht gebooteten
  OTA-App-Partition — bis zu **~1,6 MB**, ein Vielfaches der alten Kapazität, ganz ohne zusätzliche Hardware.
  Das genaue Partitions-Layout mit Byte-Offsets steht in [`PROJECT_NOTES.md`](PROJECT_NOTES.md).
  Dieser Platz wird **unter den Readern geteilt**, genau wie bei den Tageswerten: das Log eines Readers darf
  bis zur Store-Größe geteilt durch die Anzahl der Reader mit Historie wachsen, gedeckelt bei **256 KB** —
  bei einem Reader mit Fünf-Minuten-Intervall rund drei Wochen, und zugleich die Grenze, bis zu der
  `/api/history` das Ganze noch in vertretbarer Zeit an den Browser streamen kann. Keine Stelle hält dabei
  eine ganze Datei im RAM: Lesen, Exportieren und Kompaktieren laufen zeilenweise, die Grenze ist also der
  Speicher und nicht der größte freie Heap-Block des Gateways
  ([#131](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/131)).
  Direkt nach der Umstellung liegt in diesem Slot noch das Stock-Image, das das Cloud-OTA ersetzt hat; ein
  Dateisystem darüber zu formatieren würde die einzige Kopie davon zerstören — auf einem Gerät mit per eFuse
  gesperrtem Bootloader. Die Firmware schaut deshalb nach, was physisch im Slot liegt, lässt ein
  Firmware-Image, das sie nicht selbst geschrieben hat, unangetastet und bleibt bei der 128-KB-Partition,
  bis entweder `/debug` → **Slot für die History freigeben** gedrückt wird oder das erste Self-Update dieses
  Image ohnehin überschreibt ([#100](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/100)). Was bis dahin geloggt wurde, zieht beim Umschalten mit.
- **Ein Rückwärtssprung im Tagesverlauf repariert sich selbst.** Die Tages-Zusammenfassung wird überall
  als chronologische Liste gelesen — die Energie eines Tages ist die Differenz zur Zeile davor. Eine
  einzige Zeile mit einem älteren Datum als ihr Vorgänger erscheint deshalb als leerer Tag **und** kippt
  die ganze Lücke in den Tag danach ([#149](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/149)).
  Ein Gateway, dessen Rohdaten-Log nicht mehr wächst (Verlaufsspeicher auf *nur Tageswerte*, oder ein
  Speicher, der nach einem Firmware-Update leer zurückkam), hat daraus bei jedem Neustart denselben
  monatealten „Tagesabschluss“ geholt und genau so eine Zeile angehängt. Zwei Regeln halten die Datei
  jetzt in Ordnung: ein wiederhergestellter Abschluss zählt nur, wenn er in der Vergangenheit liegt
  **und** neuer ist als alles Gespeicherte, und eine Zeile älter als die neueste wird abgelehnt. Eine
  Datei, die solche Zeilen schon enthält, wird beim nächsten Lesen geradegezogen und beim nächsten
  Tageswechsel sauber zurückgeschrieben — nichts zu löschen. Derselbe Durchgang entfernt Zeilen mit
  einem Datum außerhalb 2025–2100, wie sie eine kaputte Uhr hinterlassen kann.
- **Monats- und Jahres-Tabelle** stehen über den Tages-Diagrammen: Verbrauch, Kosten, Einspeisung und
  Erlös je Kalendermonat und -jahr, und jede Zeile endet mit dem **Zählerstand zum Ende des jeweiligen
  Zeitraums** ([#148](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/148)) — also der Wert, den man dem
  Versorger meldet, keine Differenz. Beide werden aus derselben Tages-Zusammenfassung gruppiert, aus
  der auch die Tages-Diagramme kommen: es wird nichts zusätzlich in den Flash geschrieben, und sie
  reichen genau so weit zurück wie diese. Der gerade laufende Zeitraum ist mit `*` markiert — sein
  Stand ist der bisher letzte, noch kein Monats- bzw. Jahresende.
- Jederzeit als **CSV** exportierbar — Rohdaten oder Tageswerte — über die ⬇-Buttons auf `/history`.
- Ein Reader, der außer Reichweite geraten ist (oder entfernt wurde), bleibt trotzdem erreich- und löschbar:
  die Reader-Auswahl listet auch „offline"-IDs, die nur noch in der gespeicherten Historie existieren, nicht
  mehr in der Live-Funkliste.
- `/debug` hat unter dem Hex-Editor eine **Speicherkarte** — eine Defragmentierungs-artige Übersicht des
  ganzen Chips: welche OTA-Bank aktiv ist, wie viel davon Firmware bzw. History-Daten sind, und wie voll
  jeder History-Bereich gerade ist.

### Ein Firmware-Update überstehen (nur Stock-C3-Gateway)

Ein OTA-Update überschreibt immer die *inaktive* OTA-Partition mit dem neuen Firmware-Image — inklusive
was auch immer an Rohdaten diesen freien Platz gerade nutzte. Um nicht bei jedem einzelnen Update alles zu
verlieren, liegt eine kleine **256-KB-Reserve** ganz am Ende dieser Partition, platziert weit genug hinter
jeder realistischen Firmware-Größe, dass der Flash-Schreibvorgang sie nie erreicht — sie übersteht das
Update also unangetastet, automatisch, ohne jede Sonderbehandlung während des Flashens selbst. Direkt
*bevor* der Flash-Vorgang beginnt, wird der gesamte Hauptspeicher in einem Zug in diese Reserve
gespiegelt, fair aufgeteilt auf die Anzahl der Reader mit Rohdaten (ein einzelner Reader bekommt die
*gesamten* 256 KB; mehrere teilen sie gleichmäßig auf, wobei ungenutzter Anteil kleiner Reader an die
verteilt wird, die mehr brauchen) — es überlebt also so viel der *aktuellen* Daten wie tatsächlich
hineinpasst, statt dass ständig bei jeder Messung eine kleine feste Obergrenze pro Reader synchron
gehalten wird. Beim nächsten Boot wird diese Reserve aus der jetzt *aktiven* Partition zurückgelesen (nur
lesend) und in die neue inaktive Partition kopiert, die daraus dann den großen Hauptspeicher neu befüllt —
die Historie läuft also genau dort weiter, wo sie aufgehört hat. Netto-Effekt: fast der gesamte freie
OTA-Speicher geht in die Alltagskapazität, und nur die neueste Scheibe davon ist *garantiert*, ein Update
zu überstehen — nicht null, aber auch nicht alles.

## Upload-Intervall setzen

Zwei Wege, gleiche Wirkung (der Wert wird im TEA-verschlüsselten Energie-ACK ausgeliefert, auf den der
Reader nach jedem Bericht ohnehin ~300 ms wartet):

- **Web-UI** — Sekunden in eine Reader-Karte eintippen und *Intervall* drücken.
- **MQTT** — die Sekunden als Payload an `‹base›/‹id›/set_interval` publizieren:

  ```bash
  mosquitto_pub -h 192.168.1.91 -u USER -P PASS \
    -t obi/gateway/238d4e/set_interval -m 30
  ```
  `‹base›` ist dein konfiguriertes Basis-Topic (Standard `obi/gateway`), `‹id›` die 6-stellige Hex-Reader-ID.
  Das Gateway loggt `mqtt rx set_interval 238d4e -> 30 s` und wendet es beim nächsten Bericht des Readers an.

**Wie schnell „Live" wirklich ist.** Das Intervall ist eine Untergrenze, kein Versprechen. Gemessen an
einem Zähler mit sekündlichem SML-Push:

| Reader | „Live" (1 s) in der Praxis | Warum |
|---|---|---|
| Legacy v32 (Cloud 1.0.1) | ~3–4 s original, **~1 s** gepatcht | kommt als Intervall 2 an; der Reader pausiert zwischen zwei Zähler-Lesungen ein Intervall → [`../reader_firmware_mod/legacy_v32/`](../reader_firmware_mod/legacy_v32/de/README.md) |
| v57 / v90-Mods | ~10 s (erwartet, hier nicht gemessen) | der Reader sendet nur in einem LoRa-Fenster ~10 s nach dem letzten gehörten Beacon → experimentelle **~1-s**-Variante (an einem Reader verifiziert) [`../reader_firmware_mod/live_v57/`](../reader_firmware_mod/live_v57/de/README.md) |

Bei BTHome zählt auch der empfangende Bluetooth-Proxy: ESPHomes Standard-Scanfenster (passiv, 30 ms von
320 ms) hat im Live-Test 25–45 % der 1-s-Werte verloren; ein LAN-Proxy kann fast durchgehend scannen
(`window: 300ms`).

## MQTT-Anbindung

- **Publish**: jeder Reader wird als JSON an `‹base›/‹id›` publiziert (z. B. `obi/gateway/d70c9a`):
  ```json
  {"id":"d70c9a","uuid":"…","type":"meter","battery_mV":3080,"battery_pct":98,"rssi":-74,
   "infrared":true,"import":83049758,"export":875840,"power":null,
   "softver":57,"hardver":6,"paired":true,"legacy":false,"bootloader":false,"interval":30,"age_s":5}
  ```
- **Batterie**: `battery_mV` ist der Rohwert des Readers; `battery_pct` rechnet ihn linear auf die zwei
  AA-Zellen um (2200 mV leer, 3000 mV voll, begrenzt, `null` solange nie etwas gemeldet wurde). Home
  Assistant bekommt beides: die Spannung und einen **Battery level** mit Device-Class `battery`, den es als
  Batterie des Readers anzeigt ([#137](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/137)).
- **Verfügbarkeit**: ein LWT-Topic `‹base›/status` trägt `online` / `offline` (der Broker sendet `offline`,
  wenn das Gateway wegfällt), sodass Home Assistant die Entities automatisch als *nicht verfügbar* markiert.
- **Verfügbarkeit pro Reader**: zusätzlich bekommt jeder Reader ein retained Topic `‹base›/‹id›/status`. Bleiben
  **4 Meldungen in Folge** aus (gemessen am eigenen Upload-Intervall, min. 2 min, max. 1 h), wird `offline`
  publiziert, beim nächsten Frame wieder `online` — ein Reader mit leerer Batterie oder außer Reichweite steht
  in HA damit als *nicht verfügbar* da, statt auf dem letzten Wert einzufrieren oder einen falschen Wert in die
  Statistik zu schreiben. HA-Entities brauchen **beide** Topics auf `online` (`availability_mode: all`).
- **Reader-Zustand**: ein retained Topic `‹base›/‹id›/health` trägt ein Wort — `ok`, `no_signal`,
  `battery_low` oder `bootloader` — und wird immer dann publiziert, wenn sich dieses Urteil ändert, *nicht*
  nur wenn ein Frame kommt (und genau das hört ja auf, wenn ein Reader stirbt). In Home Assistant kommt das
  als **Status**-Sensor pro Reader an. Dasselbe Wort steht als `status` im JSON des Readers, und die
  Bitmaske dahinter speist das Warnbanner des Dashboards — Web, API und MQTT können sich also nicht
  widersprechen, die Regel steht an einer Stelle (`include/reader_status.h`): still nach fünf verpassten
  Meldungen (min. 15 min, max. 1 h), Batterie schwach beim Low-Power-Flag des Readers oder unter 2,6 V.
  Das ist die langsamere, ruhigere Frage als die Verfügbarkeit oben, die „ist dieser Wert noch aktuell?"
  beantwortet und bei schwacher Funkstrecke auch mal pendelt.
- **Gateway-Übersicht**: das Status-Topic des Gateways trägt `readers_problem` (gebundene Reader mit einem
  Problem) und `readers_missing` (gebunden, überfällig und seit dem Start des Gateways überhaupt nicht
  gehört — ein Reader, dessen Batterie während eines Neustarts leer wurde, hat gar keine eigene Entity
  mehr, die das melden könnte). HA bekommt `readers_problem` als Sensor **Reader problems**; das ist die
  eine Entity, auf die eine Automatisierung gehört.
- **Subscribe**: `‹base›/+/set_interval` (siehe oben).
- **Status** liegt auf `/api/status` (`connected`, `state`, `pub_count`, `last_pub_s`) und wird im
  MQTT-Panel angezeigt.
- **Keepalive** — wie lange die Verbindung still sein darf, unter *Einstellungen → MQTT*. Standard sind
  15 s, der Wert von PubSubClient: das Gateway pingt alle 15 s, ein Broker gibt nach dem 1,5-Fachen auf,
  also nach 22,5 s. Das eigene Status-Topic des Gateways geht ebenfalls alle 15 s raus — ein einziger
  verspäteter oder verlorener Publish reicht damit für einen Rauswurf. Ein höherer Wert (60 s ist bei
  Brokern üblich) übersteht einen schlafenden Funk, einen langen Flash-Schreibvorgang oder einen
  blockierenden HTTPS-Aufruf; dafür fällt eine wirklich tote Verbindung später auf. Der Wert geht im
  CONNECT raus, gilt also ab der nächsten Verbindung ([#146](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/146)).
- **Trotzdem ständig Verbindungsabbrüche?** Unter *Einstellungen → WLAN* gibt es einen Schalter
  **WLAN-Stromsparmodus**. An — Standard, und so macht es auch der Arduino-Core — wacht der Empfänger nur
  zu den DTIM-Beacons des Access Points auf: auf einem Original-C3-Gateway gemessen 69 ms Median-Ping und
  122 ms im 90. Perzentil. Aus bleibt er wach: 10 ms Median, 20 ms bei p90. Manche Access Points verlieren
  gepufferten Verkehr für eine schlafende Station deutlich länger — genau dafür ist der Schalter da. Er
  kostet Ruhestrom und damit etwas Wärme — das Gateway hängt am Netz, es geht also nicht um Akkulaufzeit.
  Während BTHome sendet, teilen sich WLAN und Bluetooth eine Antenne und „aus“ wirkt nur teilweise: der
  Funk schläft dann weiterhin außerhalb seiner WLAN-Zeitscheiben.
- Alle Einstellungen sind in der Web-UI konfigurierbar und im NVS persistiert.

### MQTTS (TLS) — was geprüft wird und wie man es debuggt

Das CA-Feld ist ein **Vertrauensanker**, nichts weiter: das eingefügte PEM geht an mbedTLS als die CA, auf
die das Zertifikat des *Brokers* zurückführen muss (`setCACert`). Das Gateway schickt **kein**
Client-Zertifikat — gegenseitiges TLS ist nicht implementiert. Eine Broker-Logzeile wie

```
OpenSSL Error[0]: error:0A000412:SSL routines::ssl/tls alert bad certificate
Client <unknown> disconnected: Protocol error.
```

bedeutet also: **das Gateway lehnt den Broker ab**, nicht umgekehrt. Der Broker sieht nur das Alert, der
Grund bleibt auf dem ESP32.

Zwei Dinge entscheiden über das Ergebnis:

- **Der eingetragene Name muss im Zertifikat stehen.** mbedTLS vergleicht genau die Zeichenkette aus dem
  Feld *Server* mit den **`dNSName`-SANs** des Zertifikats und fällt nur dann auf den **CN** zurück, wenn das
  Zertifikat überhaupt keine SAN-Erweiterung hat. Ein **`iPAddress`-SAN wird von diesem Build nicht
  berücksichtigt** — wer per IP verbindet, braucht die IP als `dNSName` im Zertifikat (oder gar keine
  SAN-Erweiterung und `CN = <die IP>`). Saubere Variante: einen im LAN auflösbaren Hostnamen verwenden und
  genau den in den SAN schreiben.
- **Die Kette muss vollständig sein.** Ist das Broker-Zertifikat von einem Intermediate signiert, muss der
  Broker dieses Intermediate mitsenden (mosquitto: Leaf + Intermediate zusammen in `certfile`); nur das Root
  einzufügen genügt nicht.

Gültigkeitsdaten sind ein eigenes Thema: ESP-IDF baut mbedTLS **ohne** `MBEDTLS_HAVE_TIME_DATE`, damit sind
`notBefore`/`notAfter` **nicht** Teil der Prüfung — ein abgelaufenes Broker-Zertifikat wird akzeptiert.

**Debuggen:** *Einstellungen → MQTT → TLS prüfen* (`POST /api/mqtt/tlsdiag`). Der Handshake wird mit
abgeschalteter Prüfung wiederholt, dadurch lässt sich die Kette zeigen, die der Broker wirklich sendet —
Subject, Aussteller, Gültigkeit, SANs — und danach wird genau diese Kette von Hand gegen die CA geprüft und
der dekodierte Grund ausgegeben:

```
192.168.1.152:8883 — TLS-Handshake ok
#1 CN=obi-broker.local
   ausgestellt von: CN=My home CA
   gültig: 2026-11-11 08:39:10 UTC … 2026-12-13 08:39:10 UTC
   SAN: obi-broker.local
Prüfung fehlgeschlagen:
   ! The certificate Common Name (CN) does not match with the expected CN
```

Dabei werden die aktuell eingetippten Werte für Server/Port/CA verwendet, ein Zertifikat lässt sich also vor
dem Speichern testen. Die Ausgabe unterscheidet außerdem *da hört niemand zu* von *TLS kam nicht zustande*
(z. B. MQTTS aktiviert gegen einen Klartext-Port) von *das Zertifikat prüft nicht durch*. Die Datumsprüfung
in dieser Ausgabe macht die Seite selbst, nicht mbedTLS — ein abgelaufenes Zertifikat wird dort markiert.

Der letzte fehlgeschlagene Verbindungsversuch wird ebenfalls gemerkt: `/api/status` liefert ihn als
`mqtt.last_err` (Status von PubSubClient plus den mbedTLS-Fehler dahinter, z. B. `connect failed | TLS -9984:
X509 - Certificate verification failed`), die Einstellungsseite zeigt ihn neben dem MQTT-Status.

### Home-Assistant-Auto-Discovery

Das Gateway publiziert zusätzlich **retained MQTT-Discovery-Configs** unter dem Präfix `homeassistant/…/config`,
sodass jeder Reader **automatisch** als Home-Assistant-Gerät erscheint — ganz ohne manuelles YAML. Der State
bleibt die eine JSON oben; jede Discovery-Entity zeigt nur mit einem `value_template` auf eines ihrer Felder.

- **Präfix ist fest** auf `homeassistant/` und **unabhängig vom Basis-Topic** — lass das Basis-Topic auf dem
  Standard (`obi/gateway`); setze es **nicht** auf `homeassistant/…`.
- Pro Reader angelegte Entities (gruppiert unter einem Gerät *„OBI meter ‹id›"*):
  - **Sensoren**: Import, Export (energy, **Wh**, `total_increasing`), Power (W); dazu als Diagnose Batterie (V),
    RSSI (dBm), Last seen (s), UUID, Type, Firmware und Hardware (getrennt, z. B. FW 57 / HW 6).
  - **Import T1 (1.8.1), Import T2 (1.8.2)** (energy, **Wh**, `total_increasing`) — die zählereigenen
    Tarifregister, nur bei einem Reader mit `reader_modded_89mock_v90_TARIFF.bin` an einem Zweitarifzähler —
    das Reader-Image muss ebenfalls geflasht werden (siehe [Reader-Firmware-OTA über LoRa](#reader-firmware-ota-über-lora)
    und „Verwendung" in [reader_firmware_mod](../reader_firmware_mod/de/README.md#verwendung)). Werden angelegt, sobald das erste
    gültige Wertepaar ankommt; außerdem im MQTT-State und in `/api/readers` als `import_t1` / `import_t2`
    (sonst `null`).
  - **Binärsensoren** (Diagnose): Optical sensor, Paired, Legacy protocol, Bootloader mode.
  - **Number — Upload interval**: schreibt Sekunden auf `‹base›/‹id›/set_interval`, sodass du das Intervall
    direkt aus Home Assistant ändern kannst (1–65535 s).
- Das Gateway selbst erscheint als eigenes Gerät *„OBI Gateway ‹gwid›"* (Diagnose, Restart-Button, …) und hat
  eine **Update-Entität „Firmware update"**: HA zeigt *installierte* und *neueste* Release-Version sowie einen
  **Installieren**-Button, der das neueste GitHub-Release für dieses Board zieht — derselbe Weg wie
  **Einstellungen → Firmware** (inkl. des dort eingestellten Repos, z. B. eines Forks). Das neueste Release
  wird eine Minute nach dem MQTT-Connect und danach im Auto-Update-Intervall (Standard 24 h) abgefragt — nur
  nachgeschaut, installiert wird erst nach Klick auf Installieren (oder mit aktiviertem Auto-Update). Der
  Status liegt retained auf `‹base›/gateway/‹gwid›/update`, Installieren publiziert `install` auf
  `‹base›/gateway/‹gwid›/update/install`. Während des Downloads ist MQTT pausiert, HA zeigt das Update daher
  als laufend (ohne %), bis das Gateway mit der neuen Version zurück ist.
- **Ein Topic pro Wert, wenn gewünscht** (*Einstellungen → MQTT → Format der Messwerte*): **JSON**
  (Standard, ein Dokument je Reader auf `‹base›/‹id›` — das liest die Home-Assistant-Discovery),
  **Einzel-Topics** oder **beides**. Einzel-Topics legen jeden Messwert auf ein eigenes Topic mit reiner
  Zahl, damit ioBroker, InfluxDB oder Grafana numerische Datenpunkte bekommen, ohne dass vorher ein Skript
  das JSON zerlegt ([#143](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/143)):
  ```text
  ‹base›/‹id›/import 835045   export 44035   power 155   power_calc 174   import_t1   import_t2
            battery_mV 3200   battery_pct 100   rssi -67   snr 12.5   infrared 1
            today_wh 2452   today_exp_wh 0   today_cost 0.760   today_earn 0.000
            tariff_zone flat   tariff_rate_cent 31.00   day_wh/night_wh bzw. ht_wh/st_wh/nt_wh
  ```
  Booleans gehen als `1`/`0` raus, und **ein Wert, den das Gateway nicht hat, wird weggelassen und nie als
  `0` gesendet** — ein Zähler ohne Einspeisung, ein Reader ohne gemeldete Batterie oder die Tarifregister
  eines Readers, der keine hat, haben schlicht kein Topic. Jeder Wert ist **retained**, damit ein Abonnent,
  der zwischen zwei Reader-Meldungen dazukommt, sofort den letzten Stand hat; pro Reader-Meldung geht ein
  Satz raus, die Rate folgt also dem Upload-Intervall des Readers. `‹base›/‹id›/status` (Verfügbarkeit) und
  `‹base›/‹id›/health` (das Urteil über den Reader) behalten ihre Bedeutung und werden nicht angefasst. Die
  Metadaten — Typ, Firmware- und Hardware-Version, UUID, Notiz, Kopplungs-Flags — bleiben im JSON-Dokument.
- **Home-Assistant-Discovery lässt sich abschalten** (*Einstellungen → MQTT*), für Installationen ohne HA.
  Beim Abschalten werden die angelegten Entities **entfernt** (leere retained Configs), statt sie ohne Daten
  stehen zu lassen; beim Wiedereinschalten wird alles neu angemeldet. Mit dem Format *Einzel-Topics* wird sie
  ebenfalls übersprungen, denn Discovery beschreibt Entities, die das JSON-Topic lesen. Auch beim Löschen
  eines Readers verschwinden jetzt wirklich alle seine Entities — die Löschliste war still ein Dutzend
  Entities hinter der Anmeldeliste zurückgeblieben, ein paar blieben also als Karteileichen in HA.
- **Kommando-Topics reagieren nur auf ihre exakte Payload — und nie auf eine Wiederholung.** Der
  Restart-Button publiziert `reboot` auf `‹base›/gateway/‹gwid›/reboot`, Installieren publiziert `install`;
  alles andere auf diesen Topics (leere Payload, `0`, `false`, `null`) wird protokolliert und ignoriert. Ein
  Kommando in den ersten 5 Sekunden nach dem Subscribe wird ebenfalls ignoriert und, falls es retained war,
  vom Topic gelöscht: Broker spielen beim Verbinden gespeicherte Werte erneut aus (ioBroker: *„Eigene States
  beim Verbinden publizieren"*), und ein so wiederholtes `reboot` hat das Gateway in eine Neustart-Schleife
  geschickt ([#142](https://github.com/atc1441/OBI_Energy_Tracker_Local_Cloud/issues/142)). Der Knopf in Home
  Assistant funktioniert unverändert — er sendet genau diese Payload, nur eben nicht in diesem Zeitfenster.
- **Warum das Gateway zuletzt gestartet ist**, steht in `/api/status` als `last_reboot` und in der Fußzeile
  des Dashboards neben der Laufzeit: Neustarts, die diese Firmware selbst auslöst, nennen ihren Grund
  (*„reboot command over MQTT"*, *„restart pressed in the dashboard"*, *„firmware update from GitHub"*, …),
  sonst wird der Reset-Grund des Chips gemeldet (*„crash (panic)"*, *„watchdog"*, *„brownout (power
  supply)"*, *„power-on"*) — ein unerwarteter Neustart ist damit von einem befohlenen zu unterscheiden.
- Discovery wird nach jedem MQTT-(Neu-)Connect und beim ersten Melden eines neuen Readers automatisch (neu)
  gesendet. Im MQTT-Panel gibt es neben *Speichern* zusätzlich einen **„Discovery senden"**-Button, um alle
  Configs auf Knopfdruck zu pushen.
- Bezug/Einspeisung werden als rohe **Wh** gemeldet (`total_increasing`), passend zur nativen Einheit des
  Zählers — bei Bedarf in HA durch 1000 teilen für kWh. Null-/„n/a"-Werte sind abgesichert, damit ein
  fehlender Wert nie eine falsche `0` pusht.

## EcoFlow STREAM als Abnehmer — EcoTracker-Emulation <a id="ecoflow-stream-de"></a>

Ein EcoFlow **STREAM (Ultra / Ultra X / AC Pro)** braucht für seine Nulleinspeisungs-/Eigenverbrauchs-Regelung
ein Messgerät am Netzanschlusspunkt. Sitzt dein OBI-Reader ohnehin auf diesem Zähler, kann das Gateway dieses
Messgerät für den STREAM **sein** — ohne weitere Hardware und ohne Cloud auf beiden Seiten:

- Einstellungen → **EcoFlow STREAM (EcoTracker-Emulation)** → aktivieren, Reader wählen (oder auf *Automatisch*
  lassen). Hat der Reader noch keinen Messwert (frische Einrichtung), vorher **Kopplungsmodus** drücken —
  siehe unten.
- In der EcoFlow-App: STREAM → **externes Strommessgerät** hinzufügen → Typ **„ECOTRACKER IR"**. Handy, Gateway
  und STREAM müssen beim Koppeln im selben Netz/Broadcast-Bereich sein (mDNS). Die App fragt **keine** IP ab —
  die Erkennung läuft ausschließlich über mDNS, und genau das kündigt die Emulation an.
- Nach der Übernahme fragt der STREAM selbst etwa sekündlich `GET /v1/json` am Gateway ab, direkt von seinem
  eigenen ESP32 — die Messwerte verlassen das LAN nie.

Warum EcoTracker und nicht die offiziell beworbene Shelly 3EM? EcoFlow liest eine Shelly über die
**Shelly-Cloud** (proprietärer, verschlüsselter Uplink, nicht emulierbar) — eine virtuelle Shelly wird zwar
gefunden und hinzugefügt, hängt dann aber für immer bei „Verbindung ausstehend". Der EcoTracker-Pfad ist
**bewusst lokal**: aktuelle EcoFlow-Firmware koppelt ihn ausschließlich über mDNS. Die Emulation folgt
everHomes veröffentlichter Local API (`power` in W, positiv = Bezug; `energyCounter*` in Wh, monoton — exakt
die Einheiten, die der Reader ohnehin liefert, es wird also nichts umgerechnet oder geraten).

Hinweise:

- `GET /v1/json` wird auch bei gesetztem Dashboard-Passwort **ohne Login** ausgeliefert — der Mikrocontroller
  des STREAM kann sich nicht anmelden. Sichtbar sind nur die W/Wh-Werte des einen Readers; solange die
  Funktion aus ist (Standard), antwortet der Pfad mit 404. Wer den Zugriff trotzdem einschränken will, kann in
  der Einstellungs-Karte eine optionale **Client-Allowlist** hinterlegen — IPv4-Adressen und/oder CIDR-Bereiche,
  kommagetrennt (z. B. die IP des STREAM); alle anderen erhalten **403**. Dem STREAM vorher im Router eine feste
  Adresse geben, sonst sperrt ihn ein DHCP-Wechsel aus.
- Die Felder `powerPhase1..3` im Payload sind das, was der STREAM pro Phase anzeigt; in der Einstellungs-Karte
  lässt sich der Messwert auf L1 (Standard), L2 oder L3 legen. Die Gesamtleistung `power`, auf die er regelt,
  bleibt davon unberührt.
- Ein Reader meldet im Minuten-Intervall, der STREAM fragt sekündlich — das passt: das Feld `agePower` im
  Payload trägt das Alter des Messwerts. Ist ein Wert älter als die einstellbare Grenze (Standard 300 s),
  antwortet das Gateway mit **503** statt mit einem veralteten Wert, damit der STREAM nie gegen Fiktion
  regelt. Für eine flottere Regelung das Upload-Intervall des Readers senken und den Reader per USB versorgen
  (die optische Ablesung muss aktiv sein — Reader-Taste kurz drücken, sodass `infrared` auf 1 steht).
- **Kopplungsmodus**: die EcoFlow-App lehnt das Messgerät bei jedem Fehler während der Übernahme ab — die
  Kopplung scheitert also, solange das Gateway keinen brauchbaren Messwert hat (frische Einrichtung, veralteter
  Zähler). Der Button **Kopplungsmodus** in der Einstellungs-Karte öffnet ein 15-Minuten-Fenster, in dem
  `/v1/json` statt eines Fehlers einen neutralen **Null-Payload** liefert — echte Messwerte haben weiterhin
  Vorrang. Der Modus beendet sich nach 15 Minuten selbst (oder per Button, oder beim Neustart), ein vergessener
  Schalter kann den STREAM also nie dauerhaft gegen Fiktion regeln lassen.
- Der Messgerät-Status-Punkt in der App ist ein „wird aktiv genutzt"-Indikator, keine Erreichbarkeits-Prüfung —
  Erfolg an der Statuszeile **„wird abgefragt"** in der Einstellungs-Karte ablesen, nicht an der App.
- Die emulierte Identität (Seriennummer + MAC unter everHomes OUI `B4:3A:45`) wird einmal erzeugt und
  persistiert, die Kopplung übersteht also Neustarts und Firmware-Updates. Die publizierten Zählerstände
  bleiben auch über einen Reader-Wechsel hinweg monoton, weil ein Abnehmer einen rückwärts laufenden Zähler
  ablehnen kann.

## Reader-Firmware-OTA über LoRa

Reader-`.bin` auswählen, **Firmware flashen** drücken, Warnung bestätigen. Das Gateway kündigt die neue
Version im Energie-ACK an; nach drei ACKs startet der Reader in seinen **Bootloader** und zieht das Image
blockweise, das das Gateway ausliefert. Der Reader validiert das Image (CRC) **vor** dem Schreiben — eine
kaputte Datei wird abgelehnt, nicht gebrickt.

Drei Pull-Protokolle sind implementiert und verifiziert — das Gateway antwortet auf das, was der Reader nutzt:

| Reader-Anfrage | Gateway-Antwort | Block-Layout |
|---|---|---|
| cmd 33 (neuer) | cmd 34 | `[type][offset:4][ver][64 B][crc16]` (CRC nach Block) |
| cmd 21 (Bootloader) | cmd 53 | `[offset:4][f1][crc16][64 B]` (CRC vor Block) |
| cmd 20 | cmd 52 | `[offset:4][ver][64 B]` (kein CRC) |

Ein Reader, der **bereits im Bootloader festhängt** (bettelt mit cmd 20/21/33), wird automatisch erkannt:
er erscheint im Dashboard im Bootloader-Modus, sodass du ein Image scharfschalten und ihn retten kannst.
Live verifiziert — ein Reader, der nicht mehr startete, wurde auf eine funktionierende Version gezogen und
kam wieder online. Reader-Images müssen von einem eigenen Gerät stammen; siehe [`../firmware/`](../firmware/).

## Architektur & Quelldateien

Die Firmware ist so aufgeteilt, dass sich Funk-Statemachine und Netzwerk-Stack nie gegenseitig blockieren.

| Datei | Aufgabe |
|---|---|
| [`src/main.cpp`](src/main.cpp) | LoRa-Statemachine: RX-Dispatch, Beacon/Scan/Bind-TX, ECDH, Energie-Dekodierung + ACK, OTA-Auslieferung |
| [`include/obi_proto.h`](include/obi_proto.h) | Frame-Bau/-Parse, `obi_crc16` (MODBUS-Split-Table), `obi_xor`, TEA-ECB Ver-/Entschlüsseln (Little-Endian-Words) |
| [`include/obi_ecdh.h`](include/obi_ecdh.h) · [`src/obi_ecdh.cpp`](src/obi_ecdh.cpp) | mbedTLS secp256r1 Schlüsselpaar + Shared Secret (TEA-Schlüssel = erste 16 Byte von Shared X) |
| [`include/reader.h`](include/reader.h) | Gemeinsamer `Reader`-Zustand (Identität, Schlüssel, Telemetrie, Intervall, Bootloader-Flag) + die Web↔LoRa-API |
| [`include/gateway_web.h`](include/gateway_web.h) · [`src/gateway_web.cpp`](src/gateway_web.cpp) | WiFiManager-Portal, HTTP-Dashboard, REST-API, MQTT-Client (Publish + Command-RX) — auf Core 0 gepinnt |
| [`include/board_config.h`](include/board_config.h) | Pin-Presets je Board |
| [`platformio.ini`](platformio.ini) | Build-Envs + Bibliotheken (RadioLib, WiFiManager, PubSubClient) |

**Wichtige Funktionen in `main.cpp`:** `sendBeacon` (cmd 15), `sendScan` (36), `sendBind` (59),
`sendEcdhReply` (32), `sendEnergyAck` (38/40, TEA-verschlüsselt, trägt Intervall + Version), `serveOtaRequest`
(cmd 33→34), `serveOtaLegacy` (cmd 20/21→52/53), `handleRx` (der Command-Dispatch) sowie die
`gw_ota_*`- / `gw_request_interval`-Brücke, die die Web-UI aufruft.

**Wie die Kopplung läuft** (alles automatisch): der Reader ist passiv und wartet auf das Gateway. Er
akzeptiert unser 1-Hz-Beacon (prüft nur die Gateway-ID), meldet sich an (cmd 17/35) oder verbindet neu
(cmd 18/58); wir scan-acken + binden (cmd 59); der Reader führt einen gegenseitigen **ECDH-P-256**-Tausch
durch (cmd 32) und verschlüsselt ab dann seine Energie-Payloads per TEA mit dem abgeleiteten Schlüssel.
Der Legacy-**v32**-Reader (Cloud-Firmware „1.0.1") macht **dasselbe** ECDH + TEA-ECB — er *verlangt* seine
ACKs sogar TEA-verschlüsselt (reversed aus seinem `sub_B7A0`-Handler) — nur mit den älteren Command-Nummern
(cmd 24/25 Energie → 56/57 ACKs) und dem Legacy-Energie-Layout. Er ist **nicht** XOR-only. Hersteller-Bridge
ausschalten — der Rest passiert von selbst, kein Werksreset nötig.

## Hinweise & Grenzen

- **Reader-Taste:** ein *kurzer* Druck aktiviert die Infrarot-/optische Lesung (Werte fließen, `infrared`
  springt auf 1); ein **~10-sekündiges** Halten setzt den Reader zurück / koppelt ihn neu.
- Smart-Steckdosen (Typ `0x11`, cmd 41/43) sind im Protokoll identifiziert, hier aber nicht dekodiert — das
  Dashboard zielt auf Zähler-Reader.
- OTA ist auf der analysierten Firmware unsigniert (nur Integritäts-CRC), was eigene Reader-Firmware erst
  möglich macht; am eigenen Gerät gegenprüfen, Firmware kann sich ändern.

## Referenz

- LoRa-Frame + Kommandos: [`../03-reverse-engineering/lora-protocol.md`](../03-reverse-engineering/lora-protocol.md)
- Passiv mitlesen (Sniffer): [`../05-lora-direct-868mhz/`](../05-lora-direct-868mhz/)
- Reader = BAT32G135, OBIS / IEC-62056: [`../02-hardware/`](../02-hardware/)
- Reader-Firmware in IDA (eigener Dump): [`../firmware/`](../firmware/)
