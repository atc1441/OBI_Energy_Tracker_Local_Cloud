// daily_log_native.cpp — exercise include/daily_log.h on the host (see test_daily_log.py).
// The assertions live in C++ so they run against the very code the firmware compiles.
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>

#include "daily_log.h"

// Run the in-place repair over a copy, the way the firmware runs it over the file it just read.
static std::string repaired(const std::string &in, int *dropped = nullptr) {
  std::string buf = in;            // no terminator appended on purpose: the scan is length-bounded
  int d = 0;
  size_t n = buf.empty() ? obi_daily_in_order(NULL, 0, &d)
                         : obi_daily_in_order(&buf[0], buf.size(), &d);
  if (dropped) *dropped = d;
  return std::string(buf.data(), n);
}

static void row_day_parsing() {
  assert(obi_daily_row_day("1798758000,875355,44133,2024,0,0,0,0") == 1798758000u);
  assert(obi_daily_row_day("1798758000") == 1798758000u);
  assert(obi_daily_row_day("") == 0);
  assert(obi_daily_row_day(",875355,44133") == 0);
  assert(obi_daily_row_day("date,day_start_epoch") == 0);   // a CSV header is not a row
  assert(obi_daily_row_day(NULL) == 0);
}

// The gate in beginDay(): a recovered "previous day close" is only usable when it is in the past and
// newer than everything already stored.
static void close_usable_gate() {
  const uint32_t today = 1798758000u;        // 2027-01-01
  const uint32_t yesterday = today - 86400;
  const uint32_t november = 1795266000u;     // ~2026-11-20, the stale row from issue #149

  assert(obi_daily_close_usable(yesterday, november, today));      // genuine overnight gap
  assert(obi_daily_close_usable(yesterday, 0, today));             // nothing stored yet
  assert(!obi_daily_close_usable(november, yesterday, today));     // THE bug: months older than the file
  assert(!obi_daily_close_usable(yesterday, yesterday, today));    // that day is already closed on file
  assert(!obi_daily_close_usable(today, yesterday, today));        // today is not a previous day
  assert(!obi_daily_close_usable(today + 86400, yesterday, today));// a sample from the future
  assert(!obi_daily_close_usable(0, yesterday, today));            // no usable stamp
}

// The gate in withDailyRow(): equal replaces, newer appends, older is refused.
static void row_write_gate() {
  assert(obi_daily_row_ok(0, 1798758000u));                        // empty file takes anything real
  assert(obi_daily_row_ok(1798671600u, 1798758000u));              // next day -> append
  assert(obi_daily_row_ok(1798758000u, 1798758000u));              // same day -> replace
  assert(!obi_daily_row_ok(1798758000u, 1795266000u));             // older -> refused
  assert(!obi_daily_row_ok(1798758000u, 0));                       // no stamp -> refused
}

static void keeps_an_already_sorted_file_untouched() {
  const std::string in =
      "1798584000,868187,44111,0,0,0,0,0\n"
      "1798670400,873331,44133,0,0,0,0,0\n"
      "1798756800,875355,44133,2024,0,0,0,0\n";
  int dropped = -1;
  assert(repaired(in, &dropped) == in);
  assert(dropped == 0);
}

// Exactly the shape issue #149 reported: the same stale November row re-appended after several reboots,
// each one followed by a day that then carries the whole gap.
static void drops_the_rows_that_went_backwards() {
  const uint32_t nov = 1795266000u;
  char line[64];
  std::string in, want;
  uint32_t day = 1797120000u, imp = 500000;
  for (int i = 0; i < 6; i++) {
    snprintf(line, sizeof line, "%lu,%lu,1000,0,0,0,0,0\n", (unsigned long)day, (unsigned long)imp);
    in += line; want += line;
    if (i == 2 || i == 4) {                       // a reboot between these days
      snprintf(line, sizeof line, "%lu,120000,500,0,0,0,0,0\n", (unsigned long)nov);
      in += line;                                  // ...and the stale row it used to leave behind
    }
    day += 86400; imp += 15000;
  }
  int dropped = -1;
  assert(repaired(in, &dropped) == want);
  assert(dropped == 2);
}

// With the stale rows gone the per-day deltas are the real ones again -- this is the arithmetic every
// consumer does (History page, month tile, CSV), so it is what the repair has to restore.
static void deltas_are_right_again() {
  const std::string broken =
      "1797120000,500000,0,0,0,0,0,0\n"
      "1797206400,515000,0,0,0,0,0,0\n"
      "1795266000,120000,0,0,0,0,0,0\n"      // stale row from issue #149
      "1797292800,530000,0,0,0,0,0,0\n";
  const std::string fixed = repaired(broken);
  // walk the rows and take each day's energy as the difference to the one before, clamped at 0
  unsigned long prev = 0; bool have = false;
  long deltas[8]; int n = 0;
  size_t i = 0;
  while (i < fixed.size()) {
    size_t nl = fixed.find('\n', i);
    unsigned long d = 0, im = 0;
    sscanf(fixed.c_str() + i, "%lu,%lu", &d, &im);
    if (have) deltas[n++] = im > prev ? (long)(im - prev) : 0;
    prev = im; have = true;
    i = (nl == std::string::npos) ? fixed.size() : nl + 1;
  }
  assert(n == 2);
  assert(deltas[0] == 15000);     // was 0 (negative, clamped) before the repair
  assert(deltas[1] == 15000);     // was 410000 -- the whole gap back to November
}

static void same_day_twice_keeps_the_later_row() {
  // Two rows for one calendar day happen across a DST change, where localDayStart() shifts by an hour,
  // and after a half-written row. The newer counters must win, and the row must not be duplicated.
  const std::string in =
      "1792879200,391934,42202,694,0,0,0,0\n"
      "1792879200,395705,42409,3771,0,0,0,0\n"
      "1792969200,402582,42503,6876,0,0,0,0\n";
  int dropped = -1;
  const std::string out = repaired(in, &dropped);
  assert(out ==
      "1792879200,395705,42409,3771,0,0,0,0\n"
      "1792969200,402582,42503,6876,0,0,0,0\n");
  assert(dropped == 0);           // replaced, not dropped
}

// What a live gateway's file actually held: a NUL byte sitting between two rows. Every other parser of
// this file goes by the String's length, so nothing had ever tripped over it -- a NUL-terminated scan
// read the first row and reported the remaining 170 as gone.
static void a_nul_between_rows_does_not_end_the_file() {
  std::string in = "1797120000,500000,0\n";
  in.push_back('\0');
  in += "\n1797206400,515000,0\n1797292800,530000,0\n";
  int dropped = -1;
  const std::string out = repaired(in, &dropped);
  assert(out ==
      "1797120000,500000,0\n"
      "1797206400,515000,0\n"
      "1797292800,530000,0\n");
  assert(dropped == 1);                        // the NUL line itself, and nothing else
  // ...and a NUL inside a row costs that one row, not the rest of the file
  std::string in2 = "1797120000,500000,0\n";
  in2.push_back('\0');
  in2 += "797206400,515000,0\n1797292800,530000,0\n";
  assert(repaired(in2) == "1797120000,500000,0\n1797292800,530000,0\n");
}

// Straight off a live gateway (issue #149): the second row carries 4294967295 -- 0xFFFFFFFF, written
// while the clock was corrupt. Display filters had always skipped it, so nothing noticed; taken as a
// real day it is larger than every stamp that will ever follow, which would make the whole rest of the
// file look older and throw it away.
static void a_corrupt_day_stamp_is_not_a_high_water_mark() {
  const std::string in =
      "1783807200,83109016,894453\n"
      "4294967295,83109016,894736\n"          // 0xFFFFFFFF, from a run with no clock
      "1783807200,83111763,897148\n"
      "1783893600,83117733,899716\n"
      "1783980000,83127303,902275\n";
  int dropped = -1;
  const std::string out = repaired(in, &dropped);
  assert(out ==
      "1783807200,83111763,897148\n"          // the two rows for that day collapse, later one wins
      "1783893600,83117733,899716\n"
      "1783980000,83127303,902275\n");
  assert(dropped == 1);                        // only the 0xFFFFFFFF row
  assert(!obi_daily_day_sane(4294967295u));
  assert(!obi_daily_day_sane(0));
  assert(!obi_daily_day_sane(1735689600u));    // 2025-01-01 exactly: the bound is exclusive, as elsewhere
  assert(obi_daily_day_sane(1783807200u));
  // and it must never be accepted as a row to write, nor as a recovered close
  assert(!obi_daily_row_ok(1783807200u, 4294967295u));
  assert(!obi_daily_close_usable(4294967295u, 1783807200u, 1798758000u));
}

static void survives_junk_and_odd_line_endings() {
  int dropped = -1;
  assert(repaired("", &dropped).empty());
  assert(dropped == 0);
  assert(repaired("\n\n\n", &dropped).empty());
  assert(dropped == 0);                                        // blank lines are not rows, nor drops
  // CRLF, a trailing row with no newline, and a line that is not a row at all
  const std::string out = repaired("1797120000,1,2\r\nnot a row\r\n1797206400,3,4", &dropped);
  assert(out == "1797120000,1,2\n1797206400,3,4\n");
  assert(dropped == 1);
  assert(repaired("1797120000,1,2\n").size() == strlen("1797120000,1,2\n"));
  assert(repaired("1797120000,1,2").size() == strlen("1797120000,1,2\n"));   // no trailing newline
}

int main() {
  row_day_parsing();
  close_usable_gate();
  row_write_gate();
  keeps_an_already_sorted_file_untouched();
  drops_the_rows_that_went_backwards();
  deltas_are_right_again();
  same_day_twice_keeps_the_later_row();
  a_nul_between_rows_does_not_end_the_file();
  a_corrupt_day_stamp_is_not_a_high_water_mark();
  survives_junk_and_odd_line_endings();
  printf("daily log ordering: all invariants hold\n");
  return 0;
}
