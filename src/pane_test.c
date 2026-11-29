/* skimmer-pane-test — offline gate for the phase B hybrid pane
 * (draft → final: the streamed neural reader owns a solid over's pane text,
 * v2's live draft shows until each word firms up).
 *
 *   - SkimPaneLog unit semantics: append / OPEN / SET / CLOSE / head trim,
 *     self-sync of a SET whose OPEN was lost, appends landing BEFORE an
 *     open over region.
 *   - CW word roles (the pane tints CQ / DE / 5NN / TU… by role): whole
 *     tokens only — a glued over or a call holding a keyword stays plain.
 *   - the frequency table the histories live in (gh#41): what leaves a full
 *     one, a band change replayed into a table the band before had filled,
 *     and the widget's mirror of an over whose slot left the table.
 *   - stream positions: push_pos/flush_pos text is bit-identical to read()
 *     and every committed char carries a monotone in-range run index.
 *   - the WHOLE offline pipeline (SKIM_CW_V2=1 + SKIM_CW_READER=blob):
 *     ops arrive, the reader's words commit mid-over (SETs), the over
 *     CLOSEs with the reader text, the composed pane equals it exactly
 *     once (no doubled draft, no newlines), runs are deterministic, the
 *     decode log carries the increments, and the station table is
 *     IDENTICAL with the reader off — nothing of the reader ever reaches
 *     the extractor.
 *
 * Part of skimmer-for-linux. GPL-3.0-or-later.
 */
#include <glib.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "engine/cw_reader.h"
#include "engine/cw_words.h"
#include "engine/decode.h"
#include "engine/freq_table.h"
#include "engine/pane_log.h"
#include "engine/pipeline.h"

static int checks, fails;

static void check(const char *what, gboolean ok) {
  checks++;
  if (!ok) { fails++; }
  printf("  %s %s\n", ok ? "PASS" : "FAIL", what);
}

/* --- SkimPaneLog units ----------------------------------------------------------- */

static void op(SkimPaneLog *pl, SkimPaneOpKind k, guint erase,
               const char *text, guint flen) {
  SkimPaneOp o = { k, erase, flen, (char *)text, NULL };
  skim_pane_log_apply(pl, &o);
}

static void run_pane_log_units(void) {
  printf("--- SkimPaneLog units ---\n");
  SkimPaneLog *pl = skim_pane_log_new();

  skim_pane_log_append(pl, "OLD ");
  skim_pane_log_append(pl, "CQ TE");                    /* the shown draft   */
  op(pl, SKIM_PANE_OP_OPEN, 5, "CQ TEST", 0);
  check("OPEN takes the draft back",
        strcmp(skim_pane_log_text(pl), "OLD CQ TEST") == 0);
  check("over region spans the new text", skim_pane_log_over_len(pl) == 7);

  op(pl, SKIM_PANE_OP_SET, 0, "CQ TEST OK1BR OK", 8);
  check("SET replaces the region",
        strcmp(skim_pane_log_text(pl), "OLD CQ TEST OK1BR OK") == 0);
  check("final prefix tracked", skim_pane_log_final_len(pl) == 8);

  skim_pane_log_append(pl, "[N]");                     /* neighbour slot     */
  check("append lands BEFORE the open region",
        strcmp(skim_pane_log_text(pl), "OLD [N]CQ TEST OK1BR OK") == 0);

  op(pl, SKIM_PANE_OP_CLOSE, 0, "CQ TEST OK1BR OK1BR", 19);
  check("CLOSE seals with the final text",
        strcmp(skim_pane_log_text(pl), "OLD [N]CQ TEST OK1BR OK1BR") == 0);
  check("no region after CLOSE", skim_pane_log_over_len(pl) == 0);

  skim_pane_log_append(pl, " X");
  check("append after CLOSE is plain",
        g_str_has_suffix(skim_pane_log_text(pl), "OK1BR X"));

  op(pl, SKIM_PANE_OP_SET, 0, "NEW", 3);               /* lost OPEN          */
  check("orphan SET self-syncs at the tail",
        g_str_has_suffix(skim_pane_log_text(pl), "OK1BR XNEW") &&
            skim_pane_log_over_len(pl) == 3);

  const gsize before = skim_pane_log_len(pl);
  skim_pane_log_trim_head(pl, 4);
  check("head trim keeps the region",
        skim_pane_log_len(pl) == before - 4 &&
            skim_pane_log_over_len(pl) == 3 &&
            g_str_has_suffix(skim_pane_log_text(pl), "NEW"));

  skim_pane_log_free(pl);
}

/* --- CW word roles ----------------------------------------------------------------
 * The pane tints protocol words by role. Whole tokens only: a glued over or
 * a callsign that merely contains a keyword must stay plain. */

static void run_word_role_units(void) {
  printf("--- CW word roles ---\n");
  check("CQ / TEST / QRZ call",
        skim_cw_word_role("CQ") == SKIM_CW_WORD_CALLING &&
            skim_cw_word_role("TEST") == SKIM_CW_WORD_CALLING &&
            skim_cw_word_role("QRZ") == SKIM_CW_WORD_CALLING);
  check("DE is its own role", skim_cw_word_role("DE") == SKIM_CW_WORD_DE);
  check("5NN / 599 / cut ENN report",
        skim_cw_word_role("5NN") == SKIM_CW_WORD_REPORT &&
            skim_cw_word_role("599") == SKIM_CW_WORD_REPORT &&
            skim_cw_word_role("ENN") == SKIM_CW_WORD_REPORT);
  check("TU / 73 / K / BK / KN / SK / AR close",
        skim_cw_word_role("TU") == SKIM_CW_WORD_CLOSING &&
            skim_cw_word_role("73") == SKIM_CW_WORD_CLOSING &&
            skim_cw_word_role("K") == SKIM_CW_WORD_CLOSING &&
            skim_cw_word_role("BK") == SKIM_CW_WORD_CLOSING &&
            skim_cw_word_role("KN") == SKIM_CW_WORD_CLOSING &&
            skim_cw_word_role("SK") == SKIM_CW_WORD_CLOSING &&
            skim_cw_word_role("AR") == SKIM_CW_WORD_CLOSING);
  check("a glued over is no keyword",
        skim_cw_word_role("CQTESTSF6W") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role("CQTEST") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role("TU5NN") == SKIM_CW_WORD_NONE);
  check("a call holding a keyword stays plain",
        skim_cw_word_role("DE1ABC") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role("SK5AA") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role("K1AR") == SKIM_CW_WORD_NONE);
  check("noise fragments R / E / T / EE carry no role",
        skim_cw_word_role("R") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role("E") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role("T") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role("EE") == SKIM_CW_WORD_NONE);
  check("empty and NULL are safe",
        skim_cw_word_role("") == SKIM_CW_WORD_NONE &&
            skim_cw_word_role(NULL) == SKIM_CW_WORD_NONE);
}

/* --- frequency table (gh#41) ------------------------------------------------------
 * What leaves a full table. Time is the test's own: a slot is seen when the
 * test says so. */

#define SEC   ((gint64)G_USEC_PER_SEC)
#define ROUTE 25.0

/* `chars` of text on a frequency at a time; the slot it went to. */
static SkimFreqSlot *say(SkimFreqTable *t, double hz, gint64 now, gsize chars) {
  SkimFreqSlot *s = skim_freq_table_get(t, hz, ROUTE, now);
  for (gsize i = 0; i < chars; i++) { skim_pane_log_append(s->log, "E"); }
  return s;
}

static void run_freq_table_units(void) {
  printf("--- frequency table ---\n");
  SkimFreqTable *t = skim_freq_table_new(8);
  const guint64 a = say(t, 14000000.0, 0, 3)->id;
  SkimFreqSlot *sa = skim_freq_table_get(t, 14000020.0, ROUTE, SEC);
  check("text 20 Hz off goes to the same slot, and the slot follows it",
        sa->id == a && sa->freq_hz == 14000020.0 && sa->last_seen == SEC);
  const guint64 b = say(t, 14000060.0, SEC, 3)->id;
  check("40 Hz off is another slot", b != a && skim_freq_table_len(t) == 2);
  SkimFreqSlot *near = skim_freq_table_find(t, 14000035.0, ROUTE);
  check("find takes the nearest slot in the window, none outside it",
        near && near->id == a &&
            !skim_freq_table_find(t, 14000100.0, ROUTE) &&
            skim_freq_table_has(t, a) && !skim_freq_table_has(t, 0));
  skim_freq_table_free(t);

  /* Three histories, then babble until the table is full — all on 20 m. */
  t = skim_freq_table_new(8);
  guint64 hist[3], bab[6];
  for (guint i = 0; i < 3; i++) {
    hist[i] = say(t, 14010000.0 + 1000.0 * i, i * SEC / 10,
                  SKIM_FREQ_BABBLE_CHARS)->id;
  }
  for (guint i = 0; i < 5; i++) {
    bab[i] = say(t, 14020000.0 + 1000.0 * i, (10 + i) * SEC, 4)->id;
  }
  bab[5] = say(t, 14030000.0, 20 * SEC, 4)->id;
  check("a full table gives up its oldest babble, not an older history",
        skim_freq_table_len(t) == 8 && !skim_freq_table_has(t, bab[0]) &&
            skim_freq_table_has(t, bab[1]) && skim_freq_table_has(t, hist[0]) &&
            skim_freq_table_has(t, hist[1]) && skim_freq_table_has(t, hist[2]));

  /* Nine minutes on: the third history is heard again. Eleven minutes on
   * the other two count as babble, and they are the oldest of it. */
  say(t, 14012000.0, 9 * 60 * SEC, 4);
  say(t, 14031000.0, 11 * 60 * SEC, 4);
  say(t, 14032000.0, 11 * 60 * SEC + 1, 4);
  check("a history not heard for ten minutes goes like babble, oldest first",
        !skim_freq_table_has(t, hist[0]) && !skim_freq_table_has(t, hist[1]) &&
            skim_freq_table_has(t, bab[1]));
  say(t, 14033000.0, 11 * 60 * SEC + 2, 4);
  check("a history heard since stays, babble goes",
        skim_freq_table_has(t, hist[2]) && !skim_freq_table_has(t, bab[1]));
  skim_freq_table_free(t);

  /* Another band: 15 m was there first (two babble slots, the oldest in the
   * table), then 20 m filled the rest with histories and babble. Back on
   * 15 m, 20 m gives the room — its babble first, then its histories — and
   * 15 m's own slots stay, old as they are. */
  t = skim_freq_table_new(8);
  const guint64 old15a = say(t, 21010000.0, 0, 4)->id;
  const guint64 old15b = say(t, 21011000.0, 1, 4)->id;
  guint64 h20[3], b20[3];
  for (guint i = 0; i < 3; i++) {
    h20[i] = say(t, 14010000.0 + 1000.0 * i, (100 + i) * SEC,
                 SKIM_FREQ_BABBLE_CHARS)->id;
  }
  for (guint i = 0; i < 3; i++) {
    b20[i] = say(t, 14020000.0 + 1000.0 * i, (200 + i) * SEC, 4)->id;
  }
  for (guint i = 0; i < 3; i++) { say(t, 21020000.0 + 1000.0 * i, (300 + i) * SEC, 4); }
  check("the band that was left gives up its babble first",
        !skim_freq_table_has(t, b20[0]) && !skim_freq_table_has(t, b20[1]) &&
            !skim_freq_table_has(t, b20[2]) && skim_freq_table_has(t, h20[0]) &&
            skim_freq_table_has(t, h20[1]) && skim_freq_table_has(t, h20[2]));
  say(t, 21023000.0, 303 * SEC, 4);
  check("then its histories, though heard later than this band's oldest slot",
        !skim_freq_table_has(t, h20[0]) && skim_freq_table_has(t, h20[1]) &&
            skim_freq_table_has(t, old15a) && skim_freq_table_has(t, old15b));
  skim_freq_table_free(t);
}

/* A band change replayed into a full table — the afternoon of 2026-11-28 in
 * numbers of its size: 1024 slots, 859 of them 20 m histories heard in the
 * last nine minutes, the rest 20 m babble. Then ten minutes of 15 m: 150
 * running stations (three words two seconds apart, eight seconds of
 * listening) among 20 noise bursts a second over 1250 frequencies — more
 * than the table holds, so slots keep leaving for the whole ten minutes.
 * Under the rule before gh#41 the 150 shared 165 slots with the bursts and
 * no station kept a history; here none may lose its slot even once. */
static void run_band_change_replay(void) {
  printf("--- band change into a full table ---\n");
  enum { SLOTS = 1024, HIST20 = 859, STATIONS = 150, MINUTES = 10, BURSTS = 20 };
  SkimFreqTable *t = skim_freq_table_new(SLOTS);
  const gint64 t0 = 3 * 60 * 60 * SEC;         /* three hours into the session */
  for (guint i = 0; i < SLOTS; i++) {
    const gint64 seen = t0 - (gint64)(i % 540) * SEC;
    say(t, 14000000.0 + 60.0 * i, seen, i < HIST20 ? 600 : 4);
  }
  check("the table is full of 20 m", skim_freq_table_len(t) == SLOTS);

  guint64 id[STATIONS] = { 0 };
  gsize   sent[STATIONS] = { 0 };
  guint   lost = 0, minted = 0, hist20_at_165 = 0;
  guint32 rnd = 20261128u;
  for (guint sec = 0; sec < MINUTES * 60; sec++) {
    const gint64 now = t0 + (gint64)(1 + sec) * SEC;
    for (guint k = 0; k < STATIONS + BURSTS; k++) {
      double hz;
      gsize  chars;
      if (k < STATIONS) {
        const guint phase = (sec + k) % 12;    /* 0, 2, 4: a word; else rx     */
        if (phase > 4 || (phase & 1)) { continue; }
        hz    = 21000000.0 + 400.0 * k;
        chars = 8;
      } else {
        rnd   = rnd * 1664525u + 1013904223u;
        hz    = 21000100.0 + 400.0 * ((rnd >> 8) % 250) + 50.0 * ((rnd >> 20) % 5);
        chars = 1;
      }
      const gboolean fresh = !skim_freq_table_find(t, hz, ROUTE);
      SkimFreqSlot *s = say(t, hz, now + k, chars);
      if (k < STATIONS) {
        if (id[k] && id[k] != s->id) { lost++; }
        id[k] = s->id;
        sent[k] += chars;
      }
      if (fresh && ++minted == SLOTS - HIST20) {
        /* 15 m has taken exactly the room 20 m's babble held */
        for (guint i = 0; i < HIST20; i++) {
          SkimFreqSlot *h = skim_freq_table_find(t, 14000000.0 + 60.0 * i, 1.0);
          if (h && skim_pane_log_len(h->log) >= SKIM_FREQ_BABBLE_CHARS) { hist20_at_165++; }
        }
      }
    }
  }
  gboolean whole = TRUE;
  for (guint i = 0; i < STATIONS; i++) {
    SkimFreqSlot *s = skim_freq_table_find(t, 21000000.0 + 400.0 * i, 1.0);
    if (!s || skim_pane_log_len(s->log) != sent[i] || sent[i] < 1000) { whole = FALSE; }
  }
  printf("    station slots lost: %u; slots made on 15 m: %u; 20 m histories left "
         "when 15 m had taken the room of 20 m's babble: %u\n",
         lost, minted, hist20_at_165);
  check("no running station on the new band loses its slot", lost == 0);
  check("each holds every word it sent", whole);
  check("the table stays at its cap", skim_freq_table_len(t) == SLOTS);
  check("the band that was left kept its histories until its babble was gone",
        hist20_at_165 == HIST20);
  skim_freq_table_free(t);
}

/* --- the widget's mirror of an over -----------------------------------------------
 * The app's pane as a string, driven the way main.c drives its text buffer:
 * text lands before the live region, an over op takes back what
 * skim_pane_mirror_take says and sets its own text at the tail. */

typedef struct {
  SkimFreqTable *t;
  GString       *w;           /* what the pane reads                        */
  gsize          over;        /* its live region                            */
  guint64        owner;       /* the slot that put the region there         */
  gint64         now;
} Pane;

static void pane_text(Pane *p, double hz, const char *text) {
  SkimFreqSlot *s = skim_freq_table_get(p->t, hz, ROUTE, ++p->now);
  skim_pane_log_append(s->log, text);
  g_string_insert(p->w, (gssize)(p->w->len - p->over), text);
}

static void pane_over(Pane *p, double hz, SkimPaneOpKind k, const char *text) {
  SkimFreqSlot *s = skim_freq_table_get(p->t, hz, ROUTE, ++p->now);
  const gsize before = skim_pane_log_over_len(s->log);
  const SkimPaneOp o = { k, 0, 0, (char *)text, NULL };
  skim_pane_log_apply(s->log, &o);
  const gboolean orphan = p->over > 0 && p->owner != s->id &&
                          !skim_freq_table_has(p->t, p->owner);
  const gsize del = skim_pane_mirror_take(&o, p->w->len, p->over, before, orphan);
  g_string_truncate(p->w, p->w->len - del);
  g_string_append(p->w, text);
  p->over  = k == SKIM_PANE_OP_CLOSE ? 0 : strlen(text);
  p->owner = s->id;
}

/* Enough bursts elsewhere on the band that every slot in the table is newer
 * than anything said before — the station's slot is gone. */
static void pane_crowd(Pane *p, guint slots) {
  static double hz = 14100000.0;
  for (guint i = 0; i < slots; i++, hz += 100.0) {
    skim_pane_log_append(skim_freq_table_get(p->t, hz, ROUTE, ++p->now)->log, "E");
  }
}

/* One over the way DeepCW streams it: the draft grows a char at a time
 * (OPEN, then SETs); a word commits one word late — as text, the region
 * keeps the rest; the end commits what is left and closes the region empty.
 * `evict_at` = the step before which the station's slot leaves the table
 * (steps count every text and every op; 0 = never). */
static char *pane_play(const char *phrase, guint repeats, guint evict_at) {
  enum { SLOTS = 4 };
  Pane p = { skim_freq_table_new(SLOTS), g_string_new(NULL), 0, 0, 0 };
  const double hz = 14025000.0;
  guint step = 0;
#define STEP() do { if (++step == evict_at) { pane_crowd(&p, SLOTS); } } while (0)
  for (guint r = 0; r < repeats; r++) {
    const gsize n = strlen(phrase);
    gsize done = 0, word = 0;                    /* committed; end of the word
                                                  * waiting for the next one   */
    gboolean open = FALSE;
    for (gsize i = 0; i < n; i++) {
      if (phrase[i] == ' ' && word > done) {     /* the word before commits    */
        char *txt = g_strndup(phrase + done, word - done);
        STEP();
        pane_text(&p, hz, txt);
        g_free(txt);
        done = word;
      }
      if (phrase[i] == ' ') { word = i + 1; }
      char *reg = g_strndup(phrase + done, i + 1 - done);
      STEP();
      pane_over(&p, hz, open ? SKIM_PANE_OP_SET : SKIM_PANE_OP_OPEN, reg);
      g_free(reg);
      open = TRUE;
    }
    STEP();
    pane_text(&p, hz, phrase + done);
    STEP();
    pane_over(&p, hz, SKIM_PANE_OP_CLOSE, "");
  }
#undef STEP
  skim_freq_table_free(p.t);
  return g_string_free(p.w, FALSE);
}

static void run_pane_mirror_units(void) {
  printf("--- the widget's mirror of an over ---\n");
  const char *phrase = "CQ TEST OK1BR OK1BR TEST ";
  char *want = g_strdup_printf("%s%s%s", phrase, phrase, phrase);
  char *kept = pane_play(phrase, 3, 0);
  check("slot kept: the pane reads each over once", strcmp(kept, want) == 0);
  g_free(kept);

  /* The slot leaves the table before every step in turn: before a SET,
   * before the text of a committing word (the slot comes back by that text,
   * the SET behind it finds a slot that is no longer new), before the CLOSE. */
  guint steps = 0, bad = 0;
  for (guint at = 1; at <= 200; at++) {
    char *got = pane_play(phrase, 3, at);
    if (strcmp(got, want) != 0) {
      if (!bad) { printf("    evicted before step %u: |%s|\n", at, got); }
      bad++;
    }
    g_free(got);
    steps++;
  }
  printf("    slot evicted before each of %u steps: %u wrong\n", steps, bad);
  check("slot gone at any step: the pane still reads each over once", bad == 0);
  g_free(want);

  /* Two slots the pane routes at once (no station fixed yet): the region of
   * a neighbour that still has its slot is not this slot's to take back. */
  Pane p = { skim_freq_table_new(4), g_string_new(NULL), 0, 0, 0 };
  pane_over(&p, 14025000.0, SKIM_PANE_OP_OPEN, "CQ DX");
  pane_over(&p, 14025040.0, SKIM_PANE_OP_SET, "TU");
  check("a living neighbour's region stays", strcmp(p.w->str, "CQ DXTU") == 0);
  pane_crowd(&p, 4);
  pane_over(&p, 14025000.0, SKIM_PANE_OP_SET, "CQ DX DE");
  check("a region whose slot is gone is replaced whole",
        strcmp(p.w->str, "CQ DXCQ DX DE") == 0);
  const SkimPaneOp open = { SKIM_PANE_OP_OPEN, 3, 0, (char *)"", NULL };
  check("OPEN takes the shown draft and an unsealed region, never more than is shown",
        skim_pane_mirror_take(&open, 20, 5, 0, FALSE) == 8 &&
            skim_pane_mirror_take(&open, 6, 5, 0, FALSE) == 6);
  skim_freq_table_free(p.t);
  g_string_free(p.w, TRUE);
}

/* --- stream positions -------------------------------------------------------------
 * Perfectly timed runs for a short text; the v3 blob must stream the same
 * chars read() produces, each with a sane, monotone run index. */

static const struct { char c; const char *m; } MORSE[] = {
  {'A',".-"},   {'B',"-..."}, {'C',"-.-."}, {'D',"-.."},  {'E',"."},
  {'F',"..-."}, {'G',"--."},  {'H',"...."}, {'I',".."},   {'J',".---"},
  {'K',"-.-"},  {'L',".-.."}, {'M',"--"},   {'N',"-."},   {'O',"---"},
  {'P',".--."}, {'Q',"--.-"}, {'R',".-."},  {'S',"..."},  {'T',"-"},
  {'U',"..-"},  {'V',"...-"}, {'W',".--"},  {'X',"-..-"}, {'Y',"-.--"},
  {'Z',"--.."},
  {'0',"-----"},{'1',".----"},{'2',"..---"},{'3',"...--"},{'4',"....-"},
  {'5',"....."},{'6',"-...."},{'7',"--..."},{'8',"---.."},{'9',"----."},
};

static const char *morse_of(char c) {
  for (guint i = 0; i < G_N_ELEMENTS(MORSE); i++) {
    if (MORSE[i].c == c) { return MORSE[i].m; }
  }
  return NULL;
}

/* text → alternating key/duration runs at `dit` ms. */
static void runs_of(const char *text, double dit, GArray *key, GArray *dur) {
  const gboolean t = TRUE, f = FALSE;
  for (const char *p = text; *p; p++) {
    if (*p == ' ') {
      if (dur->len) {                            /* extend the last gap      */
        double *d = &g_array_index(dur, double, dur->len - 1);
        *d = 7.0 * dit;
      }
      continue;
    }
    const char *m = morse_of(*p);
    if (!m) { continue; }
    for (const char *e = m; *e; e++) {
      const double dm = (*e == '-' ? 3.0 : 1.0) * dit;
      const double dg = (e[1] ? 1.0 : 3.0) * dit;
      g_array_append_val(key, t);
      g_array_append_val(dur, dm);
      g_array_append_val(key, f);
      g_array_append_val(dur, dg);
    }
  }
}

int main(void) {
  printf("=== decode pane gate (SkimPaneLog units) ===\n");
  run_pane_log_units();
  run_word_role_units();
  run_freq_table_units();
  run_band_change_replay();
  run_pane_mirror_units();
  printf("=== %d checks, %d failures ===\n", checks, fails);
  return fails ? 1 : 0;
}
