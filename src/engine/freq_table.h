/* freq_table.h — the decode pane's histories: one SkimPaneLog per frequency.
 *
 * Decoded text is kept per frequency slot so that switching stations shows
 * what happened THERE — the pane never mixes frequencies. The table is
 * bounded, and the rule for what leaves a full one lives here (and is
 * tested: gate decode-pane). The routing windows stay the app's. GLib-only.
 *
 * What leaves a full table, first to last (gh#41):
 *   1. another band's slots — babble, then its histories;
 *   2. this band's babble, and its histories not heard for ten minutes;
 *   3. this band's histories heard since.
 * Among equals the one seen longest ago goes.
 *
 * Before gh#41 a history of 512 chars left only when no shorter slot
 * existed, and on a busy band one always does: kept slots piled up for as
 * long as the app ran, and after a band change they all belonged to the band
 * that was left. The new band's stations had the remainder, each began as
 * babble, and they evicted one another before any grew a history — the pane
 * of a running station lost its slot every few seconds until a restart
 * (CQ WW CW 2026-11-28: 859 of 1024 slots held by 20 m when 15 m began).
 *
 * Part of skimmer-for-linux. GPL-3.0-or-later.
 */
#ifndef SKIMMER_FREQ_TABLE_H
#define SKIMMER_FREQ_TABLE_H

#include <glib.h>

#include "pane_log.h"

G_BEGIN_DECLS

/* Below this many chars a slot is babble: noise channels mint a slot for
 * every E/T burst, and pure LRU let them crowd out real histories — a
 * station quiet for a few minutes came back to a wiped pane (Richard,
 * 2026-07-16). A few chars of babble are worth less than any real history
 * of its band, whatever their age. */
#define SKIM_FREQ_BABBLE_CHARS 512
/* ...for as long as its station was heard in the last ten minutes. */
#define SKIM_FREQ_KEEP_US (10 * 60 * G_USEC_PER_SEC)
/* Farther than this from the frequency being inserted is another band: an
 * IQ span is 384 kHz at most, and no two amateur bands lie that close. */
#define SKIM_FREQ_BAND_HZ 400e3

typedef struct {
  double       freq_hz;      /* follows the signal's drift                  */
  SkimPaneLog *log;          /* text + live over region                     */
  gint64       last_seen;    /* monotonic µs of the last text or over op    */
  guint64      id;           /* never reused: tells a slot from the one
                              * minted later on the same frequency          */
} SkimFreqSlot;

typedef struct _SkimFreqTable SkimFreqTable;

SkimFreqTable *skim_freq_table_new(guint max_slots);
void           skim_freq_table_free(SkimFreqTable *t);
guint          skim_freq_table_len(const SkimFreqTable *t);

/* The slot nearest to freq_hz within ±window_hz, or NULL. */
SkimFreqSlot *skim_freq_table_find(const SkimFreqTable *t, double freq_hz,
                                   double window_hz);

/* The slot text on freq_hz goes to: the nearest within ±window_hz, else a
 * new one (a full table gives one up first — the rule above). Either way the
 * slot moves to freq_hz and is stamped seen at now_us. */
SkimFreqSlot *skim_freq_table_get(SkimFreqTable *t, double freq_hz,
                                  double window_hz, gint64 now_us);

/* Is the slot with this id still in the table? (0 is never a slot.) */
gboolean skim_freq_table_has(const SkimFreqTable *t, guint64 id);

G_END_DECLS

#endif /* SKIMMER_FREQ_TABLE_H */
