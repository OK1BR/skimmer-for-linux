/* freq_table.c — see freq_table.h. Part of skimmer-for-linux. GPL-3.0-or-later. */
#include "freq_table.h"

struct _SkimFreqTable {
  GPtrArray *slots;                    /* of SkimFreqSlot                    */
  guint      max;
  guint64    next_id;
};

static void slot_free(gpointer data) {
  SkimFreqSlot *s = data;
  skim_pane_log_free(s->log);
  g_free(s);
}

SkimFreqTable *skim_freq_table_new(guint max_slots) {
  SkimFreqTable *t = g_new0(SkimFreqTable, 1);
  t->slots   = g_ptr_array_new_with_free_func(slot_free);
  t->max     = MAX(max_slots, 1);
  t->next_id = 1;
  return t;
}

void skim_freq_table_free(SkimFreqTable *t) {
  if (!t)
    return;
  g_ptr_array_unref(t->slots);
  g_free(t);
}

guint skim_freq_table_len(const SkimFreqTable *t) { return t->slots->len; }

SkimFreqSlot *skim_freq_table_find(const SkimFreqTable *t, double freq_hz,
                                   double window_hz) {
  SkimFreqSlot *best = NULL;
  for (guint i = 0; i < t->slots->len; i++) {
    SkimFreqSlot *s = g_ptr_array_index(t->slots, i);
    if (ABS(s->freq_hz - freq_hz) <= window_hz &&
        (!best || ABS(s->freq_hz - freq_hz) < ABS(best->freq_hz - freq_hz))) {
      best = s;
    }
  }
  return best;
}

/* How hard a slot holds its place when one for freq_hz needs room — the
 * lowest goes first (the order in freq_table.h). */
static guint hold(const SkimFreqSlot *s, double freq_hz, gint64 now_us) {
  const gboolean here = ABS(s->freq_hz - freq_hz) <= SKIM_FREQ_BAND_HZ;
  const gboolean kept = skim_pane_log_len(s->log) >= SKIM_FREQ_BABBLE_CHARS &&
                        now_us - s->last_seen <= SKIM_FREQ_KEEP_US;
  return (here ? 2u : 0u) + (kept ? 1u : 0u);
}

SkimFreqSlot *skim_freq_table_get(SkimFreqTable *t, double freq_hz,
                                  double window_hz, gint64 now_us) {
  SkimFreqSlot *s = skim_freq_table_find(t, freq_hz, window_hz);
  if (!s) {
    if (t->slots->len >= t->max) {
      guint victim = 0, vhold = 0;
      for (guint i = 0; i < t->slots->len; i++) {
        const SkimFreqSlot *a = g_ptr_array_index(t->slots, i);
        const SkimFreqSlot *v = g_ptr_array_index(t->slots, victim);
        const guint ahold = hold(a, freq_hz, now_us);
        if (i == 0 || ahold < vhold ||
            (ahold == vhold && a->last_seen < v->last_seen)) {
          victim = i;
          vhold  = ahold;
        }
      }
      g_ptr_array_remove_index_fast(t->slots, victim);
    }
    s      = g_new0(SkimFreqSlot, 1);
    s->log = skim_pane_log_new();
    s->id  = t->next_id++;
    g_ptr_array_add(t->slots, s);
  }
  s->freq_hz   = freq_hz;
  s->last_seen = now_us;
  return s;
}

gboolean skim_freq_table_has(const SkimFreqTable *t, guint64 id) {
  for (guint i = 0; i < t->slots->len; i++) {
    const SkimFreqSlot *s = g_ptr_array_index(t->slots, i);
    if (s->id == id) { return TRUE; }
  }
  return FALSE;
}
