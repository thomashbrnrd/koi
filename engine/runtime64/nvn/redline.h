// The red line: nothing in rendering or HLE degrades silently. Every place that draws something wrong on purpose
// (a skipped draw, a dummy texture, an ignored NVN call, a fallback format...) calls redline() with a kind (a string
// literal: the key) and a detail. Always on and cheap. Each kind's first event is logged as
// "[redline] <kind> first at frame N: <detail>"; the whole table goes to snap_<n>_redline.txt at each F10
// (feedback.c), and to <rundir>/redline.txt every 2 s and at exit, which nx.py run / play print.
#pragma once
#include <stdint.h>

void redline(const char *kind, const char *detail_fmt, ...) __attribute__((format(printf, 2, 3)));
void redline_dump(const char *path);  // the table, kinds by the frame first seen, then events per frame (the last 600)
uint64_t redline_kinds(void);
void redline_save(void);  // <rundir>/redline.txt (not from an `nx.py frame` replay)
