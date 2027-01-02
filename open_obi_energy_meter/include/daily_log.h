// daily_log.h — keeping a reader's daily summary in chronological order.
//
// The file (/d<id>, see gateway_web.cpp) holds "dayStartEpoch,importWh,exportWh,…", one row per local
// calendar day, and EVERY consumer reads it as a chronological list: the History page's per-day bars and
// its day/month/year tables, the dashboard's month tile, the CSV export and the FTP backup all take a
// day's energy as the difference to the row before it. A row that is OLDER than the one before it
// therefore does not merely sit in the wrong place — it yields a negative delta (clamped to 0, so it
// shows up as an empty day) AND dumps the whole gap into the row that follows it.
//
// GitHub issue #149: a gateway whose raw sample log had stopped growing — history storage set to "daily
// rows only", or a store that came back empty after a firmware update — recovered the same months-old
// "previous day close" from it at every single reboot and appended it as a new daily row. The result was
// a 0.00 kWh day dated 20/11 followed by an 800 kWh one, once per reboot, and both the chart and the
// month total were wrong from then on.
//
// Two rules, and this header is both of them:
//   obi_daily_close_usable()  — before a recovered close may become a row at all,
//   obi_daily_in_order()      — and the file invariant itself, which also REPAIRS a file that already
//                               has such rows in it, so existing gateways heal instead of needing a
//                               history wipe.
//
// Pure logic, no Arduino types, so tests/test_daily_log.py exercises the very code the firmware compiles
// (same arrangement as energy_filter.h / hist_ram.h / tariff_window.h).
#pragma once
#include <stdint.h>
#include <string.h>

// The day stamp a row starts with, or 0 when the line does not begin with one (blank line, leftover
// fragment of a half-written row, a stray NUL). 0 is never a real day stamp here: the epoch bound in
// sendCsvRows() already rejects anything before 2025.
static inline uint32_t obi_daily_row_day_n(const char *line, size_t len) {
  uint32_t v = 0;
  size_t i = 0;
  if (!line) return 0;
  while (i < len && i < 10 && line[i] >= '0' && line[i] <= '9') { v = v * 10u + (uint32_t)(line[i] - '0'); i++; }
  return i ? v : 0;   // bounded by the row, so it never reads past a buffer that carries no terminator
}
static inline uint32_t obi_daily_row_day(const char *line) {
  return line ? obi_daily_row_day_n(line, strlen(line)) : 0;
}

// The epoch window a day stamp has to fall in to be a day stamp at all: after 2025-01-01 and before
// 2100-01-01, the same range timeValid() and rowEpochSane() use in gateway_web.cpp. A row written while
// the clock was corrupt carries something else entirely -- a live gateway's file held one stamped
// 4294967295 (0xFFFFFFFF), which display-time filters had always hidden but which, taken at face value
// here, would have made every real row that follows it look older and wrong.
#define OBI_DAILY_EPOCH_MIN 1735689600UL
#define OBI_DAILY_EPOCH_MAX 4102444800UL

static inline bool obi_daily_day_sane(uint32_t day) {
  return day > OBI_DAILY_EPOCH_MIN && day < OBI_DAILY_EPOCH_MAX;
}

// Is a sample from `sampleDay` usable as the previous day's closing reading?
// Only when it lies in the past AND after the newest day already on file (`storedDay`, 0 = nothing
// stored yet). A raw sample log that is no longer being written keeps handing back the same stale row,
// and adopting it would both re-create a long-closed day and make "today so far" the whole gap.
static inline bool obi_daily_close_usable(uint32_t sampleDay, uint32_t storedDay, uint32_t today) {
  return obi_daily_day_sane(sampleDay) && sampleDay < today && (storedDay == 0 || sampleDay > storedDay);
}

// May a row for `dayStart` be written to a file whose newest row is `lastDay` (0 = empty file)?
// Equal means "replace that row" (the running day's row is rewritten all day long), newer means append,
// older is refused — see the invariant above.
static inline bool obi_daily_row_ok(uint32_t lastDay, uint32_t dayStart) {
  return obi_daily_day_sane(dayStart) && (lastDay == 0 || dayStart >= lastDay);
}

// Rewrite `buf` (`len` bytes, modified in place, never grows) so its rows are in strictly increasing
// day order:
//   • a day after the last kept one          → kept,
//   • a REPEAT of the last kept day          → replaces it (the later row carries the newer counters),
//   • a day older than the last kept one, a
//     line with no day stamp, or one outside
//     the epoch window above                 → dropped.
// Returns the new length; `dropped`, when given, receives the number of rows removed. The buffer is NOT
// terminated — the caller owns the length it got back.
//
// The length is explicit, and the scan never stops at a NUL, because a stored log really can hold one: a
// live gateway's file had a NUL byte between two rows, and since every other parser of this file works
// off the String's length rather than its terminator, nothing had ever noticed. A NUL-terminated scan
// read a single row there and declared the other 170 gone. A line that does not start with a day stamp
// (one beginning with a NUL among them) is dropped, and the rows after it are still read.
static inline size_t obi_daily_in_order(char *buf, size_t len, int *dropped) {
  size_t out = 0, lastStart = 0, i = 0;
  uint32_t lastDay = 0;
  int drops = 0;
  if (!buf) { if (dropped) *dropped = 0; return 0; }
  while (i < len) {
    size_t end = i;
    while (end < len && buf[end] != '\n') end++;
    size_t next = (end < len) ? end + 1 : end;
    size_t rowLen = end - i;
    while (rowLen && (buf[i + rowLen - 1] == '\r' || buf[i + rowLen - 1] == ' ')) rowLen--;   // line ending
    if (rowLen) {
      uint32_t day = obi_daily_row_day_n(buf + i, rowLen);
      if (!obi_daily_day_sane(day)) day = 0;             // not a day stamp -> not a row (see the bound above)
      if (day && (lastDay == 0 || day > lastDay)) {
        lastStart = out;                       // remember where this row starts, in case its day repeats
        memmove(buf + out, buf + i, rowLen); out += rowLen; buf[out++] = '\n';
        lastDay = day;
      } else if (day && day == lastDay) {
        out = lastStart;                       // same day again: the later row wins, overwrite in place
        memmove(buf + out, buf + i, rowLen); out += rowLen; buf[out++] = '\n';
      } else {
        drops++;                               // older than what is already in, or not a row at all
      }
    }
    i = next;
  }
  if (dropped) *dropped = drops;
  return out;
}
