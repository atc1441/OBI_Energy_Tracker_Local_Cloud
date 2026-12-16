# reader_sdk — a C-hook framework for the BAT32G135 reader firmware

> ➡️ **Deutsche Version: [de/README.md](de/README.md)**

Goal: instead of hand-translating every change to the (closed-source) vendor
firmware into Thumb-1 opcodes, write the hook code in C, compile it with a
real `arm-none-eabi-gcc` (Cortex-M0+/ARMv6-M, Thumb-1, no FPU), and splice the
result into the firmware.

## Folder layout

- `legacy_v32/` — separate patch for the **legacy v32 reader** (cloud "1.0.1"): reads every
  meter telegram in live mode (~1 s instead of 3–4 s). Bring your own v32 image; see
  [legacy_v32/README.md](legacy_v32/README.md).
- `live_v57/` — **experimental** live variants (verified on one reader) of the v57/v90 images (~1 s instead
  of ~10 s); see [live_v57/README.md](live_v57/README.md).
- `reader_stock_v57.bin` — unmodified original firmware (the source
  `splice.py`/`splice_DWSB20_2TH.py`/`splice_EMHeHZP.py` patch).
- `reader_modded_89mock_v90.bin` — finished result: just the int24 fix
  (SML TL=0x54), IDA-verified. This is the file to flash for meters that
  only needed the int24 fix (power showing "n/a").
- `reader_modded_89mock_v90_DWSB20_2TH.bin` — the DWSB20.2TH negative-power
  fix (see below), built by
  `./build.sh DWSB20_2TH && python splice_DWSB20_2TH.py`. Flash this
  instead of the plain variant for meters whose negative/feed-in power
  reads as a large bogus positive number instead of negative.
  Live-verified on real hardware across sustained periods in both
  directions and across real import↔export transitions (see "Live
  verification" below).
- `reader_modded_89mock_v90_EMHeHZP.bin` — the EMH eHZ-P Integer8
  sign-extension fix (see below), built by
  `./build.sh EMHeHZP && python splice_EMHeHZP.py`. Flash this instead of
  the plain variant for an EMH eHZ-P (or any meter) whose small feed-in
  power values (roughly -1 W to -128 W) read as large bogus positive
  values (+255 W down to +128 W) instead of negative. Byte-level verified
  only (see below) — not yet live-tested against a real Integer8-encoding
  meter.
- `reader_modded_89mock_v90_TARIFF.bin` — the int24/Int16 fixes plus the
  **tariff registers 1.8.1/1.8.2** (see "Tariff registers" below), built by
  `./build.sh TARIFF && python splice_TARIFF.py`. Flash this instead of the
  plain variant on a **two-tariff meter** (HT/NT, e.g. DZG DWS76xx.2T) if
  you want the meter's own 1.8.1/1.8.2 next to the 1.8.0 total: the gateway
  (v1.2.93 or newer) then shows them as Import T1/T2. Updating the gateway
  alone is not enough — the stock and plain readers never send these
  registers. It does not include the DWSB20.2TH or EMH eHZ-P fixes; the
  variants cannot be combined. Live-verified on a DZG DWS7612.2T.
  `reader_modded_89mock_v90_TARIFF_sf9.bin` is the same plus SF9. See
  "Using it" in the tariff section below.
- `reader_modded_89mock_v90_sf9.bin` / `reader_modded_89mock_v90_DWSB20_2TH_sf9.bin` /
  `reader_modded_89mock_v90_EMHeHZP_sf9.bin` — the three builds above, each plus the
  LoRa SF7→SF9 patch (see "LoRa SF9 option" below). **Opt-in, unsupported, shortens reader
  battery life** — only flash these if you specifically need the extra range and understand the tradeoff.

  **Naming/versioning is deliberate, and identical across all
  release files, including future ones**: each firmware's OWN reported
  softver is 89, but the RELEASE is named/tagged "v90" — a permanent
  "mock version" mismatch, not a leftover dev artifact, and NOT something
  that bumps when a new per-meter variant is added. The gateway's web UI
  parses the OTA target version to advertise from the uploaded filename
  (`/v(\d+)/`, first match — here "v90"), and only treats an advertised
  version as a no-op if it equals the reader's own currently-reported
  softver (or 0). Since 90 can never equal any of these files' own
  reported 89, any release file can be re-uploaded/reflashed any number
  of times — e.g. to force a reader back onto a known-good build, or to
  switch a reader from one variant to another — without ever hitting the
  "already this version, skipping" OTA no-op a same-numbered file would.
  Per-variant fixes are told apart by which named `.bin` you flash, not
  by a version number — this pair only needs to change if the SHARED
  hooks (`entry_int24`, `entry_sxth16_fix`) themselves change, not when a
  new meter-specific variant is added. If you build a further local
  iteration of any variant with `splice.py`/`splice_DWSB20_2TH.py`/
  `splice_EMHeHZP.py`, keep both numbers matched to what's actually being
  tested (see the comment above each script's softver patch) — the
  89/"v90" mismatch is only for the pinned release builds.
- `hooks.c`, `entry.S`, `link.ld`, `vendor.h`, `build.sh`, `splice.py`,
  `splice_DWSB20_2TH.py`, `splice_EMHeHZP.py` — shared source and
  build scripts. `hooks.c`/`entry.S` have the DWSB20.2TH fix guarded
  behind `#ifdef FIX_NEGATIVE_POWER` (defined by `./build.sh DWSB20_2TH`)
  and the EMH eHZ-P fix guarded behind `#ifdef FIX_INT8_SIGN` (defined by
  `./build.sh EMHeHZP`); `./build.sh` (no argument) builds the plain
  int24 + SML-Int16-sign-fix variant that `splice.py` starts from. All
  variants read the SAME `hooks.c`/`entry.S`, so a change to shared logic
  (int24 decode, the Int16 sign fix) only needs to be made once and
  propagates to every variant on the next build. These are the durable,
  repeatable release process going forward — run `./build.sh && python
  splice.py`, `./build.sh DWSB20_2TH && python splice_DWSB20_2TH.py`, and
  `./build.sh EMHeHZP && python splice_EMHeHZP.py` whenever
  `hooks.c`/`entry.S` changes. A genuinely per-meter fix (confirmed/
  reported on only one meter model, like the two above) gets its own
  `#ifdef` and its own `splice_<Variant>.py` instead of joining the
  unconditional/shared hooks — see "Adding a new hook" below.
- `fix_negative_power.py` — standalone patch script for an early,
  abandoned approach (SML Int8/Int16 dispatch-table retargeting). Kept
  only for the historical record — confirmed NOT the bug the DWSB20.2TH
  actually hits (its *analysis* of the Int8/Int16 cases was later
  confirmed correct, just not for that meter — see the Int16 and Int8
  sign-extension fixes below; the retargeting *approach* itself stays
  abandoned).
- `build/` — ONLY compiled intermediate files: `hooks.*` (plain variant),
  `hooks_DWSB20_2TH.*` (DWSB20.2TH variant), and `hooks_EMHeHZP.*` (EMH
  eHZ-P variant) and `hooks_TARIFF.*` (tariff-register variant), kept side by side so building one doesn't clobber
  another. `build.sh` creates the folder itself if needed.

## Building blocks

- `hooks.c`       — the actual hook functions (plain C, AAPCS, normal
                    prologues/epilogues — the compiler handles those).
- `entry.S`        — tiny glue trampolines (hand-written asm, a few lines
                    per hook). These adapt the specific vendor call site's
                    register convention (e.g. "R4 = output pointer, R0 =
                    return value, ends with `pop {r3-r7,pc}`") and then do
                    a normal `bl` into the C function. A new hook only
                    needs a few lines here.
- `link.ld`        — linker script that places the code at a fixed address
                    in the free flash space right after the firmware image
                    (currently: reader_meter_v57.bin, 44552 B -> base
                    0x4000 + 44552 = 0xEE08).
- `build.sh`       — compiles+links to `hooks.elf`, extracts `hooks.bin`
                    (raw machine code) and `hooks.map`/`hooks.sym` (symbol
                    addresses for splice.py). Pass `DWSB20_2TH` as the first
                    argument to additionally build the DWSB20.2TH fix
                    (`-DFIX_NEGATIVE_POWER`) into `hooks_DWSB20_2TH.*`, or
                    `EMHeHZP` to build the EMH eHZ-P Int8 sign fix
                    (`-DFIX_INT8_SIGN`) into `hooks_EMHeHZP.*`, instead.
- `splice.py` / `splice_DWSB20_2TH.py` / `splice_EMHeHZP.py` — append the
                    matching `hooks*.bin` to the firmware image and patch
                    the call sites (BL encoding computed programmatically)
                    to jump into the entry points from `entry.S`. Each
                    also bumps the embedded softver bytes — **always to a
                    fresh, never-before-used value** when iterating: the
                    reader-OTA path silently skips re-flashing when the
                    embedded/advertised softver matches one already tried,
                    which otherwise looks exactly like "the fix doesn't
                    work" against genuinely stale code. (This iterate-
                    with-a-fresh-value advice is for local testing only —
                    the pinned 89/"v90" release pair itself does not bump
                    per variant, see above.)

## Adding a new hook

1. Write the function in `hooks.c` (plain C, no libc other than what
   `vendor.h` declares). Freestanding `-nostdlib` build — no soft-division
   runtime is linked, so avoid `%`/`/` on non-power-of-2 values. Pure-ALU
   fixes small enough to write directly in asm (like the Int16/Int8 sign
   fixes) can skip `hooks.c` entirely and live only in `entry.S`.
2. If the call site doesn't use plain AAPCS (e.g. a vendor-specific
   register convention): add a small trampoline stub in `entry.S` that
   moves the registers into AAPCS arguments (R0,R1,R2,R3), `bl`s into the
   C function, then performs whatever return sequence the call site
   expects (e.g. `pop {r3-r7,pc}`). If the fix is general (confirmed or
   clearly applicable across meter models, like the int24/Int16 decoder
   fixes), leave it unconditional so it's built into every variant. If
   it's only been reported/confirmed on ONE specific meter model (like
   the DWSB20.2TH negative-power fix or the EMH eHZ-P Int8 fix), give it
   its own `#ifdef FIX_<NAME>` guard in `entry.S` (and `hooks.c` if it
   needs a C hook) instead of joining the unconditional hooks, and
   `KEEP()` its section in `link.ld` so `--gc-sections` doesn't drop it —
   this keeps a fix that's only confirmed for one meter out of every
   other reader's build until it's seen elsewhere too.
3. Add a variant to `build.sh` (`elif [ "$VARIANT" = "..." ]`) defining
   your new `-DFIX_<NAME>` and its own `build/hooks_<Variant>.*` output,
   if this is a new per-meter variant rather than a shared/unconditional
   fix.
4. Add the call-site address + the entry.S symbol name to `HOOKS = [...]`
   in the matching `splice*.py` (a new `splice_<Variant>.py`, copied from
   `splice_EMHeHZP.py` as the simplest template, for a new per-meter
   variant; the plain `splice.py`, plus every other variant's script, for
   a shared/unconditional fix).
5. `./build.sh [<Variant>] && python splice.py|splice_DWSB20_2TH.py|splice_EMHeHZP.py|...`
   — produces a new, patched `.bin`. Bump the softver patch byte to a
   fresh value first while iterating locally (see above) — but keep the
   pinned release build's softver/filename pair at 89/"v90" once you're
   done, unless the SHARED hooks themselves changed.
6. **Always** cross-check with IDA (`idalib_open` + `disasm`) before
   flashing — splicing itself only validates byte encoding, not semantics.
   Direct Python byte-reads of the flashed `.bin` are a reliable fallback
   when IDA's headless session gets flaky.

## SML Integer16 sign-extension fix (`entry_sxth16_fix`)

Applies to **every** variant unconditionally (built into `hooks.bin` itself,
not gated behind `FIX_NEGATIVE_POWER`) — this is a general firmware defect
in the vendor's own SML value decoder, not a workaround for any one meter's
encoding quirk.

`sub_C0A4` (the low-level SML TL-byte value dispatch) has a case for
Integer16 (`TL=0x53`) that reads the two value bytes and computes the
result as `(byte0<<8)+byte1` — a plain **zero**-extend into the wider
register used for the rest of the pipeline, with no sign-extension step.
The adjacent, near-identical case for `TL=0x63` does the same byte read but
follows it with an `SXTH R0,R0` (sign-extend halfword) before computing the
sign for the high dword — the 0x53 case is simply missing that one
instruction. Traced all the way through the downstream conversion chain
(`sub_9ED8` → `sub_C41C`/`sub_46D4`/`sub_4504`/`sub_475C`, scaler and
sign/magnitude handling) and confirmed nothing later recovers the correct
sign — `sub_46D4` derives the sign purely from the high dword sub_C0A4
handed it, which is always 0 for this case. The result: a raw Integer16
value like `0xFE5F` (-417 decimal, itself perfectly correctly encoded on
the wire) is reported as **+65119**, not -417 — the value's bit pattern is
reinterpreted as unsigned, not merely sign-flipped.

This can affect ANY SML field using plain Integer16 that carries a
negative value — most relevantly, a meter's power (16.7.0) reading during
feed-in, if that meter (unlike DWSB20.2TH, which uses a wider, 24-bit
field with its own separate encoding bug — see below) encodes power as a
correctly-signed Integer16 that this reader then fails to decode as
signed.

**Fix**: `entry_sxth16_fix` (`entry.S`) replaces the 4-byte
`asrs r1,r0,#0x1f ; str r1,[r4,#4]` at `0xC110` (inside `sub_C0A4`'s 0x53
case) with a `BL` into a small trampoline that does the missing
`sxth r0,r0` first, then redoes the sign computation and the store the
original instructions performed, then returns via `bx lr` (not `pop`,
since this isn't a jump-table-slot replacement — it's a straight-line
mid-function patch that must resume the untouched code right after it,
which handles the low-dword store and the branch to the shared switch
epilogue). No C hook needed — the fix is pure ALU, small enough to write
directly in `entry.S`.

**Confidence**: high for the decode-level analysis (byte-exact trace of
both the buggy and the sibling-correct case, confirmed via direct
`get_bytes` reads, not summarized from memory) and for the patch-site
safety (confirmed via `xrefs_to` that nothing branches into the middle of
the 4 replaced bytes; confirmed R0/R1 are dead after this case in the
shared epilogue at `loc_C26C`, so free to clobber; confirmed LR is treated
as pure scratch mid-function in `sub_C0A4`, never read as a live register
between entry and the function's real exits, so the trampoline's own `bl`
is safe without a push/pop). **Live-verified** on real hardware: flashed a
build containing this hook onto the DWSB20.2TH test reader and confirmed
normal decode continued working correctly across a full negative↔positive
transition — this doesn't exercise the SPECIFIC Integer16 negative-value
path (DWSB20.2TH uses Integer24, not Integer16, for power), but it does
confirm the hook itself doesn't destabilize `sub_C0A4` or the surrounding
dispatch for a reader actively decoding real telegrams.

## DWSB20.2TH negative-power fix

Confirmed byte-for-byte with a real `meter_sniffer` capture of OBIS
1-0:16.7.0 (power): the meter's own SML encoder fails to sign-extend a
negative value into the 24-bit field (SML `Integer24`, TL=0x54) when the
correct top byte would be exactly `0xFF` — it sends `0x00` there instead.
Captured example: raw value bytes `00 EF 4E` decode to +612.62 W, but
`FF EF 4E` (-42.74 W) was the physically correct reading for that same
moment. At this meter's scaler (-2, confirmed from the same capture),
that's a fixed **+655.36 W** (2^16 raw units) offset — this is the same
bug class documented in a public report on this same DWSB20.2TH model
([mikrocontroller.net thread](https://www.mikrocontroller.net/topic/564786)),
where the community's own workaround uses the exact same three correction
brackets (2.56 / 655.36 / 167772.16 W) this fix's single 655.36 W
correction is the first of.

The bug is on the wire before the reader ever decodes it — no amount of
re-parsing recovers a bit that was never sent, and (confirmed live) the
magnitude of the received value alone does NOT reliably distinguish a
genuinely small positive reading from a corrupted negative one on this
reader's actual code path (see "abandoned attempts" below) — so the fix
instead cross-checks against the only other ground truth available: the
cumulative import/export Wh counters, which are unaffected by this bug
(reported as plain, correctly-signed-by-construction unsigned deltas).

### Active code path: `sub_77B4`/`sub_9ED8`

Two candidate SML-telegram parsing paths exist in this firmware
(`sub_AA7C`'s dispatch, cases 1 vs 2/3). Live diagnostics (unconditional
sentinel values written to the transmitted energy payload) confirmed
`sub_77B4`/`sub_9ED8` (case 1) is the path this reader actually uses for
live power reporting — the other path (`sub_7434`, case 2/3) is dead code
for this reader/meter combination.

`hook_power_correct2` hooks `sub_77B4` at 0x7800, right after
`BL sub_9ED8` — R0 already holds `sub_9ED8`'s fully-computed, already
Watt-scaled power value (this path has no separate scaler-conversion call
the way `sub_7434`'s `sub_4700` does). It reads the reader's own live
import/export counters (`unk_20000D68`/`unk_20000D6C`, the same struct
`sub_77B4` fills) and maintains a small persistent state machine in scratch
RAM (`0x20001000`-`0x20001010`, empirically verified safe — not all
apparently-unused RAM addresses actually are, see comments in `hooks.c`):

- **Sticky direction latch with aging**: because the Wh counters only tick
  once every several seconds to minutes at typical power (far less often
  than the ~6 s power-report interval), a strict same-telegram "did the
  counter move export-wards THIS telegram" check misses almost every
  genuinely-negative reading. Instead, remember which counter ticked LAST
  (import or export) and keep applying the correction for a bounded number
  of subsequent quiet telegrams (`STICKY_MAX_AGE`, currently 5) before
  reverting to "unknown" (no correction applied).
- When the latched direction is "export" and the raw value is in the
  plausible corrupted-positive bracket (`0 <= raw < NEG_FIX_W`, 655 W),
  subtract `NEG_FIX_W` to recover the true negative value.
- **Second bracket (2026-07-11)**: confirmed live that feed-in beyond
  roughly 655 W surfaces via a much larger wraparound instead — e.g. a
  real ~-720 W moment showed up as +167053..+167098 W, which is
  physically impossible for a residential meter. This is the same bug
  class one level up: values whose magnitude no longer fits in 16 bits
  apparently go out via the meter's existing Int32 field (SML TL=0x55,
  already correctly handled by the stock firmware — no missing case here,
  unlike Int24) instead of Int24, and the same "new leading byte wrongly
  written as 0x00 instead of 0xFF" bug now corrupts the top byte of a
  32-bit rather than a 24-bit value, giving a 2^24 raw-unit offset
  (167772.16 W at this meter's scaler) instead of 2^16 (655.36 W).
  Reproduced against the gateway's own history log: the implied true
  values (decoded value minus 167772) matched the concurrent Wh-tick rate
  on the export counter almost exactly. Unlike the first bracket, this
  one needs no `dir`/latch gate at all — no real residential reading ever
  approaches 167772 W (or even a tenth of it) under any interpretation,
  so any decoded value at or above `IMPLAUSIBLE_W` (50000 W — comfortably
  above any real reading and comfortably below the lowest value this
  bracket's corruption can produce, ~83886 W) is unconditionally
  corrected by subtracting `NEG_FIX_W3` (167772 W), regardless of the
  sticky latch's current state — which also sidesteps that latch's
  inherent lag for this case.

`hook_power_correct` (hooked into the now-confirmed-dead `sub_7434` path
at 0x75EE) is kept as a harmless no-op — cheap insurance in case some
telegram variant does reach it after all, without interfering with
`hook_power_correct2`'s state.

### Known, accepted limitation

A genuine direction change isn't visible to this fix until the FIRST tick
of the NEW direction's counter arrives — ticks are the only ground truth
available at this injection point. This means a real transition (e.g.
import-dominant switching to export-dominant) can show up to
~`STICKY_MAX_AGE` telegrams (order of a minute, depending on report
interval) of stale/incorrect sign before catching up. This has been
observed live and is a physical limitation of relying on cumulative
counters as the only available signal — not something fixable without a
different signal source, which does not appear to exist in the data
available to the reader firmware at this point in the pipeline.

### Live verification

Verified on real hardware (OBI C3 gateway + a paired DWSB20.2TH reader):
- Multiple, separately-observed sustained windows (minutes-long) of
  correct positive power during genuine import-dominant activity (import
  counter ticking, export flat), with no false-negative misfires.
- A real export→import transition captured end-to-end in the gateway's
  own history log: a single export tick correctly triggered the
  sticky latch (small negative readings, magnitude-consistent with
  `NEG_FIX_W`, matching the documented correction bracket — not a wild/
  wrong-unit value), which then correctly aged out and reverted to
  accurate positive readings once import resumed ticking and stayed
  correct for the following 10+ minutes.
- The second bracket fix verified live immediately after deployment:
  feed-in in the 550-720 W range (previously showing as +167xxx W)
  displayed correctly as negative from the first reading, and a
  subsequent real export→import transition (feed-in down to positive
  import readings climbing from ~200 W to ~1400 W) showed no false
  triggers on either bracket in either direction.
- Reflashed via reader-OTA and confirmed the embedded softver (tested as
  119, then 120 for the second-bracket fix during development, since
  fixed at 89 for the "v90"-named release — see above) persists across a
  gateway reboot and reader re-pair. Also confirmed the mock-version
  mismatch itself works as designed: uploading the "v90"-named file
  (advertising ver=90) to a reader already on this exact build (which
  reports softver 89) still triggered a full reflash rather than being
  silently skipped as a no-op.

### Things that were tried and abandoned

Kept here so they aren't re-attempted blind:

- **Byte-scan inside `hook_decode_int24`** (multiple variants: fixed -16
  offset, then a wider 4–24 byte backward scan, then a tight unit/
  scaler-adjacent check) trying to identify "this Int24 value is OBIS
  16.7.0" from inside the low-level SML decoder, before applying a raw
  -65536 correction. Each variant was proven correct via a byte-for-byte
  Python replay against the one real `meter_sniffer` capture, but NONE
  fired reliably live, even after ruling out stale-OTA caching. The exact
  byte layout preceding the value field isn't as constant as that one
  capture suggested.
- **Patching `sub_7434`'s tail** (0x7604), AFTER its output struct was
  already filled: the trend logic itself worked (verified via a temporary
  debug build), but the write never survived to the transmitted energy
  payload (confirmed with a temporary gateway-side raw-payload debug
  field — since removed). Something downstream reads the struct via a
  path this doesn't intercept — and this path turned out to be dead code
  for this reader/meter anyway (see above).
- **A third hook at `sub_BEE8`'s callback-dispatch entry** (0xBEEC),
  attempting to catch the value one step later. Reliably triggered a
  silent OTA rollback (full image transferred, reader silently kept
  running the old version) on repeated attempts, including with a
  defensive null/range-checked pointer read — cause not understood, not
  worth the risk once the `sub_77B4`/`sub_9ED8` path fix worked instead.
- **An unconditional "magnitude alone proves it's negative" rule**
  (`raw < 330` implies negative, on the theory that a genuinely small
  positive reading would go out via the shorter Int16 encoding and never
  reach this decoder). Confirmed live this does NOT hold on the
  `sub_9ED8` path: watched a clearly import-dominant stretch (import
  ticking, export static) where small genuinely-positive values (7–27 W)
  still arrived through this same decoder, and the rule flipped them
  negative too. Reverted in favor of the trend-only logic above.
- A fixed-offset scratch RAM address that appeared unused via static IDA
  xref analysis (`0x20000D10`, then `0x20000D20`) never actually
  persisted state across calls live, even with `volatile` — something
  else (likely stack) overwrites it between hook invocations. Relocated
  to `0x20001000`+, empirically confirmed safe.
- A plain (non-`volatile`) pointer to the scratch persistence state let
  the compiler treat the later re-read as predictable from the earlier
  write and optimize/reorder around it — the magic word never survived to
  the next call. Fixed by declaring all scratch pointers `volatile`.

Both classes of lesson point the same way: prefer fixing things at the
single, actually-live code path (confirmed via a live sentinel, not just
static analysis) using ground-truth signals that are themselves
unaffected by the bug, over trying to intercept or override a value
further downstream in a pipeline that isn't fully mapped.

## EMH eHZ-P Integer8 sign-extension fix (`entry_sxtb8_fix`)

Reported from the field on an **EMH eHZ-P** (issue #68): feed-in power
between -1 W and -128 W came out as +255 W down to +128 W, while import
was always correct and larger feed-in values (beyond -128 W) were already
fine.

The 8-bit sibling of the Integer16 sign-extension bug above — same
function (`sub_C0A4`), same family of SML TL bytes. The `TL=0x52`
(Integer8) case at `0xC0EE` reads the value byte with a plain
zero-extending `ldrb r1,[r1,#1]`, stores that as the low dword, and
stores **R0** as the high dword — where R0 was set to 0 by the dispatch
preamble at `0xC0C0` and nothing touches it in between. So the sign is
lost twice: the low dword is the byte's unsigned value and the high dword
is hardcoded non-negative. The adjacent `TL=0x62` case at `0xC0F8` reads
the exact same byte offset but does it correctly (`movs r0,#1 ;
ldrsb r0,[r1,r0] ; asrs r1,r0,#0x1f`) — i.e. the vendor swapped the
signed/unsigned handling between the `0x5x` and `0x6x` TL families for
both narrow widths, exactly as it did for Integer16.

SML encodes each value in the shortest width that fits, so a meter
reporting small feed-in power sends -1 W as the single byte `0xFF` and
this reader reports +255 W; -128 W (`0x80`) reports as +128 W. Anything
past -128 W no longer fits Integer8, moves up to Integer16, and is
already caught by `entry_sxth16_fix` above — which is exactly why only
the *smallest* export values looked wrong.

**Fix**: `entry_sxtb8_fix` (`entry.S`) replaces the 4-byte
`str r1,[r4] ; str r0,[r4,#4]` at `0xC0F2` with a `BL` into a trampoline
that does the missing `sxtb r1,r1` first, then redoes both stores with
the real sign in the high dword, and returns via `bx lr` to `0xC0F6`
(the original, unmodified `b loc_C26C`). Same shape as the Int16 fix: a
straight-line mid-function patch, not a jump-table slot, so it must redo
what it removes. Pure ALU, no C hook needed. Deliberately does **not**
touch the mirror-image bug in the `0x62`/`0x63` unsigned cases (an
unsigned byte ≥ 0x80 still reads negative) — same call as for the Int16
fix: only the signed paths a meter's power field actually uses are
corrected.

**Its own variant, not folded into the shared build**: at the
disassembly level this looks like the same class of general vendor
decoder defect as the Int16 fix (which IS unconditional in every
variant) — but it's so far only been reported on this one meter model,
unlike the Int16 fix which is a documented, understood-to-be-general
defect. So it ships as its own dedicated variant
(`FIX_INT8_SIGN`/`./build.sh EMHeHZP`/`splice_EMHeHZP.py`,
`reader_modded_89mock_v90_EMHeHZP.bin`), mirroring how the DWSB20.2TH
negative-power fix above is isolated, rather than being bundled into the
plain build's `hooks.bin` and forcing every reader onto it regardless of
meter model. If it's later confirmed on other meter types too, it can
move into the shared/unconditional hooks the same way `entry_int24` and
`entry_sxth16_fix` already are.

**Confidence**: high for the decode analysis (byte-exact disassembly of
the buggy `0x52` case, the correct `0x62` sibling, and the `movs r0,#0`
at `0xC0C0` that makes the high dword provably always 0) and for the
patch-site safety (full-image branch scan confirms nothing jumps into
the 4 replaced bytes; R0/R1 are dead entering `loc_C26C`, which
immediately recomputes R0 as `adds r0,r5,r2` — the *correct* `0x62` case
likewise falls in with R0 holding a decoded value rather than 0; LR is
pure scratch mid-function in `sub_C0A4`, and the trampoline makes no call
of its own). **Not** live-verified against a real Integer8-encoding
meter — no EMH eHZ-P is available here, and the DWSB20.2TH test reader
uses Integer24/Int32 for power, so it cannot exercise this path. Verified
instead at the byte level: the spliced `EMHeHZP` image disassembles
exactly as intended (`sxtb r1,r1 / str r1,[r4] / asrs r0,r1,#31 /
str r0,[r4,#4] / bx lr` at the trampoline address), and the plain and
DWSB20.2TH builds — which do NOT define `FIX_INT8_SIGN` — compile and
splice to output byte-identical to their pre-existing release builds,
confirming this fix is fully contained to its own variant.

## Tariff registers 1.8.1 / 1.8.2 (`entry_tariff_loop`, `entry_tariff_tx`)

Two-tariff meters (HT/NT switched by the grid operator, e.g. DZG DVS76/DWS76 type "T" with the tariff
function on and *InF on*) send 1.8.1 and 1.8.2 in the same SML telegram as 1.8.0. The stock reader never
looks at them: `sub_B348` walks OBIS `1-0:C.8.i*255` for i = 0..4 but leaves the loop as soon as C.8.0
is found (it only sums C.8.1..4 when C.8.0 is missing).

- **`entry_tariff_loop`** (replaces `cmp r4,#0 ; beq 0xB406` at `0xB3E8`): keeps the stock result
  (1.8.0 if present, else the sum) but lets the loop run on, and for C = 1 (import) stashes the decoded
  1.8.1/1.8.2 in RAM at `0x20001020..0x2000102B` together with a magic word. Every import pass that
  finds 1.8.0 first resets both values to `0x7FFFFFFF`, so a register missing from a telegram is sent
  as n/a instead of a stale value.
- **`entry_tariff_tx`** (replaces `mov r0,r5 ; pop {r4,r5,r6,pc}` at `0x69E8`, the tail of the
  energy payload serializer `sub_68DA`): if the stash is valid, appends 1.8.1 at `[22:26]` and 1.8.2
  at `[26:30]` (big-endian Wh) and returns 30 instead of 22. The caller pads to 32 bytes for TEA; the
  `[0:22]` block and its CRC are unchanged, so a gateway without tariff support keeps decoding the
  frame as before and ignores the extra bytes.
- The extension is **outside the CRC**, so the gateway only accepts it when 1.8.1 + 1.8.2 equals the
  CRC-covered 1.8.0 of the same frame (±1 kWh) and neither register goes backwards.
- Export tariff registers (2.8.1/2.8.2) and 1.8.3/1.8.4 are not transmitted: the payload buffers are
  32 bytes, which leaves room for exactly two more 32-bit values.
- Verified by emulating `sub_B348` and `sub_68DA` (Unicorn) against a recorded DWS7612.2T telegram,
  then live on that meter: every frame satisfied 1.8.1 + 1.8.2 = 1.8.0, and the values matched the
  meter display.

### Using it

1. **Meter:** it must put 1.8.1/1.8.2 on its optical interface. Check that the meter display shows them;
   many meters only send the full data set with the extended info enabled and the PIN lock off (DZG:
   *InF on*, *PIn OFF*, see the meter manual).
2. **Gateway:** v1.2.93 or newer.
3. **Reader:** download `reader_modded_89mock_v90_TARIFF.bin` from the latest release and flash it via
   the gateway's reader OTA (dashboard → reader → *Flash firmware*, see
   [Reader firmware OTA over LoRa](../open_obi_energy_meter/README.md#reader-firmware-ota-over-lora)).
4. After the next energy report, `/api/readers` and the MQTT state carry `import_t1` / `import_t2`, and
   Home Assistant gets the sensors *Import T1 (1.8.1)* and *Import T2 (1.8.2)*. If they stay `null`,
   the meter does not send them (step 1). The gateway's radio log (`/radio`) shows what the reader
   sends: a TARIFF reader adds `[22:26]t1=… [26:30]t2=…` to each energy frame.

Which register is HT and which NT depends on the meter and the grid operator — on the DWS7612.2T used
for testing, 1.8.1 is NT. Check which one counts during the day before assigning prices.

## LoRa SF9 option (2026-07-21) — longer range, shorter reader battery life, opt-in and unsupported

Trades upload rate/airtime for range by moving the LoRa link from the default SF7 to SF9. Both ends must
agree — a reader on SF9 can't hear an SF7 beacon or vice versa, so this is always a paired change (reflash
the reader, then switch the gateway). Working and live-verified end to end (button/bind, full ECDH
handshake, ongoing energy reporting, reader-OTA in both directions) on real hardware (DWSB20.2TH reader
`e1c6c5`) — an earlier attempt got stuck at the handshake and was reverted; the root cause turned out to be
one of the three patches below (#2), not a fundamental limitation.

**Four patches, all applied by `splice.py --sf9` / `splice_DWSB20_2TH.py --sf9` /
`splice_EMHeHZP.py --sf9` on top of the normal meter-fix hooks** — release builds now ship 6 files total
(plain/DWSB20.2TH/EMHeHZP × SF7/SF9), byte-diff-verified clean against their SF7 base (only the intended
bytes differ):

1. **`radio_init_config` TX/RX datarate immediates** — `radio_init_config` (starts `0xB69C`) calls the
   vendor SX126x HAL twice (`RadioSetTxConfig`/`RadioSetRxConfig`), each taking the spreading factor as a
   plain single-byte immediate: `0xB6D8` (`movs r0,#7`→`#9`) for TX, `0xB700` (`movs r2,#7`→`#9`) for RX.
   Cross-checked against every other stack/register argument at these two call sites vs. the already-reversed
   radio table in [`../03-reverse-engineering/lora-protocol.md`](../03-reverse-engineering/lora-protocol.md)
   (bandwidth idx 2, coderate 1, preamble 12, TX power 22 dBm all land exactly where expected).
2. **ECDH-reply timeout widen** (`0x66DA`, 300 ms → 500 ms). The actual blocker on the first attempt: the
   reader's ECDH-reply wait inside `ecdh_keyexchange_sm` is hardcoded to 300 ms, but the real SF9 round-trip
   is ≈360 ms (≈255 ms gateway turnaround + ≈107 ms time-on-air for the 68-byte reply, vs. ≈32 ms at SF7) —
   so the reader retried 5 times and gave up, cycling scan→bind→ECDH→ECDH→ECDH without ever reaching
   `key_ready`. Widening the wait to 500 ms (still a single-byte patch, `adds r3,#45`→`#245`) gives ≈140 ms
   of margin over the measured SF9 round-trip and fixed the livelock.
3. **A third, independent SF7 hardcode** at `0x6C78` (`movs r1,#7`→`#9`), inside an IDA-unrecognized
   TX-config helper (`0x6C64`-`0x6C92`) reached from `sub_D370` off the case-button announce/bind path —
   *not* covered by patch #1's `radio_init_config` callers. Without this, pressing the reader's physical
   case button to (re)bind still transmitted at SF7 even after everything else had switched, going deaf
   against an SF9-configured gateway. Found by hand-disassembling forward from a known-good function
   boundary after IDA silently merged this helper into its neighbors.
4. **Gateway-side dual-SF handling**: the reader's bootloader only ever speaks SF7 (it's never been patched —
   only the app firmware is modified, see the constraint at the top of this doc), so an SF9-configured
   gateway must still drop to SF7 for the duration of a reader-OTA push, then return to SF9 afterward. See
   `g_liveSF`/`applyLiveSF()`/`gw_ota_arm()`/`OTA_SF9_GRACE_MS` in `open_obi_energy_meter/src/main.cpp`. The
   Settings toggle itself (`/api/lora/sf`) only persists the *desired* boot SF to NVS — applying it is always
   a reboot, deliberately never a live hot-swap, since both sides must already agree before either side
   applies it.

**Measured tradeoff** (same reader, same location, two back-to-back ~3-minute windows): RSSI is a wash, as
expected — spreading factor doesn't change received signal power, only demodulator sensitivity margin (SF7
avg -71.2 dBm vs. SF9 avg -68.8 dBm, well within normal RF variance). SNR: SF7 avg 12.1 dB vs. SF9 avg
9.2 dB. At this reader's actual distance neither is anywhere near its noise floor, so SF9's real benefit
(≈2.5 dB of extra receiver sensitivity per SF step) doesn't show up as *better* reception here — it would
matter for a reader placed much further away or behind more obstruction, which is the actual reason to pick
SF9 over the SF7 default, not a general reception upgrade.

**Battery cost — the real tradeoff, not reception quality**: LoRa time-on-air scales roughly with 2^SF at a
fixed bandwidth. At BW500 the reader's own ≈68-byte frames go from ≈32 ms (SF7) to ≈107 ms (SF9) — about
3.4× longer radio-on time per transmission, for every announce/energy-report/ACK exchange the reader makes.
The LoRa transmitter is one of the largest single draws in the reader's per-wake power budget, so at the
same report interval this means a meaningfully shorter battery life, roughly in proportion to that 3.4×
figure (raising the report interval trades this back for staleness instead — a separate tradeoff). This has
**not** been measured against a real multi-week battery-drain comparison — treat the 3.4× time-on-air ratio
as an upper-bound proxy for the actual battery impact, not a measured mAh figure.

**Use at your own risk.** SF9 is an unsupported, off-label configuration: it required patching three
independent hardcoded SF7 assumptions inside closed-source vendor firmware that was never designed to run at
any spreading factor other than SF7, verified against exactly one physical reader model (DWSB20.2TH) on one
gateway. It isn't covered by any OBI/vendor support channel, and the shortened battery life plus any
reliability regression it causes is entirely on whoever enables it. The gateway's Settings UI surfaces both
points directly next to the toggle (see `gateway_web.cpp`).

## Why a glue stub instead of a direct BL into the C function?

The vendor firmware's patch sites often do NOT follow plain AAPCS (e.g. the
return value goes through a pointer in R4 instead of R0, or a shared
function epilogue uses `pop {r3-r7,pc}` instead of `bx lr`, or LR needs to
be pushed/popped around an extra call the original single instruction
never made). A short glue stub captures that cleanly, while the actual
hook logic stays plain, compiler-checked C. This keeps the hand-written
assembly minimal and confined to one spot per hook.
