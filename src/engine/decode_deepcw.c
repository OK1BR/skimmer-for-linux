/* decode_deepcw.c — DeepCW neural CW backend (see decode_deepcw.h).
 *
 * Per channel: complex baseband (250 Hz for the CW bank) → 20-point Hann
 * DFT every 4 samples (80 ms window, 16 ms hop — the model was trained on
 * 80 ms / 15 ms; the 6.7 % time stretch sits well inside its speed range,
 * offline-verified 15–35 WPM) → the ±5 bins (±62.5 Hz, the channel) kept
 * per frame in a ring → on the channel's tick: gate (keyed line over the
 * floor) → the tile the loaded model asks for (dcw_tile: 65 bins with the
 * channel's at 27..37, or the narrow model's 3 around the line; scaled to
 * the window's peak or to its noise level; log1p) → one model run →
 * greedy CTC → commit rule → text out through process().
 *
 * Part of skimmer-for-linux. GPL-3.0-or-later.
 */
#include "decode_deepcw.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ort_shim.h"

/* Model contract (deepcw-engine <model>.json, read beside the model file —
 * DcwModel below): up to 65 bins × 12.5 Hz, classes 0..41, blank 41,
 * space 40. */
#define DCW_BINS      65              /* the widest tile a model may ask   */
#define DCW_KEEP      11              /* channel bins −5..+5              */
#define DCW_HALF      5
#define DCW_CLASSES   42
#define DCW_BLANK     41
#define DCW_SPACE     40
#define DCW_BIN_HZ    12.5
#define DCW_PEAK_MAG  30.0f           /* peak → log1p ≈ 3.4 (training range)*/

static const char DCW_CHARS[DCW_CLASSES] = ",./0123456789?ABCDEFGHIJKLMNOPQRSTUVWXYZ ";

/* Tunables (env, read once). Seconds unless noted. */
typedef struct {
  double win_s;      /* ring length = max pending audio         (10)     */
  double tick_s;     /* inference cadence per channel           (1.6)    */
  double tail_s;     /* tail guard: no commit closer to the end (1.5)    */
  double minconf_s;  /* no commit inside the first seconds      (2.0)    */
  double gate_db;    /* line over floor to run inference        (6)      */
  int    threads;    /* ONNX Runtime intra-op threads           (4)      */
  double space_p;    /* min posterior for a word gap to count   (0 = off)*/
  gboolean sync;     /* SKIM_DEEPCW_SYNC=1: inference inline (replays)   */
  int    workers;    /* async inference threads                 (2)      */
  int    batch;      /* windows per model run on a worker      (32)      */
  int    debug;      /* SKIM_DEEPCW_DEBUG: 1 = ticks, 2 = + frames      */
  gboolean draft;    /* SKIM_DEEPCW_DRAFT (1): gray draft tail in the pane */
  double draft_min_s;/* SKIM_DEEPCW_DRAFT_MIN (0.384): no draft closer to the
                      * window end — the model's reading there is mostly
                      * wrong (80 m fixture: 11–44 % right under 384 ms,
                      * 71 % at 384–512, ≥ 85 % beyond)                    */
  double draft_p;    /* SKIM_DEEPCW_DRAFT_P (0.9): min posterior of a draft
                      * spike; with the distance bar → 98 % right         */
  gboolean flush;    /* SKIM_DEEPCW_FLUSH (1): a TX hold commits the tail guard
                      * instead of dropping it, and closes the word (gh#18);
                      * 0 = the behaviour before, for A/B replays           */
  double flush_pad_s;/* SKIM_DEEPCW_FLUSH_PAD (0.5): dead air appended to the
                      * flush window — the band IS dead for us from here on,
                      * and the model wants right context for the last char */
  double flush_quiet;/* SKIM_DEEPCW_FLUSH_QUIET (6): dits of silence at the
                      * live end that prove the last word whole; under it the
                      * flush stops at the last word gap (a call cut mid-word
                      * by the operator's TX must not validate: OH2X / OH2XX) */
  double flush_p;    /* SKIM_DEEPCW_FLUSH_P (0.5): min posterior of every spike
                      * of the last flushed word inside the tail guard      */
  double flush_k;    /* SKIM_DEEPCW_FLUSH_K (4): line over the noise beside it
                      * that counts as keyed in the silence test            */
  double only_lo, only_hi; /* SKIM_DEEPCW_ONLY="lo-hi" kHz: inference only on
                      * channels inside (measurement runs on the CPU)       */
  char **gap_words;  /* SKIM_DEEPCW_GAP_WORDS: short words/prosigns that
                      * keep a weak gap before them (a 1–2 char RIGHT piece
                      * that is one of these is a word, not a torn tail)  */
} DcwTune;

static DcwTune g_tune;
static gsize   g_tune_once;
static FILE   *g_taildump;   /* SKIM_DEEPCW_TAILDUMP=<file>: measurement */
static double  g_dump_hz;    /* channel label for the tail dump           */

static double env_d(const char *name, double dflt) {
  const char *v = g_getenv(name);
  return v && v[0] ? g_ascii_strtod(v, NULL) : dflt;
}

static void tune_init(void) {
  if (g_once_init_enter(&g_tune_once)) {
    g_tune.win_s     = env_d("SKIM_DEEPCW_WIN", 10.0);
    g_tune.tick_s    = env_d("SKIM_DEEPCW_TICK", 0.0);   /* 0 = by device */
    g_tune.tail_s    = env_d("SKIM_DEEPCW_TAIL", 1.0);
    g_tune.minconf_s = env_d("SKIM_DEEPCW_MINCONF", 2.0);
    g_tune.gate_db   = env_d("SKIM_DEEPCW_GATE_DB", 6.0);
    g_tune.threads   = (int)env_d("SKIM_DEEPCW_THREADS", 4);
    g_tune.space_p   = env_d("SKIM_DEEPCW_SPACE_P", 0.8);
    g_tune.sync      = env_d("SKIM_DEEPCW_SYNC", 0) != 0;
    g_tune.workers   = CLAMP((int)env_d("SKIM_DEEPCW_WORKERS", 2), 1, 8);
    g_tune.batch     = CLAMP((int)env_d("SKIM_DEEPCW_BATCH", 32), 1, 256);
    g_tune.debug     = (int)env_d("SKIM_DEEPCW_DEBUG", 0);
    g_tune.draft     = env_d("SKIM_DEEPCW_DRAFT", 1) != 0;
    g_tune.draft_min_s = env_d("SKIM_DEEPCW_DRAFT_MIN", 0.384);
    g_tune.draft_p   = env_d("SKIM_DEEPCW_DRAFT_P", 0.9);
    g_tune.flush       = env_d("SKIM_DEEPCW_FLUSH", 1) != 0;
    g_tune.flush_pad_s = env_d("SKIM_DEEPCW_FLUSH_PAD", 0.5);
    g_tune.flush_quiet = env_d("SKIM_DEEPCW_FLUSH_QUIET", 6.0);
    g_tune.flush_k     = env_d("SKIM_DEEPCW_FLUSH_K", 4.0);
    g_tune.flush_p     = env_d("SKIM_DEEPCW_FLUSH_P", 0.5);
    {
      const char *only = g_getenv("SKIM_DEEPCW_ONLY");
      const char *dash = only ? strchr(only, '-') : NULL;
      if (dash) {
        g_tune.only_lo = g_ascii_strtod(only, NULL) * 1000.0;
        g_tune.only_hi = g_ascii_strtod(dash + 1, NULL) * 1000.0;
      }
    }
    {
      const char *gw = g_getenv("SKIM_DEEPCW_GAP_WORDS");
      g_tune.gap_words = g_strsplit(gw && gw[0] ? gw
          : "K R CQ DE TU 73 88 GL GM GA GE GN KN SK AR BK UR ES DX RR", " ", -1);
    }
    {
      const char *td = g_getenv("SKIM_DEEPCW_TAILDUMP");
      if (td && td[0]) { g_taildump = fopen(td, "w"); }
    }
    g_once_init_leave(&g_tune_once, 1);
  }
}

/* ---- runtime + model: one session per process --------------------------- */
/* The session is refcounted: workers hold a ref for the duration of a
 * model run, so a reset (device change) can drop the global ref at any
 * time and the last user frees it. */
/* What the model file asks of its caller (SkimDeepcwModel, decode_deepcw.h)
 * rides with the session. Without a metadata file the contract is the one
 * of the first published model. */
typedef SkimDeepcwModel DcwModel;
static const DcwModel DCW_MODEL_V1 = { DCW_BINS, 1, FALSE, 0.9 };

typedef struct { SkimOrtSession *s; gint refs; DcwModel m; } DcwSess;

static GMutex          g_lock;
static SkimOrt        *g_ort;
static DcwSess        *g_cur;           /* under g_lock                   */
static GError         *g_load_err;
static gboolean        g_tried;
static char           *g_rt_info;
static char           *g_model_info;    /* file name + contract, for the UI */
static char           *g_device;        /* set_device(); NULL = env/cpu   */
static char           *g_model_file;    /* set_model(); NULL = the strongest
                                         * model installed                 */

static DcwSess *sess_acquire(void) {
  g_mutex_lock(&g_lock);
  DcwSess *c = g_cur;
  if (c) { g_atomic_int_inc(&c->refs); }
  g_mutex_unlock(&g_lock);
  return c;
}

static void sess_release(DcwSess *c) {
  if (c && g_atomic_int_dec_and_test(&c->refs)) {
    skim_ort_session_free(c->s);
    g_free(c);
  }
}

void skim_decode_deepcw_set_device(const char *device) {
  g_mutex_lock(&g_lock);
  g_free(g_device);
  g_device = device && device[0] ? g_ascii_strdown(device, -1) : NULL;
  g_mutex_unlock(&g_lock);
}

void skim_decode_deepcw_reset(void) {
  g_mutex_lock(&g_lock);
  DcwSess *old = g_cur;
  g_cur = NULL;
  g_tried = FALSE;
  g_clear_error(&g_load_err);
  g_clear_pointer(&g_rt_info, g_free);
  g_clear_pointer(&g_model_info, g_free);
  g_mutex_unlock(&g_lock);
  sess_release(old);
}

char *skim_decode_deepcw_models_dir(void) {
  return g_build_filename(g_get_user_data_dir(), "skimmer-for-linux",
                          "models", "deepcw", NULL);
}

void skim_decode_deepcw_set_model(const char *file) {
  g_mutex_lock(&g_lock);
  g_free(g_model_file);
  g_model_file = file && file[0] ? g_strdup(file) : NULL;
  g_mutex_unlock(&g_lock);
}

/* g_lock held, or a caller that passes its own file. */
static char *model_path_for(const char *file) {
  const char *env = g_getenv("SKIM_DEEPCW_MODEL");
  if (env && env[0]) { return g_strdup(env); }
  return skim_decode_deepcw_resolve_model(NULL, file);
}

char *skim_decode_deepcw_model_path(void) {
  g_mutex_lock(&g_lock);
  char *file = g_strdup(g_model_file);
  g_mutex_unlock(&g_lock);
  char *path = model_path_for(file);
  g_free(file);
  return path;
}

/* ---- the models a machine has -------------------------------------------- */
/* Strongest first: upstream calls the 65-bin file "the DeepCW model" and
 * the narrow one "a faster, narrow-band model for multi-channel decoding";
 * on synthetic stations (docs/DEEPCW.md, gh#42) v2 standard reads about
 * 2 dB deeper than the first model and the narrow one half a dB behind it. */
static void model_classify(const SkimDeepcwModel *m, int *rank, const char **kind) {
  if (m->bins == DCW_BINS && m->stride == 2 && m->noise_norm) {
    *rank = 0; *kind = "v2 standard";
  } else if (m->bins < DCW_KEEP && m->noise_norm) {
    *rank = 1; *kind = "v2 narrow";
  } else if (m->bins == DCW_BINS && m->stride == 1 && !m->noise_norm) {
    *rank = 2; *kind = "v1";
  } else {
    *rank = 3; *kind = "other";
  }
}

static void model_file_free(gpointer p) {
  SkimDeepcwModelFile *f = p;
  g_free(f->file);
  g_free(f->path);
  g_free(f);
}

static gint model_file_cmp(gconstpointer a, gconstpointer b) {
  const SkimDeepcwModelFile *x = *(SkimDeepcwModelFile *const *)a;
  const SkimDeepcwModelFile *y = *(SkimDeepcwModelFile *const *)b;
  return x->rank != y->rank ? x->rank - y->rank : strcmp(x->file, y->file);
}

GPtrArray *skim_decode_deepcw_models(const char *dir) {
  char *d = dir ? g_strdup(dir) : skim_decode_deepcw_models_dir();
  GPtrArray *a = g_ptr_array_new_with_free_func(model_file_free);
  GDir *gd = g_dir_open(d, 0, NULL);
  const char *name;
  while (gd && (name = g_dir_read_name(gd)) != NULL) {
    if (!g_str_has_suffix(name, ".onnx")) continue;
    char *path = g_build_filename(d, name, NULL);
    SkimDeepcwModel mc;
    if (!g_file_test(path, G_FILE_TEST_IS_REGULAR) ||
        !skim_decode_deepcw_model_contract(path, &mc, NULL)) {
      g_free(path);                      /* not a model this backend can feed */
      continue;
    }
    SkimDeepcwModelFile *f = g_new0(SkimDeepcwModelFile, 1);
    f->file = g_strdup(name);
    f->path = path;
    f->contract = mc;
    model_classify(&mc, &f->rank, &f->kind);
    g_ptr_array_add(a, f);
  }
  if (gd) { g_dir_close(gd); }
  g_ptr_array_sort(a, model_file_cmp);
  g_free(d);
  return a;
}

char *skim_decode_deepcw_resolve_model(const char *dir, const char *file) {
  char *d = dir ? g_strdup(dir) : skim_decode_deepcw_models_dir();
  char *path = NULL;
  GPtrArray *a = skim_decode_deepcw_models(d);
  for (guint i = 0; file && file[0] && i < a->len; i++) {
    const SkimDeepcwModelFile *f = g_ptr_array_index(a, i);
    if (strcmp(f->file, file) == 0) { path = g_strdup(f->path); break; }
  }
  if (!path && a->len) {
    path = g_strdup(((const SkimDeepcwModelFile *)g_ptr_array_index(a, 0))->path);
  }
  /* nothing installed: where upstream's model.onnx goes (the error names it) */
  if (!path) { path = g_build_filename(d, "model.onnx", NULL); }
  g_ptr_array_free(a, TRUE);
  g_free(d);
  return path;
}

/* One number / one string of the flat metadata object (no JSON parser in
 * the GLib-only engine; the keys are unique in the file). */
static gboolean meta_num(const char *json, const char *key, double *v) {
  char *pat = g_strdup_printf("\"%s\"", key);
  const char *p = strstr(json, pat);
  g_free(pat);
  if (!p) return FALSE;
  p = strchr(p + strlen(key) + 2, ':');
  if (!p) return FALSE;
  char *end = NULL;
  const double x = g_ascii_strtod(p + 1, &end);
  if (end == p + 1) return FALSE;
  *v = x;
  return TRUE;
}

static char *meta_str(const char *json, const char *key) {
  char *pat = g_strdup_printf("\"%s\"", key);
  const char *p = strstr(json, pat);
  g_free(pat);
  if (!p) return NULL;
  p = strchr(p + strlen(key) + 2, ':');
  const char *a = p ? strchr(p, '"') : NULL;
  const char *b = a ? strchr(a + 1, '"') : NULL;
  return b ? g_strndup(a + 1, (gsize)(b - a - 1)) : NULL;
}

gboolean skim_decode_deepcw_model_contract(const char *model, SkimDeepcwModel *m,
                                           GError **error) {
  *m = DCW_MODEL_V1;
  char *path = g_strconcat(model, ".json", NULL);
  char *json = NULL;
  const gboolean have = g_file_get_contents(path, &json, NULL, NULL);
  g_free(path);
  if (!have) return TRUE;
  gboolean ok = TRUE;
  double v;
  if (meta_num(json, "spectrogram_frequency_bins", &v)) { m->bins = (guint)v; }
  if (meta_num(json, "output_time_stride", &v)) { m->stride = (guint)v; }
  if (meta_num(json, "noise_level_quantile", &v)) { m->noise_q = v; }
  char *norm = meta_str(json, "normalization");
  if (norm && g_str_has_prefix(norm, "noise_q") && g_str_has_suffix(norm, "_log1p")) {
    m->noise_norm = TRUE;
  } else if (norm && strcmp(norm, "log1p") != 0) {
    g_set_error(error, SKIM_ORT_ERROR, 11, "model normalization '%s' is not known", norm);
    ok = FALSE;
  }
  g_free(norm);
  double classes = DCW_CLASSES, blank = DCW_BLANK, sr = 3200, fft = 256, hop = 48;
  meta_num(json, "num_classes", &classes);
  meta_num(json, "blank_index", &blank);
  meta_num(json, "sample_rate", &sr);
  meta_num(json, "fft_length", &fft);
  meta_num(json, "hop_length", &hop);
  if (ok && ((int)classes != DCW_CLASSES || (int)blank != DCW_BLANK ||
             fabs(sr / fft - DCW_BIN_HZ) > 1e-9 || fabs(hop / sr - 0.015) > 1e-9 ||
             m->bins < 1 || m->bins > DCW_BINS || m->bins % 2 == 0 ||
             m->stride < 1 || m->stride > 8 || m->noise_q <= 0.0 || m->noise_q >= 1.0)) {
    g_set_error(error, SKIM_ORT_ERROR, 11,
                "model metadata is outside what this backend feeds "
                "(%u bins, stride %u, %d classes, blank %d, %.2f Hz bins, %.1f ms hop)",
                m->bins, m->stride, (int)classes, (int)blank, sr / fft, 1e3 * hop / sr);
    ok = FALSE;
  }
  g_free(json);
  return ok;
}

static gboolean ensure_session(GError **error) {
  tune_init();
  g_mutex_lock(&g_lock);
  if (!g_tried) {
    g_tried = TRUE;
    char *model = model_path_for(g_model_file);
    if (!g_file_test(model, G_FILE_TEST_IS_REGULAR)) {
      g_set_error(&g_load_err, SKIM_ORT_ERROR, 10,
                  "model file not found: %s", model);
    } else {
      DcwModel mc;
      const gboolean contract = skim_decode_deepcw_model_contract(model, &mc, &g_load_err);
      if (contract && !g_ort) { g_ort = skim_ort_open(NULL, &g_load_err); }
      if (contract && g_ort) {
        const char *envdev = g_getenv("SKIM_DEEPCW_DEVICE");
        const char *dev = g_device ? g_device
                        : (envdev && envdev[0] ? envdev : "cpu");
        SkimOrtSession *ss = skim_ort_session_new(g_ort, model, g_tune.threads,
                                                  dev, &g_load_err);
        if (ss) {
          g_cur = g_new0(DcwSess, 1);
          g_cur->s = ss;
          g_cur->refs = 1;
          g_cur->m = mc;
          g_rt_info = g_strdup_printf("%s via %s, %s", skim_ort_version(g_ort),
                                      skim_ort_library(g_ort),
                                      skim_ort_session_device(ss));
          {
            char *base = g_path_get_basename(model);
            int rank; const char *kind;
            model_classify(&mc, &rank, &kind);
            g_model_info = g_strdup_printf("%s — %s (%u bins, a row per %u hop%s, %s)",
                                           base, kind, mc.bins, mc.stride,
                                           mc.stride > 1 ? "s" : "",
                                           mc.noise_norm ? "noise-normalised"
                                                         : "peak-normalised");
            g_free(base);
          }
          g_message("deepcw: ONNX Runtime %s, model %s (%u bins, a frame per "
                    "%u hop%s, %s), in '%s' out '%s', %d threads, batch %d",
                    g_rt_info, model, mc.bins, mc.stride, mc.stride > 1 ? "s" : "",
                    mc.noise_norm ? "noise-normalised" : "peak-normalised",
                    skim_ort_session_input_name(ss),
                    skim_ort_session_output_name(ss), g_tune.threads,
                    g_tune.batch);
        }
      }
    }
    g_free(model);
  }
  const gboolean ok = g_cur != NULL;
  if (!ok && error && g_load_err) { *error = g_error_copy(g_load_err); }
  g_mutex_unlock(&g_lock);
  return ok;
}

gboolean skim_decode_deepcw_available(GError **error) {
  return ensure_session(error);
}

const char *skim_decode_deepcw_runtime_info(void) { return g_rt_info; }
const char *skim_decode_deepcw_model_info(void) { return g_model_info; }

/* ---- the commit rule (pure) ---------------------------------------------- */
typedef struct { guint8 cls; guint64 t; float p; } Spike;

/* Greedy CTC collapse of logp[T][42]: one Spike per emitted character at
 * the frame where its run starts, p = posterior there. A model that emits
 * one row per `stride` hops has its rows mapped back onto the hop frames
 * everything else counts in. */
static GArray *ctc_collapse(const float *logp, guint T, guint stride, guint64 w0) {
  GArray *a = g_array_new(FALSE, FALSE, sizeof(Spike));
  int prev = -1;
  for (guint t = 0; t < T; t++) {
    const float *row = logp + (gsize)t * DCW_CLASSES;
    int best = 0;
    for (int c = 1; c < DCW_CLASSES; c++) { if (row[c] > row[best]) best = c; }
    if (best == DCW_BLANK) { prev = -1; continue; }
    if (best != prev) {
      Spike s = { (guint8)best, w0 + (guint64)t * stride, expf(row[best]) };
      if (g_tune.debug > 2 && best == DCW_SPACE) {
        g_printerr("deepcw: space p=%.2f at %" G_GUINT64_FORMAT "\n", s.p, s.t);
      }
      g_array_append_val(a, s);
    }
    prev = best;
  }
  return a;
}

/* A word gap the model is unsure about (posterior < space_p) is more often
 * a torn fist than a gap — but only where it would tear a SHORT TAIL off
 * a token: "OK2B TK" → OK2BTK, "OK1C Z" → OK1CZ (80 m fixture: both
 * halves validated as calls and the panadapter would have shown OK2B),
 * while "TEST TA5ARU" with a weak gap stays two words — dropping every
 * weak gap fused weak stations' text and lost TA5ARU on 20 m. The left
 * piece must be a token body (≥ 3 chars): a short LEFT piece is a word —
 * DE, CQ, TU, K, R, 73 — and gluing it ate a third of the real word gaps
 * on the 80 m fixture ("DEOK1FHI", "CQOL", 1488 gaps dropped per replay;
 * Richard 2026-09-13: "nedělá mezery mezi slovy"). Such a space is
 * neither a split point nor emitted. */
static void drop_weak_tears(GArray *sp, double bar) {
  if (bar <= 0.0) return;
  for (guint i = 0; i < sp->len; i++) {
    Spike *s = &g_array_index(sp, Spike, i);
    if (s->cls != DCW_SPACE || s->p >= bar) continue;
    guint left = 0, right = 0;
    for (gint j = (gint)i - 1; j >= 0 && g_array_index(sp, Spike, j).cls != DCW_SPACE; j--) left++;
    for (guint j = i + 1; j < sp->len && g_array_index(sp, Spike, j).cls != DCW_SPACE; j++) right++;
    if (left >= 3 && right > 0 && right <= 2) {
      /* the short right piece is a WORD (K, R, CQ, DE, TU, 73 …): the gap
       * before it is real — "OK1MDK CQ", "5NN K", "TEST DE" stay two words */
      char rt[3] = { DCW_CHARS[g_array_index(sp, Spike, i + 1).cls],
                     right == 2 ? DCW_CHARS[g_array_index(sp, Spike, i + 2).cls] : '\0', '\0' };
      gboolean word = FALSE;
      for (char **w = g_tune.gap_words; w && *w; w++) { if (strcmp(*w, rt) == 0) { word = TRUE; break; } }
      if (word) continue;
      if (g_taildump) {
        char lt[4] = "", rt[4] = "";
        for (guint k = 0; k < MIN(left, 3u); k++) lt[k] = DCW_CHARS[g_array_index(sp, Spike, i - left + k).cls];
        for (guint k = 0; k < MIN(right, 3u); k++) rt[k] = DCW_CHARS[g_array_index(sp, Spike, i + 1 + k).cls];
        fprintf(g_taildump, "X %.0f %" G_GUINT64_FORMAT " %.3f %u %u %s %s\n",
                g_dump_hz, s->t, s->p, left, right, lt, rt);
      }
      g_array_remove_index(sp, i);
      i--;
    }
  }
}

guint skim_deepcw_commit(const float *logp, guint T, guint64 w0,
                         guint64 *cursor, guint tail, guint margin,
                         gboolean *last_space, GString *out, double *conf) {
  guint64 space_t = 0;
  return skim_deepcw_commit_ex(logp, T, w0, cursor, tail, margin, last_space,
                               &space_t, out, conf, NULL, 0, 0.0);
}

guint skim_deepcw_commit_ex(const float *logp, guint T, guint64 w0,
                            guint64 *cursor, guint tail, guint margin,
                            gboolean *last_space, guint64 *space_t,
                            GString *out, double *conf,
                            GString *draft, guint draft_min, double draft_p) {
  return skim_deepcw_commit_rows(logp, T, 1, w0, cursor, tail, margin, last_space,
                                 space_t, out, conf, draft, draft_min, draft_p);
}

guint skim_deepcw_commit_rows(const float *logp, guint T, guint stride, guint64 w0,
                              guint64 *cursor, guint tail, guint margin,
                              gboolean *last_space, guint64 *space_t,
                              GString *out, double *conf,
                              GString *draft, guint draft_min, double draft_p) {
  const guint64 w1 = w0 + (guint64)T * stride;
  tune_init();
  GArray *sp = ctc_collapse(logp, T, stride, w0);
  drop_weak_tears(sp, g_tune.space_p);
  guint n = 0;
  double psum = 0.0;
  /* The space squeeze runs on through the tail: a draft that starts with
   * a gap right after a final gap shows no double space. It is written
   * back only when a character is FINAL — the draft never moves state. */
  gboolean ls = *last_space;
  /* Sliding window: the whole ring is re-read every tick, so the model
   * always has its full left context (dropping committed audio from the
   * window tore words and lost stations on the 80 m fixture: 34 → 27).
   * A character is final once it sits ≥ tail before the window end (its
   * right context is in); the cursor is the frame of the last committed
   * spike and a re-placed copy of it lands within ±2 frames — a margin of
   * a few frames rejects it, while the next real character is a
   * character gap (≥ 9 frames at 25 WPM) further on. Spaces are placed
   * loosely by the model, so a space passes on frame order alone and
   * consecutive spaces are squeezed. */
  for (guint i = 0; i < sp->len; i++) {
    const Spike *sk = &g_array_index(sp, Spike, i);
    const gboolean in_tail = w1 < tail || sk->t > w1 - tail;
    if (in_tail && !draft) break;
    /* Same cursor/margin rule for the tail — a re-placed copy of the last
     * final character must not reappear as draft either. */
    if (sk->cls == DCW_SPACE) {
      if (ls) continue;                         /* double gap: squeezed   */
      if (sk->t <= *cursor) {
        /* The model places a gap loosely — often ON the frame of the
         * character before it, or a frame or two earlier — so a real gap
         * used to read as a re-placed copy of something committed and
         * vanished (80 m fixture: ~400 gaps per replay). A gap within
         * `slack` before the cursor passes when no committed gap sits
         * near it; a re-read of a committed gap sits within the same
         * slack of *space_t and is squeezed. The cursor never moves back. */
        const guint slack = 2 * margin;
        const gboolean old_read = sk->t + slack <= *cursor;
        const gboolean committed_gap =
            *space_t && (sk->t + slack >= *space_t) && (*space_t + slack >= sk->t);
        if (old_read || committed_gap) {
          if (g_taildump && !in_tail) {
            fprintf(g_taildump, "S %.0f %" G_GUINT64_FORMAT " %.3f %" G_GUINT64_FORMAT "\n",
                    g_dump_hz, sk->t, sk->p, *cursor);
          }
          continue;
        }
      }
      ls = TRUE;
    } else {
      if (sk->t <= *cursor + margin) continue;
      ls = FALSE;
    }
    if (in_tail) {
      /* DRAFT: the model's current reading of the tail guard — display
       * only, re-read (and possibly changed) at the next tick. Only its
       * RELIABLE PREFIX shows: the reading is cut at the first spike that
       * sits closer than draft_min frames to the window end (no right
       * context yet) or below the draft_p posterior — measured on the 80 m
       * fixture, the raw tail was mostly wrong and flickered at 2 Hz
       * (Richard: "není nic čitelné"). */
      if (w1 - sk->t < draft_min || sk->p < draft_p) break;
      g_string_append_c(draft, DCW_CHARS[sk->cls]);
      if (g_taildump) {
        fprintf(g_taildump, "T %.0f %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %u %c %.3f\n",
                g_dump_hz, w1, sk->t, (unsigned)(w1 - sk->t), DCW_CHARS[sk->cls], sk->p);
      }
      continue;
    }
    if (g_taildump) {
      fprintf(g_taildump, "F %.0f %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT " %c %.3f\n",
              g_dump_hz, w1, sk->t, DCW_CHARS[sk->cls], sk->p);
    }
    g_string_append_c(out, DCW_CHARS[sk->cls]);
    psum += sk->p;
    n++;
    if (sk->cls == DCW_SPACE) { *space_t = sk->t; }
    *cursor = MAX(*cursor, sk->t);
    *last_space = ls;
  }
  g_array_free(sp, TRUE);
  if (conf) { *conf = n ? psum / n : 0.0; }
  return n;
}

/* ---- per-channel state ---------------------------------------------------- */
typedef struct {
  double  rate;
  guint   N, hop;
  float  *win;                  /* Hann N                                  */
  float  *tw_re, *tw_im;        /* [DCW_KEEP][N]                           */
  float  *sring;                /* complex sample ring, N frames           */
  guint   spos, sfill, since;
  float  *ring;                 /* [ring_frames][DCW_KEEP] magnitudes      */
  guint   ring_frames;
  DcwModel m;                   /* the loaded model's contract             */
  guint   line_bin;             /* strongest bin of the last window read   */
  guint64 frames_abs;
  guint64 committed;
  guint64 space_t;              /* frame of the last committed word gap    */
  guint   tick_frames, tick_phase, tail_f, minconf_f, margin_f, draft_min_f;
  gboolean last_space;          /* the last committed spike was a space   */
  double  lvl_ema, off_ema;
  double  env_lo;               /* channel noise floor (inner bins, EMA)   */
  double  win_peak;             /* strongest line magnitude in the window  */
  double  nacc;                 /* Σ over the running second of the frame's
                                 * total power in the 11 bins              */
  guint   nacc_n;
  double  nmean;                /* that total, mean of the last whole
                                 * second (decode.h noise(); 0 = none)     */
  double  band_n0;              /* the band's noise density in bin units,
                                 * N0·(Σw)² per Hz, from the bank's median
                                 * (decode.h set_band_noise); 0 = untold   */
  double  snr_db, wpm;
  gboolean gate;
  double  ratio_db, duty;
  guint   ticks;
  GString *out;
  double  out_conf;
  double  freq_hz;
  gboolean dead;
  gboolean nomodel;
  /* Pane draft (display only, decode.h pane ops): the model's reading of
   * the tail guard shows dim in the pane right after the tick and firms
   * (or changes) ~tail_s later when it commits. The over region = the
   * committed words still waiting in `out` (plain) + `draft` (dim), so
   * the pipeline's one-word-per-call cadence never leaves a hole between
   * the appended text and the draft. Ops carry no `fresh` — the decode
   * log, extractor, station table and spot path never see a draft. */
  GString *draft;               /* tail-guard reading from the last tick   */
  GString *pane_last;           /* last region text sent (dedup)           */
  gsize    pane_last_fin;
  gboolean pane_open;           /* an over region is open in the pane      */
  gboolean pane_dirty;          /* out/draft changed since the last compose */
  GArray  *ops;                 /* pending SkimPaneOp (take_pane_op)       */
  float  *tile;                 /* scratch [ring_frames][m.bins]           */
  /* async: one job in flight per channel; the result waits in the mailbox
   * for the engine thread, which runs the commit rule (deterministic order,
   * no locking around the text path). refs keeps the state alive while a
   * job references it; channel_free of a referenced state defers. */
  gint    refs;
  gboolean dying;
  gboolean inflight;
  float  *res_logp;             /* mailbox: logp[To][42] or NULL           */
  guint   res_T;
  guint64 res_w0;
  /* TX-hold flush (decode.h hold_begin, gh#18): one more model run over the
   * window as it stands when the hold begins, dead air appended, and its
   * tail guard committed under the flush rule — see dcw_flush_try(). */
  guint   flush_pad_f, fade_f;
  gboolean flush_want;          /* hold began; goes out once no job flies  */
  guint64 flush_w1;             /* window end when the hold began          */
  gboolean flush_inflight;      /* the job in flight IS the flush          */
  guint64 flush_livef;          /* live end of the flush window (abs frame) */
  guint   flush_live;           /* frames of the flush window (no pad)      */
  gboolean resync_due;          /* resync came while the flush was out     */
  guint64 resync_at;
  guint64 samples_abs;          /* channel samples seen (dump: frame ↔ time) */
} DcwState;

typedef struct {
  DcwState *st;
  float    *tile;               /* [T][bins]                               */
  guint     T, bins, stride;
  guint64   w0;
} DcwJob;

static GAsyncQueue *g_jobs;     /* DcwJob*                                 */
static GMutex       g_res_lock; /* guards every state's mailbox            */
static gsize        g_workers_once;
static gboolean     g_behind_warned;

static void state_unref(DcwState *st);

/* One window through the model (inline path). */
static void dcw_infer(const float *tile, guint T, guint bins, float **logp, guint *To) {
  const int64_t dims[4] = { 1, 1, (int64_t)T, (int64_t)bins };
  int64_t od[8]; int ond = 0;
  GError *err = NULL;
  *logp = NULL; *To = 0;
  DcwSess *c = sess_acquire();
  if (!c) return;
  if (!skim_ort_run(c->s, tile, dims, 4, logp, od, &ond, &err)) {
    static gboolean warned;
    if (!warned) { warned = TRUE; g_warning("deepcw: inference failed: %s", err->message); }
    g_clear_error(&err);
    sess_release(c);
    return;
  }
  sess_release(c);
  *To = (ond == 3 && od[2] == DCW_CLASSES) ? (guint)MIN((int64_t)T, od[1]) : 0;
}

/* The loaded model's contract (the first model's when none is loaded). */
static DcwModel model_now(void) {
  g_mutex_lock(&g_lock);
  const DcwModel m = g_cur ? g_cur->m : DCW_MODEL_V1;
  g_mutex_unlock(&g_lock);
  return m;
}

static void job_deliver(DcwJob *job, float *logp, guint To) {
  DcwState *st = job->st;
  g_mutex_lock(&g_res_lock);
  g_free(st->res_logp);
  st->res_logp = logp; st->res_T = To; st->res_w0 = job->w0;
  g_mutex_unlock(&g_res_lock);
}

static void job_free(DcwJob *job) {
  state_unref(job->st);
  g_free(job->tile);
  g_free(job);
}

/* A batch of windows through the model: every queued job that is ready
 * goes in ONE run, zero-padded at the end to the longest window (padding
 * is dead air after the over — the commit rule reads only each window's
 * own frames). One launch for N channels is what a GPU wants; on the CPU
 * it costs the same per channel as N single runs. */
static void worker_batch(GPtrArray *jobs) {
  guint Tmax = 0;
  for (guint i = 0; i < jobs->len; i++) {
    const DcwJob *j = g_ptr_array_index(jobs, i);
    Tmax = MAX(Tmax, j->T);
  }
  const guint N = jobs->len;
  /* one session, one model: every job of a batch has the same tile width */
  const guint bins = ((const DcwJob *)g_ptr_array_index(jobs, 0))->bins;
  float *in = g_new0(float, (gsize)N * Tmax * bins);
  for (guint i = 0; i < N; i++) {
    const DcwJob *j = g_ptr_array_index(jobs, i);
    if (j->bins != bins) continue;
    memcpy(in + (gsize)i * Tmax * bins, j->tile,
           (gsize)j->T * bins * sizeof(float));
  }
  const int64_t dims[4] = { (int64_t)N, 1, (int64_t)Tmax, (int64_t)bins };
  int64_t od[8]; int ond = 0;
  float *out = NULL;
  GError *err = NULL;
  DcwSess *c = sess_acquire();
  gboolean ok = c && skim_ort_run(c->s, in, dims, 4, &out, od, &ond, &err);
  sess_release(c);
  g_free(in);
  if (!ok) {
    static gboolean warned;
    if (!warned && err) { warned = TRUE; g_warning("deepcw: inference failed: %s", err->message); }
    g_clear_error(&err);
    return;
  }
  const gboolean shape_ok = ond == 3 && od[0] == (int64_t)N &&
                            od[2] == DCW_CLASSES;
  for (guint i = 0; i < N; i++) {
    DcwJob *j = g_ptr_array_index(jobs, i);
    if (!shape_ok || j->bins != bins || g_atomic_int_get(&j->st->dying)) continue;
    /* the rows of this job's own frames; the rest read the batch's padding */
    const guint To = (guint)MIN((int64_t)((j->T + j->stride - 1) / j->stride), od[1]);
    float *logp = g_memdup2(out + (gsize)i * od[1] * DCW_CLASSES,
                            (gsize)To * DCW_CLASSES * sizeof(float));
    job_deliver(j, logp, To);
  }
  g_free(out);
}

static gpointer worker_main(gpointer data) {
  (void)data;
  GPtrArray *batch = g_ptr_array_new();
  for (;;) {
    DcwJob *first = g_async_queue_pop(g_jobs);
    g_ptr_array_set_size(batch, 0);
    g_ptr_array_add(batch, first);
    DcwJob *more;
    while (batch->len < (guint)g_tune.batch &&
           (more = g_async_queue_try_pop(g_jobs)) != NULL) {
      g_ptr_array_add(batch, more);
    }
    /* drop windows whose channel died meanwhile */
    for (guint i = 0; i < batch->len; ) {
      DcwJob *j = g_ptr_array_index(batch, i);
      if (g_atomic_int_get(&j->st->dying)) { job_free(j); g_ptr_array_remove_index_fast(batch, i); }
      else { i++; }
    }
    if (batch->len) { worker_batch(batch); }
    for (guint i = 0; i < batch->len; i++) { job_free(g_ptr_array_index(batch, i)); }
  }
  return NULL;
}

static void workers_ensure(void) {
  if (g_once_init_enter(&g_workers_once)) {
    g_jobs = g_async_queue_new();
    for (int i = 0; i < g_tune.workers; i++) {
      g_thread_new("deepcw-infer", worker_main, NULL);
    }
    g_once_init_leave(&g_workers_once, 1);
  }
}

static guint g_reg;                     /* channel registration counter   */
/* The band's noise comes from the pipeline (decode.h noise /
 * set_band_noise): the median over the bank of every channel's total
 * power in its 11 bins over the last second. A station's own channel
 * cannot measure the noise under it — a 37 dB station's inner bins hold
 * its keying leakage and its SNR read 12 dB while its −12 dB spur read
 * 14 dB (80 m fixture: the table parked OK1DOL on the spur); against the
 * band's noise the two rank as they should. (Until gh#27 this was a
 * process-global EMA over every channel's inner-bin floor — a mean, which
 * every strong station in a contest lifted, taken on bins that sit on the
 * channel filter's skirt and so read the noise 2 dB low.) */

static gpointer dcw_channel_new(double rate) {
  tune_init();
  DcwState *st = g_new0(DcwState, 1);
  st->rate = rate;
  st->out = g_string_new(NULL);
  st->draft = g_string_new(NULL);
  st->pane_last = g_string_new(NULL);
  st->last_space = TRUE;             /* no gap before the first character */
  st->refs = 1;
  const double nf = rate / DCW_BIN_HZ;
  const guint N = (guint)llround(nf);
  if (fabs(nf - N) > 1e-6 || N < 8) {
    static gboolean warned;
    if (!warned) {
      warned = TRUE;
      g_warning("deepcw: channel rate %.1f Hz is no multiple of 12.5 Hz "
                "(the CW bank runs 250 Hz) — channel decodes nothing", rate);
    }
    st->dead = TRUE;
    return st;
  }
  /* No runtime/model: the DSP half still runs (level, offset, gate — the
   * gate can prove it without a model); only inference is skipped. The
   * pipeline never picks this backend in that case (it falls back to v2),
   * so this is the test harness's path. */
  GError *err = NULL;
  st->nomodel = !ensure_session(&err);
  if (st->nomodel) {
    static gboolean warned2;
    if (!warned2) {
      warned2 = TRUE;
      g_warning("deepcw: %s — channels track but decode nothing", err->message);
    }
    g_clear_error(&err);
  }
  st->m = model_now();
  st->line_bin = DCW_HALF;
  st->N = N;
  st->hop = MAX((guint)llround(rate * 0.016), 1u);   /* 16 ms: 4 at 250 Hz */
  st->win = g_new(float, N);
  st->tw_re = g_new(float, DCW_KEEP * N);
  st->tw_im = g_new(float, DCW_KEEP * N);
  for (guint n = 0; n < N; n++) {
    st->win[n] = 0.5f - 0.5f * cosf(2.0f * (float)G_PI * (float)n / (float)N);
    for (gint k = -DCW_HALF; k <= DCW_HALF; k++) {
      const double a = 2.0 * G_PI * (double)k * (double)n / (double)N;
      st->tw_re[(k + DCW_HALF) * N + n] = (float)cos(a);
      st->tw_im[(k + DCW_HALF) * N + n] = (float)-sin(a);
    }
  }
  st->sring = g_new0(float, 2 * N);
  const double fps = rate / st->hop;                 /* 62.5 frames/s     */
  st->ring_frames = MAX((guint)llround(g_tune.win_s * fps), 16u);
  st->ring = g_new0(float, (gsize)st->ring_frames * DCW_KEEP);
  st->tile = g_new0(float, (gsize)st->ring_frames * st->m.bins);
  /* Tick: 0.5 s on a GPU session, 1.0 s on the CPU (the whole ring is
   * re-read every tick — 20 audio-seconds per channel-second at 0.5 s on
   * a 10 s ring); SKIM_DEEPCW_TICK overrides. */
  double tick_s = g_tune.tick_s;
  if (tick_s <= 0.0) {
    const char *info = g_rt_info;
    tick_s = (info && strstr(info, "CUDA:")) ? 0.5 : 1.0;
  }
  st->tick_frames = MAX((guint)llround(tick_s * fps), 1u);
  st->margin_f    = 4;                               /* 64 ms at 62.5 fps  */
  st->tick_phase  = (g_reg++ * 7u) % st->tick_frames;
  st->tail_f      = (guint)llround(g_tune.tail_s * fps);
  st->minconf_f   = (guint)llround(g_tune.minconf_s * fps);
  st->draft_min_f = (guint)llround(g_tune.draft_min_s * fps);
  st->flush_pad_f = MIN((guint)llround(g_tune.flush_pad_s * fps), st->ring_frames / 4);
  /* A mute on the wire reaches the frames through the channelizer prototype
   * (8 taps per branch at 2× oversampling = 16 channel samples) and the DFT
   * window (N): that many frames fade before they read exact zero. */
  st->fade_f      = (16 + N + st->hop - 1) / st->hop;
  return st;
}

static void state_unref(DcwState *st) {
  if (!g_atomic_int_dec_and_test(&st->refs)) return;
  g_free(st->win); g_free(st->tw_re); g_free(st->tw_im);
  g_free(st->sring); g_free(st->ring); g_free(st->tile);
  g_free(st->res_logp);
  g_string_free(st->out, TRUE);
  g_string_free(st->draft, TRUE);
  g_string_free(st->pane_last, TRUE);
  if (st->ops) {
    for (guint i = 0; i < st->ops->len; i++) {
      SkimPaneOp *op = &g_array_index(st->ops, SkimPaneOp, i);
      g_free(op->text);
      g_free(op->fresh);
    }
    g_array_free(st->ops, TRUE);
  }
  g_free(st);
}

/* ---- pane draft (display only) ------------------------------------------ */
static void pane_queue(DcwState *st, SkimPaneOpKind kind, char *text,
                       guint final_len) {
  if (!st->ops) { st->ops = g_array_new(FALSE, FALSE, sizeof(SkimPaneOp)); }
  SkimPaneOp op = { kind, 0, final_len, text, NULL };
  g_array_append_val(st->ops, op);
}

/* Compose the over region from the pending final words + the draft and
 * queue ONE op when it differs from what the pane shows: OPEN when a region
 * appears, SET on change, CLOSE("") when it empties. Called at the end of
 * process() — after the one-word extraction — because the pipeline appends
 * d.text BEFORE it drains the ops and the app inserts appended text ahead
 * of an open region: per call the pane reads "word appended, region =
 * remainder + draft". Composing earlier would double the word at the seam. */
static void pane_compose(DcwState *st) {
  if (!g_tune.draft || !st->pane_dirty) return;
  st->pane_dirty = FALSE;
  const gsize fin = st->out->len;
  GString *reg = g_string_new_len(st->out->str, (gssize)fin);
  g_string_append_len(reg, st->draft->str, (gssize)st->draft->len);
  if (reg->len == 0) {
    if (st->pane_open) {
      pane_queue(st, SKIM_PANE_OP_CLOSE, g_strdup(""), 0);
      st->pane_open = FALSE;
      g_string_truncate(st->pane_last, 0);
      st->pane_last_fin = 0;
    }
    g_string_free(reg, TRUE);
    return;
  }
  if (st->pane_open && fin == st->pane_last_fin &&
      strcmp(reg->str, st->pane_last->str) == 0) {
    g_string_free(reg, TRUE);
    return;
  }
  pane_queue(st, st->pane_open ? SKIM_PANE_OP_SET : SKIM_PANE_OP_OPEN,
             g_strdup(reg->str), (guint)fin);
  st->pane_open = TRUE;
  g_string_assign(st->pane_last, reg->str);
  st->pane_last_fin = fin;
  g_string_free(reg, TRUE);
}

static void dcw_channel_free(gpointer state) {
  DcwState *st = state;
  if (!st) return;
  g_atomic_int_set(&st->dying, TRUE);
  state_unref(st);                 /* a job in flight drops the last ref  */
}

static inline float *ring_row(DcwState *st, guint64 abs_frame) {
  return st->ring + (gsize)(abs_frame % st->ring_frames) * DCW_KEEP;
}

/* Gate + WPM + SNR over abs frames [w0, w1). */
static void window_stats(DcwState *st, guint64 w0, guint64 w1) {
  const guint T = (guint)(w1 - w0);
  double prof[DCW_KEEP] = { 0 };
  for (guint64 f = w0; f < w1; f++) {
    const float *r = ring_row(st, f);
    for (guint b = 0; b < DCW_KEEP; b++) prof[b] += r[b];
  }
  guint p = 0;
  for (guint b = 1; b < DCW_KEEP; b++) if (prof[b] > prof[p]) p = b;
  double floor_sum = 0; guint floor_n = 0;
  for (guint b = 0; b < DCW_KEEP; b++) {
    if ((gint)b - (gint)p >= 3 || (gint)p - (gint)b >= 3) { floor_sum += prof[b]; floor_n++; }
  }
  const double line = prof[p] / T;
  const double floorv = floor_n ? floor_sum / floor_n / T : 1e-12;
  st->ratio_db = 20.0 * log10(MAX(line, 1e-12) / MAX(floorv, 1e-12));
  /* keyed duty on the line bin: threshold halfway between its max and the
   * floor; on/off run lengths give a dit estimate (shortest cluster). */
  double mx = 0;
  for (guint64 f = w0; f < w1; f++) mx = MAX(mx, ring_row(st, f)[p]);
  const double thr = 0.5 * (mx + floorv);
  st->win_peak = mx;
  st->line_bin = p;
  guint on = 0, run = 0, runs[64], nr = 0;
  for (guint64 f = w0; f < w1; f++) {
    const gboolean k = ring_row(st, f)[p] > thr;
    if (k) { on++; run++; }
    else if (run) { if (nr < 64) runs[nr++] = run; run = 0; }
  }
  st->duty = (double)on / T;
  /* WPM only from a window that is really keyed (a quiet tail with noise
   * runs reads as 50+ WPM); otherwise the last estimate stands. */
  const gboolean keyed_enough = st->duty >= 0.15 && st->duty <= 0.85 && nr >= 5;
  if (g_tune.debug > 1) {
    g_printerr("deepcw: stats T=%u p=%u line %.4f floor %.4f mx %.4f thr %.4f runs %u:",
               T, p, line, floorv, mx, thr, nr);
    for (guint i = 0; i < MIN(nr, 12u); i++) g_printerr(" %u", runs[i]);
    g_printerr("\n");
  }
  if (keyed_enough) {
    /* Dit = the lower mode of the on-run histogram, 1-frame glitches
     * excluded (they read as 50+ WPM); refine with its ±1 neighbours. */
    guint hist[16] = { 0 };
    for (guint i = 0; i < nr; i++) if (runs[i] >= 2 && runs[i] < 16) hist[runs[i]]++;
    /* Dah-heavy fists (OK1XC: O K X C) put the histogram's peak on the
     * DAH (7–9 frames at 25–30 WPM) and read 10 WPM — the dit is the
     * FIRST run length that is well populated, not the most populated. */
    guint mode = 0;
    for (guint L = 2; L < 9; L++) if (hist[L] > hist[mode]) mode = L;
    guint dit = 0;
    for (guint L = 2; L < 9; L++) {
      if (hist[L] >= 3 && hist[L] * 5 >= hist[mode] * 2) { dit = L; break; }
    }
    if (dit) {
      double s = 0; guint c = 0;
      for (guint L = dit - 1; L <= dit + 1 && L < 16; L++) { s += (double)L * hist[L]; c += hist[L]; }
      const double dit_s = (s / c) * st->hop / st->rate;
      const double wpm = 1.2 / dit_s;
      if (wpm <= 60.0 && wpm >= 5.0) st->wpm = wpm;
      if (g_tune.debug > 1) {
        g_printerr("deepcw: dit %u (mode %u) frames, refined %.2f → %.1f wpm\n", dit, mode, s / c, st->wpm);
      }
    }
  }
  st->gate = st->ratio_db >= g_tune.gate_db && st->duty >= 0.03 && st->duty <= 0.97;
  /* SNR in 500 Hz (decode.h snr_db, gh#27) — CW Skimmer's own recipe
   * (VE3NEA via N4ZR, RBN blog 2014-03-05): the key-on samples give the
   * signal, the noise density comes from the flat spectrum of the whole
   * band, times 500 Hz. Here: the key-down power of the line — the frames
   * within 3 dB of the window's peak (a dit at 25 WPM is shorter than the
   * 80 ms DFT window, so only the solid frames inside dahs and long dits
   * show the carrier whole) — summed over the line bin and its two
   * neighbours: for a Hann window that sum is 1.5× the tone's bin-centre
   * power wherever the tone sits between bins (1.47–1.50), so no
   * scalloping term is needed. The noise power per bin comes from the
   * band's noise density (the pipeline's median over the bank, decode.h
   * set_band_noise) times a Hann bin's 1.5 bins of noise bandwidth, and is
   * subtracted bin for bin; that same 18.75 Hz refers the ratio to 500 Hz.
   * Measured in skimmer-snr-test against stations of known SNR: within
   * 0.7 dB from 3 to 30 dB. The old column was the window peak over this
   * channel's inner-bin floor minus 10 dB — ~8 dB high, and 2 dB of that
   * because the inner bins sit on the channel filter's skirt. */
  {
    /* Noise power per bin: the band's density × a Hann bin's 1.5 bins of
     * noise bandwidth; before the pipeline has told it, 4/π × the squared
     * Rayleigh mean of this channel's own inner-bin floor. */
    double nb;
    if (st->band_n0 > 0.0) {
      nb = st->band_n0 * (1.5 * DCW_BIN_HZ);
    } else {
      const double flm = MAX(st->env_lo, 1e-12);
      nb = (4.0 / G_PI) * flm * flm;
    }
    const guint  b0  = p > 0 ? p - 1 : p;
    const guint  b1  = p + 1 < DCW_KEEP ? p + 1 : p;
    const double solid = 0.7 * mx;                       /* within 3 dB     */
    double p3 = 0.0; guint non = 0;
    for (guint64 f = w0; f < w1; f++) {
      const float *r = ring_row(st, f);
      if (r[p] <= solid) continue;
      for (guint b = b0; b <= b1; b++) p3 += (double)r[b] * r[b];
      non++;
    }
    if (non) {
      const guint  nbins = b1 - b0 + 1;
      const double hsum  = nbins == 3 ? 1.5 : 1.25;      /* Hann 3-bin / 2-bin */
      const double sig   = (p3 / non - nbins * nb) / hsum;
      st->snr_db = 10.0 * log10(MAX(sig, 1e-3 * nb) / nb) +
                   10.0 * log10(1.5 * DCW_BIN_HZ / 500.0);
    }
  }
}

/* Tail dump: one line per applied window, so a frame index maps to channel
 * samples (frame F ended at sample s_last − (frames_abs − 1 − F)·hop; holds
 * swallow audio, so frame numbers alone do not give stream time). */
static void dump_window(const DcwState *st, char kind, guint64 w0, guint To) {
  if (!g_taildump) return;
  fprintf(g_taildump, "%c %.0f %" G_GUINT64_FORMAT " %u %" G_GUINT64_FORMAT
          " %" G_GUINT64_FORMAT "\n", kind, st->freq_hz, w0, To,
          st->frames_abs, st->samples_abs - st->since);
}

/* Commit a finished inference (engine thread only): the rule, then the
 * confidence and WPM bookkeeping of the newly pending text. */
static void dcw_apply(DcwState *st, const float *logp, guint To, guint64 w0) {
  double conf = 0;
  const gsize before = st->out->len;
  const guint64 cursor0 = MAX(st->committed, w0);
  g_string_truncate(st->draft, 0);
  g_dump_hz = st->freq_hz;
  dump_window(st, 'W', w0, To * st->m.stride);
  const guint n = skim_deepcw_commit_rows(logp, To, st->m.stride, w0, &st->committed,
                                          st->tail_f, st->margin_f,
                                          &st->last_space, &st->space_t,
                                          st->out, &conf,
                                          g_tune.draft ? st->draft : NULL,
                                          st->draft_min_f, g_tune.draft_p);
  st->pane_dirty = TRUE;             /* out and/or the draft moved       */
  if (n) {
    /* Confidence of the pending emission: length-weighted merge. */
    const gsize tot = st->out->len;
    st->out_conf = tot ? (st->out_conf * before + conf * n) / tot : conf;
    /* WPM from the character rate of the committed span (PARIS: 10 dit
     * units per character incl. its gap → WPM ≈ 12 × chars/s) — the
     * on-run histogram read dah-heavy fists (OK1XC) at a third of their
     * speed; the model's own segmentation is fist-shape independent. */
    const guint64 span = st->committed > cursor0 ? st->committed - cursor0 : 0;
    guint letters = 0;
    for (gsize i = before; i < tot; i++) if (st->out->str[i] != ' ') letters++;
    if (letters >= 6 && span >= 2 * st->rate / st->hop) {
      const double wpm = 12.0 * letters / ((double)span * st->hop / st->rate);
      if (wpm >= 5.0 && wpm <= 60.0) st->wpm = wpm;
    }
  }
  if (g_tune.debug) {
    g_printerr("deepcw: %.2f kHz T=%u ratio %.1f dB duty %.2f wpm %.0f "
               "commit %u |%s| draft |%s| cursor %" G_GUINT64_FORMAT "\n",
               st->freq_hz / 1000.0, To, st->ratio_db, st->duty, st->wpm, n,
               st->out->str + before, st->draft->str, st->committed);
  }
}

static gboolean dcw_outside(const DcwState *st) {
  return g_tune.only_hi > 0.0 &&
         (st->freq_hz < g_tune.only_lo || st->freq_hz > g_tune.only_hi);
}

/* A TX hold is an over boundary for us whatever the band did meanwhile: the
 * text after it starts a new word. The model emits no gap there (it never
 * saw the pause), so "TU OH2BBM" + the answer "OK1BR 5NN" read OH2BBMOK1BR
 * (live 2026-09-19). Only text still inside the window counts — a channel
 * that fell silent long ago would just log a lone gap at every hold. */
static void dcw_close_word(DcwState *st) {
  if (!st->last_space && st->committed + st->ring_frames > st->frames_abs) {
    g_string_append_c(st->out, ' ');
    st->pane_dirty = TRUE;
  }
  st->last_space = TRUE;
}

/* The flush is over (applied, or there was nothing to run it on). The word
 * closes only when it is WHOLE: the head of a word the hold cut, closed,
 * would be a token of its own (OH2X); left open it fuses with whatever
 * fragment the channel resumes on and validates as nothing — as it always
 * did before gh#18. */
static void dcw_flush_done(DcwState *st, gboolean whole) {
  st->flush_inflight = FALSE;
  if (st->draft->len) { g_string_truncate(st->draft, 0); st->pane_dirty = TRUE; }
  if (whole) { dcw_close_word(st); }
  st->last_space = TRUE;
  if (st->resync_due) {              /* the hold ended while the flush flew */
    st->resync_due = FALSE;
    st->committed = MAX(st->committed, st->resync_at);
    st->space_t = 0;
  }
}

/* Noise beside the line in ONE frame: the inner bins (inside the channelizer
 * passband) at least 2 off the line — dcw_frame's floor estimator. */
static float frame_floor(const float *r, guint p) {
  float sum = 0; guint n = 0;
  for (guint b = DCW_HALF - 3; b <= DCW_HALF + 3; b++) {
    if ((gint)b - (gint)p >= 2 || (gint)p - (gint)b >= 2) { sum += r[b]; n++; }
  }
  return n ? sum / n : r[p];
}

static int cmp_float(const void *a, const void *b) {
  const float x = *(const float *)a, y = *(const float *)b;
  return (x > y) - (x < y);
}

/* The quietest inner bin of a frame: noise whatever a CW line does beside
 * it, and lifted with every other bin by a broadband click. */
static float frame_quietest(const float *r) {
  float m = r[DCW_HALF - 3];
  for (guint b = DCW_HALF - 2; b <= DCW_HALF + 3; b++) m = MIN(m, r[b]);
  return m;
}

/* Is the last word the flush read WHOLE? Every other channel is mid-over
 * when the operator keys, and the head of a call cut there validates as a
 * call of its own (OH2X where OH2XX was being sent). The word is whole when
 * ITS line — the strongest bin over the word's own frames, not the window's
 * (a louder station earlier in the window hid a weak caller's keying) — has
 * been silent for flush_quiet dits at the live end: more than a character
 * gap, so nothing of the word is still to come. */
static gboolean flush_word_complete(DcwState *st, const float *logp, guint To,
                                    guint64 w0) {
  const guint64 live = st->flush_livef;
  const double fps = st->rate / st->hop;
  GArray *sp = ctc_collapse(logp, To, st->m.stride, w0);
  gint last = -1;
  for (guint i = 0; i < sp->len; i++) {
    const Spike *k = &g_array_index(sp, Spike, i);
    if (k->cls != DCW_SPACE && k->t > st->committed + st->margin_f &&
        k->t <= live) { last = (gint)i; }
  }
  /* The span the line is looked for in: the last pending word (its first
   * spike, half a second of lead — a spike sits at its character's END), or
   * with nothing pending the last second: a long character still being keyed
   * has no spike yet, and the word before it is not whole either. */
  guint64 t0 = live > (guint64)fps ? live - (guint64)(fps / 2) : w0;
  gboolean weak = FALSE;
  if (last >= 0) {
    gint first = last;
    while (first > 0 && g_array_index(sp, Spike, first - 1).cls != DCW_SPACE &&
           g_array_index(sp, Spike, first).t - g_array_index(sp, Spike, first - 1).t < (guint64)fps) {
      first--;
    }
    t0 = g_array_index(sp, Spike, first).t;
    /* The model must be sure of what it read without right context: one
     * spike of the last word under flush_p inside the tail guard and the
     * word stays out whole (SAC fixture, 37 synthetic overs: 11 of 16 wrong
     * last words fall under 0.5, against 5 of 77 right ones). */
    for (gint i = first; i <= last; i++) {
      const Spike *k = &g_array_index(sp, Spike, i);
      if (k->t + st->tail_f > live && k->p < g_tune.flush_p) { weak = TRUE; }
    }
  }
  const guint64 ta = MAX(w0, t0 > (guint64)(fps / 2) ? t0 - (guint64)(fps / 2) : 0);
  g_array_free(sp, TRUE);
  if (live <= ta) return FALSE;
  double prof[DCW_KEEP] = { 0 };
  for (guint64 f = ta; f < live; f++) {
    const float *r = ring_row(st, f);
    for (guint b = 0; b < DCW_KEEP; b++) prof[b] += r[b];
  }
  guint p = 1;
  for (guint b = 1; b < DCW_KEEP - 1; b++) if (prof[b] > prof[p]) p = b;
  /* Keyed = the line (±1 bin) over flush_k × the NOISE beside it: the lower
   * quartile of the per-frame floor over the word — the frames between the
   * marks; during a mark the keying sidebands lift it. A bar relative to the
   * word's peak called a station in a QSB dip silent mid-character (KC1XX
   * fading 12 dB inside one call: "KC1" went out as a whole word). */
  float pk = 0.0f;
  const guint nfl = (guint)(live - ta);
  float *fls = g_new(float, nfl);
  for (guint64 f = ta; f < live; f++) {
    const float *r = ring_row(st, f);
    pk = MAX(pk, r[p]);
    fls[f - ta] = frame_floor(r, p);
  }
  qsort(fls, nfl, sizeof(float), cmp_float);
  const double fl = fls[nfl / 4];
  g_free(fls);
  const double thr = g_tune.flush_k * fl;
  guint quiet = 0;
  for (guint64 f = live; f > ta; f--) {
    const float *r = ring_row(st, f - 1);
    if (MAX(r[p], MAX(r[p - 1], r[p + 1])) > thr) break;
    quiet++;
  }
  const double wpm = st->wpm > 0 ? CLAMP(st->wpm, 15.0, 45.0) : 25.0;
  const guint need = (guint)ceil(g_tune.flush_quiet * 1.2 / wpm * fps);
  if (g_taildump) {
    fprintf(g_taildump, "Q %.0f %" G_GUINT64_FORMAT " %" G_GUINT64_FORMAT
            " %u %u %u %.0f %d\n", st->freq_hz, st->flush_w1, live, p, quiet, need,
            st->wpm, (int)weak);
    if (g_tune.debug > 1) {            /* the line against thr, oldest first */
      fprintf(g_taildump, "V %.0f ta %" G_GUINT64_FORMAT " thr %.5f pk %.5f fl %.5f:",
              st->freq_hz, ta, thr, pk, fl);
      for (guint64 f = live > ta + 80 ? live - 80 : ta; f < st->flush_w1; f++) {
        const float *r = ring_row(st, f);
        fprintf(g_taildump, " %.0f", 100.0 * MAX(r[p], MAX(r[p - 1], r[p + 1])) / thr);
      }
      fprintf(g_taildump, "\n");
    }
  }
  return quiet >= need && !weak;
}

/* The flush result (engine thread): commit through the live end of the
 * window — the pad is no audio — and no draft. A last word the hold cut
 * short stays out: its head may validate as a call of its own. */
static void dcw_apply_flush(DcwState *st, const float *logp, guint To, guint64 w0) {
  double conf = 0;
  const gsize before = st->out->len;
  const gboolean ls0 = st->last_space;
  const guint Tf = To * st->m.stride;                                 /* in hops */
  const guint dead = Tf > st->flush_live ? Tf - st->flush_live : 0;   /* the pad */
  g_dump_hz = st->freq_hz;
  dump_window(st, 'H', w0, Tf);
  const gboolean complete = flush_word_complete(st, logp, To, w0);
  guint n = skim_deepcw_commit_rows(logp, To, st->m.stride, w0, &st->committed,
                                    dead, st->margin_f,
                                    &st->last_space, &st->space_t,
                                    st->out, &conf, NULL, 0, 0.0);
  guint dropped = 0;
  if (n && !complete) {
    gsize cut = before;
    for (gsize i = st->out->len; i > before; i--) {
      if (st->out->str[i - 1] == ' ') { cut = i; break; }
    }
    dropped = (guint)(st->out->len - cut);
    g_string_truncate(st->out, cut);
    st->last_space = cut > before ? TRUE : ls0;
    n -= dropped;
  }
  if (n) {
    const gsize tot = st->out->len;
    st->out_conf = tot ? (st->out_conf * before + conf * n) / tot : conf;
    st->pane_dirty = TRUE;
  }
  if (g_taildump) {
    fprintf(g_taildump, "E %.0f %u %u |%s|\n", st->freq_hz,
            (unsigned)complete, dropped, st->out->str + before);
  }
  if (g_tune.debug) {
    g_printerr("deepcw: %.2f kHz T=%u FLUSH live %u %s commit %u dropped %u |%s|\n",
               st->freq_hz / 1000.0, To, st->flush_live,
               complete ? "complete" : "cut", n, dropped,
               st->out->str + before);
  }
  dcw_flush_done(st, complete);
}

/* The noise level a noise-normalised model wants its window divided by:
 * the Rayleigh parameter of the noise magnitudes, taken — upstream's recipe
 * (deepcw-engine examples, normalize_spectrogram) — from the q-quantile of
 * every cell of the window, with a floor relative to the peak. The cells
 * here are the bins the model is fed. (Measured on synthetic stations,
 * gh#42: the band's noise density in its place reads the wide model the
 * same and the narrow one worse — three bins on a line hold mostly signal
 * and the model was trained on what the quantile makes of that.) */
static float tile_noise_level(DcwState *st, guint64 w0, guint64 w1,
                              guint src0, guint nk, float peak) {
  const gsize n = (gsize)(w1 - w0) * nk;
  float *cells = g_new(float, n);
  gsize i = 0;
  for (guint64 f = w0; f < w1; f++) {
    const float *r = ring_row(st, f);
    for (guint b = 0; b < nk; b++) cells[i++] = r[src0 + b];
  }
  qsort(cells, n, sizeof(float), cmp_float);
  const float level = cells[(gsize)floor(st->m.noise_q * (double)(n - 1))] /
                      (float)sqrt(-2.0 * log(1.0 - st->m.noise_q));
  g_free(cells);
  return MAX(level, MAX(peak * 1e-3f, 1e-30f));
}

/* Tile of abs frames [w0, w1) + `pad` frames of dead air, as the loaded
 * model asks. A model at least as wide as the channel gets the channel's
 * 11 bins seated at its centre (27..37 of 65) and zeros beside them; a
 * narrower one gets its bins around the window's line. The scale: the
 * window's peak (the first model: it is scale-invariant only over a range
 * real IQ falls below), or the window's noise level. Then log1p. */
static void dcw_tile(DcwState *st, guint64 w0, guint64 w1, guint pad) {
  const guint T = (guint)(w1 - w0);
  const guint nb = st->m.bins;
  guint src0 = 0, nk = DCW_KEEP, dst0 = 0;
  if (nb >= DCW_KEEP) {
    dst0 = nb / 2 - DCW_HALF;
  } else {
    const guint half = nb / 2;
    src0 = CLAMP(st->line_bin, half, DCW_KEEP - 1 - half) - half;
    nk = nb;
  }
  float mx = 0.0f;
  for (guint64 f = w0; f < w1; f++) {
    const float *r = ring_row(st, f);
    for (guint b = 0; b < nk; b++) mx = MAX(mx, r[src0 + b]);
  }
  float g = mx > 0 ? DCW_PEAK_MAG / mx : 1.0f;
  if (st->m.noise_norm && T > 0) {
    g = 1.0f / tile_noise_level(st, w0, w1, src0, nk, mx);
  }
  memset(st->tile, 0, (gsize)(T + pad) * nb * sizeof(float));
  for (guint t = 0; t < T; t++) {
    const float *r = ring_row(st, w0 + t);
    float *row = st->tile + (gsize)t * nb + dst0;
    for (guint b = 0; b < nk; b++) row[b] = log1pf(r[src0 + b] * g);
  }
}

/* st->tile[T] through the model: inline (replays) or to a worker. */
static void dcw_submit(DcwState *st, guint T, guint64 w0, gboolean flush) {
  if (g_tune.sync) {
    float *logp = NULL; guint To = 0;
    dcw_infer(st->tile, T, st->m.bins, &logp, &To);
    if (To) {
      if (flush) { dcw_apply_flush(st, logp, To, w0); }
      else       { dcw_apply(st, logp, To, w0); }
    } else if (flush) {
      dcw_flush_done(st, TRUE);
    }
    g_free(logp);
    return;
  }
  /* Async: hand the window to a worker; the mailbox comes back through
   * dcw_process on the engine thread. One job per channel in flight; a
   * queue that keeps growing means the workers cannot keep up — skip the
   * tick (the channel retries next tick) and say so once. A flush is never
   * retried, so it always goes in. */
  workers_ensure();
  if (!flush && g_async_queue_length(g_jobs) > 256) {
    if (!g_behind_warned) {
      g_behind_warned = TRUE;
      g_warning("deepcw: inference queue > 256 jobs — workers fall behind, "
                "ticks skipped (SKIM_DEEPCW_WORKERS=%d)", g_tune.workers);
    }
    return;
  }
  st->flush_inflight = flush;
  DcwJob *job = g_new0(DcwJob, 1);
  job->st = st;
  job->T = T;
  job->bins = st->m.bins;
  job->stride = st->m.stride;
  job->w0 = w0;
  job->tile = g_memdup2(st->tile, (gsize)T * st->m.bins * sizeof(float));
  g_atomic_int_inc(&st->refs);
  st->inflight = TRUE;
  g_async_queue_push(g_jobs, job);
}

static void dcw_tick(DcwState *st) {
  if (st->inflight) return;          /* async: one window at a time         */
  if (dcw_outside(st)) return;
  const guint64 w1 = st->frames_abs;
  guint64 w0 = w1 > st->ring_frames ? w1 - st->ring_frames : 0;
  /* a model that emits a row per `stride` hops reads every window on the
   * same grid of rows: a re-read spike then lands where it did last tick */
  w0 += (st->m.stride - w0 % st->m.stride) % st->m.stride;
  if (w1 <= w0) return;
  const guint T = (guint)(w1 - w0);
  if (T < st->minconf_f) return;
  window_stats(st, w0, w1);
  st->ticks++;
  if (!st->gate || st->nomodel) {
    if (g_tune.debug) {
      g_printerr("deepcw: %.2f kHz T=%u closed ratio %.1f dB duty %.2f\n",
                 st->freq_hz / 1000.0, T, st->ratio_db, st->duty);
    }
    /* the over ended (or never was): no draft may linger in the pane */
    if (st->draft->len) { g_string_truncate(st->draft, 0); st->pane_dirty = TRUE; }
    return;
  }
  dcw_tile(st, w0, w1, 0);
  dcw_submit(st, T, w0, FALSE);
}

/* TX-hold flush (decode.h hold_begin, gh#18). The tail guard exists because
 * the model reads the last second of a window badly: the audio there is
 * usually cut mid-character and has no right context. When the operator
 * starts to transmit, that context never comes — the pipeline swallows the
 * band for seconds and resync then abandons the tail, which in search and
 * pounce is the call of the very station being answered. So the window is
 * read once more as it stands, with dead air appended (true: the band is
 * dead for us from here on), and the tail is committed.
 *
 * What the flush may NOT do is mint a truncated call: every other channel
 * is mid-over when the operator keys, and "OH2X" validates where OH2XX was
 * being sent. The last word goes out only when the line has been silent for
 * flush_quiet dits at the LIVE end of the window (more than a character
 * gap: the word is whole); otherwise the flush stops at the last word gap.
 * The live end is not the window end: sdr-for-linux mutes the wire at
 * key-down and reports trx 0.04–0.43 s later (gh#17), so the window ends in
 * exact-zero frames — silence that says nothing about the station —
 * preceded by the mute's own transient: a band cut to zero from one sample
 * to the next is a CLICK in every channel, fade_f frames wide (channelizer
 * prototype + DFT window), and the model reads it as a dit with full
 * confidence ("E", p 1.00, on channel after channel — SAC fixture). The
 * model gets the window up to the live end and nothing behind it. */
static void dcw_flush_try(DcwState *st) {
  if (!st->flush_want || st->inflight) return;
  st->flush_want = FALSE;
  if (st->nomodel || dcw_outside(st)) { dcw_flush_done(st, TRUE); return; }
  const guint64 wend = st->flush_w1;
  const guint64 wmin = wend > st->ring_frames ? wend - st->ring_frames : 0;
  if (wend - wmin < st->minconf_f) { dcw_flush_done(st, TRUE); return; }

  /* The live end. Normal = a frame whose noise (the quietest inner bin — a
   * CW line is narrow, the mute's click is not) sits within ×/÷ 3 of the
   * reference below; everything abnormal at the very end is the mute (or a
   * strong station still keying, whose last word is cut either way). */
  const double fps = st->rate / st->hop;
  const guint look = MIN((guint)(wend - wmin), (guint)llround(2.0 * fps));
  float *q = g_new(float, look);
  for (guint i = 0; i < look; i++) { q[i] = frame_quietest(ring_row(st, wend - look + i)); }
  /* reference = the lower quartile of the frames that carry anything at
   * all: the gaps between marks (a strong station's own keying lifts even
   * its quietest bin), the muted frames left out */
  float *qs = g_new(float, look);
  guint nq = 0;
  for (guint i = 0; i < look; i++) { if (q[i] > 0.0f) qs[nq++] = q[i]; }
  if (nq < 16) { g_free(q); g_free(qs); dcw_flush_done(st, TRUE); return; }
  qsort(qs, nq, sizeof(float), cmp_float);
  const double ref = qs[nq / 4];
  g_free(qs);
  guint64 live = wend;
  const guint64 lo = wend - MIN(look, (guint)llround(0.7 * fps) + st->fade_f);
  while (live > lo) {
    const double v = q[look - (guint)(wend - live) - 1];
    if (v >= ref / 3.0 && v <= ref * 3.0) break;
    live--;
  }
  g_free(q);
  if (live < wend) { live = live > wmin + 2 ? live - 2 : wmin; }   /* its first frames look normal */

  const guint pad = st->flush_pad_f;
  const guint64 w0 = (live - wmin) + pad > st->ring_frames
                         ? live + pad - st->ring_frames : wmin;
  if (live <= w0 || (guint)(live - w0) < st->minconf_f) { dcw_flush_done(st, TRUE); return; }
  window_stats(st, w0, live);
  if (!st->gate) { dcw_flush_done(st, TRUE); return; }
  st->flush_livef = live;
  st->flush_live = (guint)(live - w0);
  dcw_tile(st, w0, live, pad);
  dcw_submit(st, (guint)(live - w0) + pad, w0, TRUE);
}

static void dcw_frame(DcwState *st) {
  /* DFT of the last N samples (oldest first) × Hann → bins −5..+5. */
  float *row = ring_row(st, st->frames_abs);
  float mags[DCW_KEEP];
  for (guint b = 0; b < DCW_KEEP; b++) {
    const float *tr = st->tw_re + b * st->N, *ti = st->tw_im + b * st->N;
    float re = 0, im = 0;
    guint idx = st->spos;                          /* oldest sample        */
    for (guint n = 0; n < st->N; n++) {
      const float w = st->win[n];
      const float x = st->sring[2 * idx] * w, y = st->sring[2 * idx + 1] * w;
      re += x * tr[n] - y * ti[n];
      im += x * ti[n] + y * tr[n];
      idx = (idx + 1 == st->N) ? 0 : idx + 1;
    }
    mags[b] = sqrtf(re * re + im * im);
    row[b] = mags[b];
  }
  if (g_tune.debug > 1 && st->frames_abs % 50 == 30) {
    g_printerr("deepcw: frame %" G_GUINT64_FORMAT " mags", st->frames_abs);
    for (guint b = 0; b < DCW_KEEP; b++) g_printerr(" %.4f", mags[b]);
    g_printerr("\n");
  }
  /* Level (raw units, EMA on the peak bin) and tone offset (centroid on
   * mark frames only — v2's rule: a noisy phase drags the pin). */
  guint p = 0; float fl = 0;
  for (guint b = 1; b < DCW_KEEP; b++) if (mags[b] > mags[p]) p = b;
  {
    /* Noise floor of this frame = the INNER bins (|b| ≤ 3 = ±37.5 Hz,
     * inside the channelizer passband) at least 2 bins off the line. The
     * outer bins sit on the filter roll-off and read tens of dB low, which
     * inflated every SNR and let a −12 dB spur outrank its station. */
    float sum = 0; guint n = 0;
    for (guint b = DCW_HALF - 3; b <= DCW_HALF + 3; b++) {
      if ((gint)b - (gint)p >= 2 || (gint)p - (gint)b >= 2) { sum += mags[b]; n++; }
    }
    fl = n ? sum / n : mags[p];
  }
  /* Level = peak hold with a ~2 s decay (a word gap must not drop it to
   * the noise: the ghost arbitration compares channels at every block).
   * Offset updates only on frames near that peak — noise frames between
   * marks would drag the estimate to the centre (gate-caught: 30 → 14 Hz). */
  const double decay = exp(-(double)st->hop / (2.0 * st->rate));
  st->lvl_ema = MAX((double)mags[p], st->lvl_ema * decay);
  /* Noise floor: what the line bin shows between marks — falls at once,
   * rises slowly (v2's env_lo idea). SNR = peak hold over it, so a 35 dB
   * station and its −20 dB image no longer read the same (the tile's
   * line/floor ratio saturates on the signal's own keying sidebands). */
  /* The line bin's own minima are useless for a strong fast station: an
   * 80 ms window never reaches the noise inside a 48 ms element gap, so a
   * 37 dB station read 29 dB and its −12 dB spur 35 dB (80 m fixture) —
   * the table then parked the station on the spur. The floor is the
   * quietest the OTHER bins have been lately instead: fast down, ~8 s up. */
  if (st->env_lo <= 0.0) { st->env_lo = fl; }
  else { st->env_lo += 0.01 * (fl - st->env_lo); }
  /* The frame's total power in the 11 bins, meaned over the running
   * second: the band-noise statistic (decode.h noise()). Hann bins at
   * their own spacing cover the band 1.5× over, so on a quiet channel
   * the mean is 1.5·N0·(Σw)²·ENBW — the pipeline's median over the bank
   * comes back through set_band_noise as the band's noise density. */
  {
    double tot = 0.0;
    for (guint b = 0; b < DCW_KEEP; b++) tot += (double)mags[b] * mags[b];
    st->nacc += tot;
    if (++st->nacc_n >= MAX((guint)(st->rate / st->hop), 1u)) {
      st->nmean  = st->nacc / st->nacc_n;
      st->nacc   = 0.0;
      st->nacc_n = 0;
    }
  }
  if (mags[p] > 4.0f * fl && mags[p] > 0.5 * st->lvl_ema &&
      p > 0 && p < DCW_KEEP - 1) {
    const double l = log((double)MAX(mags[p - 1], 1e-9f));
    const double c = log((double)MAX(mags[p], 1e-9f));
    const double r = log((double)MAX(mags[p + 1], 1e-9f));
    const double den = l - 2.0 * c + r;
    const double delta = den != 0.0 ? CLAMP(0.5 * (l - r) / den, -0.5, 0.5) : 0.0;
    const double off = ((double)p - DCW_HALF + delta) * DCW_BIN_HZ;
    st->off_ema += 0.05 * (off - st->off_ema);
  }
  st->frames_abs++;
  if ((st->frames_abs + st->tick_phase) % st->tick_frames == 0) { dcw_tick(st); }
}

static gboolean dcw_process(gpointer state, const float *iq, guint nframes,
                            SkimDecode *out) {
  DcwState *st = state;
  memset(out, 0, sizeof(*out));
  if (st->dead) return FALSE;
  if (st->inflight) {
    float *logp = NULL; guint To = 0; guint64 w0 = 0;
    g_mutex_lock(&g_res_lock);
    if (st->res_logp) {
      logp = st->res_logp; To = st->res_T; w0 = st->res_w0;
      st->res_logp = NULL;
    }
    g_mutex_unlock(&g_res_lock);
    if (logp) {
      st->inflight = FALSE;
      if (st->flush_inflight) {
        if (To) { dcw_apply_flush(st, logp, To, w0); }
        else    { dcw_flush_done(st, TRUE); }
      } else if (To) {
        dcw_apply(st, logp, To, w0);
      }
      g_free(logp);
    }
  }
  dcw_flush_try(st);                 /* a hold began while a tick was out  */
  for (guint i = 0; i < nframes; i++) {
    st->samples_abs++;
    /* write position = oldest slot once the ring is full */
    const guint w = (st->spos + st->sfill) % st->N;
    st->sring[2 * w] = iq[2 * i];
    st->sring[2 * w + 1] = iq[2 * i + 1];
    if (st->sfill < st->N) { st->sfill++; }
    else { st->spos = (st->spos + 1) % st->N; }
    if (st->sfill == st->N && ++st->since >= st->hop) {
      st->since = 0;
      dcw_frame(st);
    }
  }
  if (st->out->len == 0) { pane_compose(st); return FALSE; }
  /* One WORD per call (the drain runs every ~256 ms per channel): the
   * extractor and the station table then see the same cadence of hits
   * they were tuned on with v2's per-character stream, instead of one
   * whole-over hit per commit. */
  gsize n = st->out->len;
  {
    const char *sp = strchr(st->out->str, ' ');
    if (sp) { n = (gsize)(sp - st->out->str) + 1; }
  }
  n = MIN(n, (gsize)SKIM_DECODE_TEXT_MAX - 1);
  memcpy(out->text, st->out->str, n);
  out->text[n] = '\0';
  g_string_erase(st->out, 0, (gssize)n);
  st->pane_dirty = TRUE;             /* the word leaves the region       */
  pane_compose(st);
  out->confidence     = CLAMP(st->out_conf, 0.0, 1.0);
  out->freq_offset_hz = st->off_ema;
  out->speed          = st->wpm;
  out->snr_db         = st->snr_db;
  out->pane_own       = FALSE;
  return TRUE;
}

static double dcw_level(gpointer state) { return ((DcwState *)state)->lvl_ema; }
static double dcw_noise(gpointer state) { return ((DcwState *)state)->nmean; }
static void dcw_set_band_noise(gpointer state, double noise, double enbw_hz) {
  DcwState *st = state;
  if (noise > 0 && enbw_hz > 0) { st->band_n0 = noise / (1.5 * enbw_hz); }
}
static double dcw_tone_offset_hz(gpointer state) { return ((DcwState *)state)->off_ema; }
static void dcw_set_freq(gpointer state, double freq_hz) { ((DcwState *)state)->freq_hz = freq_hz; }

/* TX hold begins: read the tail to its end now (dcw_flush_try). */
static void dcw_hold_begin(gpointer state) {
  DcwState *st = state;
  if (st->dead || !g_tune.flush) return;
  st->flush_want = TRUE;
  st->flush_w1 = st->frames_abs;
  dcw_flush_try(st);
}

/* TX hold ends: the channel missed audio — start the window afresh, keep
 * the level/offset tracking and any text already committed. Nothing before
 * this frame commits any more (the audio after the gap is no right context
 * for the audio before it); a flush still in flight takes the cursor jump
 * with it (dcw_flush_done). */
static void dcw_resync(gpointer state) {
  DcwState *st = state;
  if (st->dead) return;
  st->sfill = 0; st->spos = 0; st->since = 0;
  if (st->flush_want) {              /* a tick was out through the whole hold */
    dcw_flush_try(st);
    st->flush_want = FALSE;
  }
  if (st->inflight && st->flush_inflight) {
    st->resync_due = TRUE;
    st->resync_at = st->frames_abs;
  } else {
    if (g_tune.flush) { dcw_close_word(st); }   /* before the cursor moves */
    st->committed = st->frames_abs;
    st->last_space = TRUE;
    st->space_t = 0;
    if (st->draft->len) { g_string_truncate(st->draft, 0); st->pane_dirty = TRUE; }
  }
  pane_compose(st);
}

static gboolean dcw_take_pane_op(gpointer state, SkimPaneOp *op) {
  DcwState *st = state;
  if (!st->ops || !st->ops->len) return FALSE;
  *op = g_array_index(st->ops, SkimPaneOp, 0);
  g_array_remove_index(st->ops, 0);
  return TRUE;
}

void skim_decode_deepcw_debug(gpointer state, SkimDeepcwDebug *dbg) {
  const DcwState *st = state;
  memset(dbg, 0, sizeof(*dbg));
  dbg->gate = st->gate; dbg->ratio_db = st->ratio_db; dbg->duty = st->duty;
  dbg->wpm = st->wpm; dbg->frames_abs = st->frames_abs;
  dbg->committed = st->committed; dbg->ticks = st->ticks; dbg->dead = st->dead;
  dbg->inflight = st->inflight;
  dbg->draft_len = (guint)st->draft->len; dbg->pane_open = st->pane_open;
  dbg->line_bin = st->line_bin; dbg->model = st->m;
}

const SkimDecodeBackend *skim_decode_deepcw(void) {
  static const SkimDecodeBackend backend = {
    .name           = "deepcw",
    .channel_new    = dcw_channel_new,
    .channel_free   = dcw_channel_free,
    .process        = dcw_process,
    .level          = dcw_level,
    .tone_offset_hz = dcw_tone_offset_hz,
    .set_freq       = dcw_set_freq,
    .take_aux_text  = NULL,
    .take_pane_op   = dcw_take_pane_op,
    .resync         = dcw_resync,
    .hold_begin     = dcw_hold_begin,
    .noise          = dcw_noise,
    .set_band_noise = dcw_set_band_noise,
    .snr_in_500hz   = TRUE,
  };
  return &backend;
}
