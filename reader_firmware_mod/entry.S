// entry.S — hand-written glue trampolines. Each one adapts a specific
// vendor call-site's register convention to a normal AAPCS call into
// hooks.c, then returns the way the call site expects (often not a plain
// `bx lr`, since these are patched-in-place jump-table slots, not real
// function calls).
.syntax unified
.thumb

// --- entry_int24 -------------------------------------------------------
// Replaces the reader_meter_v57.bin case-2 (TL=0x54 / SML int24) default
// slot at 0xC0EA. On entry: r5+r2 = pointer to the value field's TL byte,
// r4 = output struct pointer. Must finish with `pop {r3-r7,pc}` to unwind
// sub_C0A4's own prologue (`push {r3-r7,lr}`) and return to ITS caller.
.section .text.entry_int24, "ax", %progbits
.global entry_int24
.thumb_func
entry_int24:
    adds r0, r5, r2   // r0 = p   (1st arg)
    mov  r1, r4       // r1 = out (2nd arg)
    bl   hook_decode_int24
    pop  {r3-r7, pc}  // r0 already holds hook_decode_int24's return value (1)

// --- entry_sxth16_fix ----------------------------------------------------
// Fixes a missing sign-extension in sub_C0A4's SML TL=0x53 (Integer16)
// case, confirmed via IDA trace (2026-07-11): the adjacent TL=0x63 case
// does `sxth r0,r0` before computing the sign (`asrs r1,r0,#0x1f`); the
// 0x53 case is missing that one instruction, so R0 (the zero-extended
// 16-bit value from the two LDRBs just before this point) always reads as
// non-negative downstream -- e.g. raw bytes FE 5F (-417 decimal, correctly
// signed on the wire) end up reported as +65119 instead of -417, not
// merely a flipped sign but the value reinterpreted as unsigned. This is a
// general firmware defect (any meter reporting a negative value via a
// plain SML Integer16 field hits it), not specific to one meter model, so
// unlike the FIX_NEGATIVE_POWER-guarded hooks below, this one is built
// into every variant unconditionally.
//
// Replaces the 4-byte `asrs r1,r0,#0x1f ; str r1,[r4,#4]` at 0xC110 inside
// sub_C0A4. This is NOT a jump-table-slot replacement (unlike entry_int24
// above) -- it's a straight-line mid-function patch, so it must redo the
// `str r1,[r4,#4]` it removes from the original flow, then return via
// `bx lr` (not `pop`) so execution resumes at 0xC114 (`str r0,[r4]`,
// followed by the original, unmodified `b loc_C26C`). No internal `bl`
// here, so LR (== 0xC114, set by the `bl` that reached us) is never
// clobbered -- confirmed via trace that LR is treated as pure scratch
// mid-function in sub_C0A4 (it's only ever restored via `pop {r3-r7,pc}`
// at the function's real exits, never read as a live register in between).
.section .text.entry_sxth16_fix, "ax", %progbits
.global entry_sxth16_fix
.thumb_func
entry_sxth16_fix:
    sxth r0, r0            // the missing instruction: sign-extend bit15->31
    asrs r1, r0, #0x1f      // now correctly propagates the sign to the high dword
    str  r1, [r4, #4]       // redo the store removed from the original flow
    bx   lr                 // -> sub_C0A4 @ 0xC114 (str r0,[r4]; b loc_C26C)

#ifdef FIX_INT8_SIGN
// --- entry_sxtb8_fix -----------------------------------------------------
// The 8-bit sibling of entry_sxth16_fix above, same defect, same family of
// SML TL bytes: sub_C0A4's TL=0x52 (Integer8) case at 0xC0EE reads the
// value byte with a plain zero-extending `ldrb r1,[r1,#1]` and then stores
// R0 -- which the dispatch preamble set to 0 at 0xC0C0 and nothing touches
// in between -- as the high dword. So the sign is lost twice over: the
// low dword is the byte's unsigned value and the high dword is hardcoded
// non-negative. The adjacent TL=0x62 case at 0xC0F8 reads the exact same
// byte offset but does it correctly (`movs r0,#1 ; ldrsb r0,[r1,r0] ;
// asrs r1,r0,#0x1f`) -- i.e. the vendor swapped the signed/unsigned
// handling between the 0x5x and 0x6x TL families for the narrow widths,
// exactly as they did for Int16 (0x53 missing the `sxth` that 0x63 has).
//
// Symptom: a meter that encodes small feed-in power in the shortest SML
// width that fits sends -1 W as the single byte 0xFF, and this reader
// reports +255 W; -128 W (0x80) reports as +128 W. Anything beyond -128
// no longer fits Integer8, moves up to Integer16, which entry_sxth16_fix
// already handles -- which is why only the smallest export values look
// wrong. Reported on an EMH eHZ-P (issue #68). At the disassembly level
// this looks like a general defect in the vendor's SML decoder (same
// family as the Int16 fix, which IS unconditional in every variant), but
// unlike that one it has only ever been reported/confirmed on this one
// meter model -- so, like the DWSB20.2TH negative-power fix below, it
// ships as its own dedicated variant (FIX_INT8_SIGN, `./build.sh
// EMHeHZP` + `splice_EMHeHZP.py`) rather than folded into the shared
// build, until/unless it's seen on other meter types too.
//
// Replaces the 4-byte `str r1,[r4] ; str r0,[r4,#4]` at 0xC0F2. Like
// entry_sxth16_fix this is a straight-line mid-function patch, not a
// jump-table slot, so it redoes both stores it removes and returns via
// `bx lr` to 0xC0F6 (the original, unmodified `b loc_C26C`). No internal
// `bl`, so LR (== 0xC0F6) survives. R0 is free to clobber: loc_C26C
// immediately recomputes it (`adds r0,r5,r2`) and never reads the
// incoming value -- the correct TL=0x62 case likewise falls into
// loc_C26C with R0 holding the decoded value, not 0. Confirmed via a
// full-image branch scan that nothing jumps into the 4 replaced bytes.
.section .text.entry_sxtb8_fix, "ax", %progbits
.global entry_sxtb8_fix
.thumb_func
entry_sxtb8_fix:
    sxtb r1, r1            // the missing sign-extension: bit7 -> 31
    str  r1, [r4, #0]       // redo the low-dword store removed from the flow
    asrs r0, r1, #0x1f      // real sign for the high dword (was hardcoded 0)
    str  r0, [r4, #4]       // redo the high-dword store removed from the flow
    bx   lr                 // -> sub_C0A4 @ 0xC0F6 (b loc_C26C)
#endif

#ifdef FIX_NEGATIVE_POWER
// --- entry_power_correct -------------------------------------------------
// Replaces the 4-byte `BL sub_4700` at 0x75EE inside sub_7434
// (reader_meter_v57.bin) -- reached only on the branch that already
// matched OBIS "1-0:16.7.0*255" a few instructions earlier, with the raw
// decoded power value in R0. Must preserve LR across our own extra call
// (the replaced single BL only clobbered it transiently); push/pop it
// instead of relying on `bx lr`, since hook_power_correct's own `bl`
// already overwrites LR with an address inside this trampoline.
// A typed Thumb symbol at 0x4700: binutils >= 2.45 rejects BL to an untyped
// absolute (.equ). Placed by link.ld as NOLOAD, so the blob gains no bytes.
.section .vendor_sub_4700, "ax", %progbits
.thumb_func
vendor_sub_4700:

.section .text.entry_power_correct, "ax", %progbits
.global entry_power_correct
.thumb_func
entry_power_correct:
    push {lr}
    bl   hook_power_correct   // r0 = raw value in -> corrected value out
    bl   vendor_sub_4700       // original call, now with the corrected r0
    pop  {pc}                  // return to sub_7434 at 0x75F2, r0 = sub_4700's result

// --- entry_power_correct2 -------------------------------------------------
// The OTHER meter-parser path (sub_77B4/sub_9ED8, "case 1" in sub_AA7C's
// dispatch) -- confirmed by a live diagnostic to be the one actually used
// on this reader (an unconditional sentinel in entry_power_correct never
// showed up; this path's data did instead). Replaces the 4-byte
// `LDR R1,=unk_20000D68 ; ADDS R1,#8` at 0x7800 inside sub_77B4, reached
// right after `BL sub_9ED8` -- R0 already holds sub_9ED8's fully-computed
// power value (this path has no separate scaler-conversion call like
// sub_7434's sub_4700; sub_9ED8 does it internally), about to be stored
// via the replayed R1 target + a `BL sub_43A6` right after we return.
.equ obi2_struct_base, 0x20000D68

.section .text.entry_power_correct2, "ax", %progbits
.global entry_power_correct2
.thumb_func
entry_power_correct2:
    push {lr}
    bl   hook_power_correct2  // r0 = sub_9ED8's result in -> corrected value out
    ldr  r1, =obi2_struct_base
    adds r1, #8
    pop  {pc}                  // return to sub_77B4 at 0x7804
#endif

#ifdef TARIFF_REGS
// ==== Tariff registers 1.8.1 / 1.8.2 (DZG DWS76 xx.2T and other two-tariff SML meters) ====
//
// sub_B348 (reader_meter_v57.bin) is the SML energy-register lookup: it walks OBIS
// 1-0:C.8.i*255 for i = 0..4 (C = 1 import, 2 export) via sub_C310, decodes each hit into a
// 0x30-byte result (R = sp+0x18: R[4] = returned energy, R[0x10+i] = found flags,
// R[0x18+4i] = value of register i in Wh, 0x7FFFFFFF if absent). Stock behaviour: as soon as
// C.8.0 is found it copies R[0x18] to R[4] and LEAVES the loop -- the tariff registers are
// never even looked at. Only when C.8.0 is missing does it sum C.8.1..C.8.4 into R[4].
//
// entry_tariff_loop replaces `cmp r4,#0 ; beq 0xB406` at 0xB3E8 (r0 = decoded value of
// register r4, r4 = i). It keeps the stock result (R[4] = C.8.0 when present, else the sum)
// but lets the loop run on, and stashes the import tariff values 1.8.1/1.8.2 in RAM.
// Returns to 0xB3EC (stock "add to sum") or 0xB3F2 (loop increment) by adjusting LR.
//
// entry_tariff_tx replaces `mov r0,r5 ; pop {r4,r5,r6,pc}` at 0x69E8, the tail of the energy
// payload serializer sub_68DA (r4 = output buffer, 32 bytes, crc16 over [2:22] already
// written). If the stash is valid it appends 1.8.1 at [22:26] and 1.8.2 at [26:30], both
// big-endian Wh, and returns length 30 (padded to 32 for TEA by the caller) instead of 22.
// The [0:22] layout and its CRC are untouched, so an unmodified gateway keeps decoding it.
//
// Stash: the 12 bytes 0x20001020-0x2000102B, addressed as TARIFF_STASH+4..+15 so the register index
// i (1, 2) scales straight to the offset (4*i). Next to the empirically safe 0x20001000-0x20001013
// scratch area of the FIX_NEGATIVE_POWER variant; inside the 2 KB stack block, ~1.7 KB below its top.
// The magic word sits at the highest address: a stack dipping this deep clobbers it before the values.
.equ TARIFF_STASH, 0x2000101C   // +4 = 1.8.1, +8 = 1.8.2, +12 = magic
.equ TARIFF_MAGIC, 0x54415246      // "TARF"

.section .text.entry_tariff_loop, "ax", %progbits
.global entry_tariff_loop
.thumb_func
entry_tariff_loop:
    mov  r1, sp
    ldrb r2, [r1, #0x12]        // OBIS C byte of the lookup template: 1 = import, 2 = export
    ldr  r3, =TARIFF_STASH
    cmp  r4, #0
    bne  1f
    // i == 0: C.8.0 found (stock would leave the loop here)
    str  r0, [sp, #0x1c]        // R[4] = C.8.0, exactly what the stock exit path stores
    cmp  r2, #1
    bne  3f
    ldr  r2, =0x7FFFFFFF        // new import telegram: tariffs n/a until seen again
    str  r2, [r3, #4]
    str  r2, [r3, #8]
    ldr  r2, =TARIFF_MAGIC
    str  r2, [r3, #12]
    b    3f
1:  // i > 0
    cmp  r2, #1
    bne  2f
    cmp  r4, #2
    bhi  2f
    lsls r2, r4, #2
    str  r0, [r3, r2]           // stash+4 = 1.8.1, stash+8 = 1.8.2
2:  add  r2, sp, #0x28          // R[0x10]: was C.8.0 found?
    ldrb r2, [r2]
    cmp  r2, #0
    bne  3f
    bx   lr                     // no C.8.0: stock summing at 0xB3EC
3:  mov  r1, lr
    adds r1, #6                 // 0xB3EC -> 0xB3F2 (adds r4,#1 ; loop)
    bx   r1
.ltorg

.section .text.entry_tariff_tx, "ax", %progbits
.global entry_tariff_tx
.thumb_func
entry_tariff_tx:
    ldr  r3, =TARIFF_STASH
    ldr  r2, [r3, #12]
    ldr  r1, =TARIFF_MAGIC
    movs r0, #22
    cmp  r2, r1
    bne  9f
    ldr  r1, [r3, #4]           // 1.8.1 -> [22:26] BE
    lsrs r2, r1, #24
    strb r2, [r4, #22]
    lsrs r2, r1, #16
    strb r2, [r4, #23]
    lsrs r2, r1, #8
    strb r2, [r4, #24]
    strb r1, [r4, #25]
    ldr  r1, [r3, #8]           // 1.8.2 -> [26:30] BE
    lsrs r2, r1, #24
    strb r2, [r4, #26]
    lsrs r2, r1, #16
    strb r2, [r4, #27]
    lsrs r2, r1, #8
    strb r2, [r4, #28]
    strb r1, [r4, #29]
    movs r0, #30
9:  pop  {r4, r5, r6, pc}       // unwind sub_68DA's push {r4,r5,r6,lr}
.ltorg
#endif
