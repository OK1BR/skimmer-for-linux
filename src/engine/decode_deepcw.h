/* decode_deepcw.h — DeepCW neural CW backend (Conformer + CTC over a
 * log-magnitude spectrogram of 12.5 Hz bins × 15 ms hops; models by e04,
 * https://github.com/e04/deepcw-engine — the first one, of June 2026,
 * AGPL-3.0-only; the v2 pair of October 2026, MIT).
 *
 * Implements decode.h on the channelizer's complex baseband: a 20-point
 * Hann DFT per 16 ms gives the model's 12.5 Hz bins straight from the
 * 250 Hz channel (no audio path). What a model wants of its tile comes
 * from its metadata (SkimDeepcwModel below): a 65-bin model gets the
 * channel's ±5 bins seated at the tile centre and zeros beside them
 * (offline-verified equal to full audio), a narrow one its bins around the
 * window's line; the window is scaled to its peak (the first model: it is
 * scale-invariant only over a range real IQ falls below) or divided by its
 * noise level, as the model was trained. Inference runs on the ENGINE
 * thread, on the
 * channel's own frame clock (replays stay deterministic), only on channels
 * whose window shows a keyed line above the floor, and text is committed
 * as soon as a character sits ≥ tail seconds before the window end; the
 * whole ring is re-read every tick (full left context) and a frame cursor
 * keeps anything from being emitted twice.
 *
 * ONNX Runtime is dlopen-ed (ort_shim.c) and the model file resolved at run
 * time (SKIM_DEEPCW_MODEL, else the user data dir); when either is missing
 * skim_decode_deepcw_available() says why and the pipeline stays on v2.
 *
 * Inference runs on SKIM_DEEPCW_WORKERS (2) threads by default — the engine
 * thread only snapshots a window and later commits the result — or INLINE
 * with SKIM_DEEPCW_SYNC=1, which skimmer-replay sets so that a replay is
 * deterministic (results land in stream order, never a wall-clock race).
 *
 * Part of skimmer-for-linux. GPL-3.0-or-later.
 */
#ifndef SKIMMER_DECODE_DEEPCW_H
#define SKIMMER_DECODE_DEEPCW_H

#include "decode.h"

G_BEGIN_DECLS

/* The backend singleton (static vtable). */
const SkimDecodeBackend *skim_decode_deepcw(void);

/* Runtime + model resolvable and loaded (cached; the first call loads).
 * FALSE + error names what is missing — the app shows it on the engine
 * row, the pipeline logs it and falls back. */
gboolean skim_decode_deepcw_available(GError **error);

/* Resolved model path — SKIM_DEEPCW_MODEL, else the file set_model() named
 * if the models directory has it, else the strongest model installed there
 * (skim_decode_deepcw_resolve_model). Informational, not necessarily
 * existing. Caller frees. */
char *skim_decode_deepcw_model_path(void);

/* What a model file asks of its caller: deepcw-engine's metadata, read
 * from "<model>.json" beside the model. */
typedef struct {
  guint    bins;        /* spectrogram_frequency_bins: 65, or 3 (the narrow
                         * model: the line's bin and one either side)     */
  guint    stride;      /* output_time_stride: hops per row of the output */
  gboolean noise_norm;  /* normalization "noise_q<NN>_log1p": the window
                         * divided by its noise level; FALSE = "log1p",
                         * which this backend scales to the window's peak */
  double   noise_q;     /* noise_level_quantile                           */
} SkimDeepcwModel;
/* The contract of the model at model_path. No metadata file = the first
 * published model's (65 bins, a row per hop, "log1p"). FALSE + error when
 * the metadata describes a model this backend cannot feed or read. */
gboolean skim_decode_deepcw_model_contract(const char *model_path,
                                           SkimDeepcwModel *m, GError **error);

/* The models of this machine: every *.onnx in the models directory
 * (~/.local/share/skimmer-for-linux/models/deepcw/, or `dir`) whose metadata
 * this backend can feed, the strongest first — v2 standard, v2 narrow, the
 * first model (v1), anything else — then by file name. A model is told by
 * its metadata, never by its name: upstream's first model and its v2
 * standard model are both called model.onnx. */
typedef struct {
  char           *file;      /* file name in the directory                 */
  char           *path;
  SkimDeepcwModel contract;
  const char     *kind;      /* "v2 standard", "v2 narrow", "v1", "other"  */
  int             rank;      /* 0 = the strongest                          */
} SkimDeepcwModelFile;
char      *skim_decode_deepcw_models_dir(void);              /* caller frees */
GPtrArray *skim_decode_deepcw_models(const char *dir);       /* of SkimDeepcwModelFile*;
                                                              * g_ptr_array_free(a, TRUE) */
/* The path a choice resolves to: `file` if the directory has that model,
 * else the strongest one there, else "<dir>/model.onnx" (nothing is
 * installed — the path the error will name). Caller frees. */
char *skim_decode_deepcw_resolve_model(const char *dir, const char *file);
/* The model file for the NEXT session — a file name in the models
 * directory; NULL or "" = the strongest installed. Follow with
 * skim_decode_deepcw_reset() to make a loaded session let go. */
void skim_decode_deepcw_set_model(const char *file);

/* "1.30.0 via libonnxruntime.so.1, CUDA:0" once loaded, NULL before. */
const char *skim_decode_deepcw_runtime_info(void);
/* Which model is loaded and what it asks for — "model_narrow.onnx — v2
 * narrow (3 bins, a row per 2 hops, noise-normalised)" — once loaded, NULL
 * before. */
const char *skim_decode_deepcw_model_info(void);

/* Inference device for the NEXT session: "cpu" (default) or "cuda"
 * (SKIM_DEEPCW_DEVICE is the env spelling for replays). A device that is
 * not usable falls back to the CPU — runtime_info says so. */
void skim_decode_deepcw_set_device(const char *device);
/* Drop the loaded session so the next use reloads it (device change,
 * model change). Safe while the pipeline is stopped; workers still
 * finishing a window keep the old session alive until they are done. */
void skim_decode_deepcw_reset(void);

/* --- test hooks (skimmer-deepcw-test) ------------------------------------ */
typedef struct {
  gboolean gate;             /* last tick's gate verdict                  */
  double   ratio_db;         /* line over floor, last gated window        */
  double   duty;             /* keyed duty, last window                   */
  double   wpm;              /* dit estimate → WPM (0 = unknown)          */
  guint64  frames_abs;       /* frames seen                               */
  guint64  committed;        /* commit cursor (abs frame)                 */
  guint    ticks;            /* inference runs so far                     */
  gboolean dead;             /* unusable rate / no runtime                */
  gboolean inflight;         /* async: a window is at the workers         */
  guint    draft_len;        /* chars of tail-guard draft from the last tick */
  gboolean pane_open;        /* an over region is open in the pane        */
  guint    line_bin;         /* strongest of the 11 channel bins (5 = the
                              * channel centre) in the last window read   */
  SkimDeepcwModel model;     /* the contract the channel was built on     */
} SkimDeepcwDebug;
void skim_decode_deepcw_debug(gpointer state, SkimDeepcwDebug *dbg);

/* The commit rule on a raw CTC log-prob matrix (logp[T][42], window =
 * abs frames [w0, w0+T)): greedy collapse; every spike that sits ≥ tail
 * frames before the window end and beyond the cursor (+ margin frames for
 * characters — a re-placed copy of the last committed character lands
 * within ±2 frames) is appended to out; *cursor moves to the last
 * committed spike, *last_space squeezes consecutive spaces. Returns the
 * number of committed characters; *conf = their mean posterior. Pure —
 * no state, no model. */
guint skim_deepcw_commit(const float *logp, guint T, guint64 w0,
                         guint64 *cursor, guint tail, guint margin,
                         gboolean *last_space, GString *out, double *conf);

/* The same rule, plus the DRAFT: the spikes INSIDE the tail guard (beyond
 * the cursor/margin, spaces squeezed on from the final text) are the
 * model's current reading of the not-yet-final tail; its RELIABLE PREFIX
 * is appended to `draft` — the reading is cut at the first spike closer
 * than draft_min frames to the window end or below the draft_p posterior
 * (0 / 0.0 = the whole tail). Display only (the pane shows it dim), re-read
 * at the next tick; the cursor and last_space move only for final
 * characters. NULL for draft behaves exactly like skim_deepcw_commit. */
/* *space_t = frame of the last committed word gap (0 = none): a gap the
 * model placed ON or just before the cursor still passes unless it is a
 * re-read of that committed gap. */
guint skim_deepcw_commit_ex(const float *logp, guint T, guint64 w0,
                            guint64 *cursor, guint tail, guint margin,
                            gboolean *last_space, guint64 *space_t,
                            GString *out, double *conf,
                            GString *draft, guint draft_min, double draft_p);

/* The same rule on the output of a model that emits one row per `stride`
 * hops (logp[T][42] covers T·stride hops): every frame argument and every
 * frame written back still counts hops. stride 1 is skim_deepcw_commit_ex. */
guint skim_deepcw_commit_rows(const float *logp, guint T, guint stride, guint64 w0,
                              guint64 *cursor, guint tail, guint margin,
                              gboolean *last_space, guint64 *space_t,
                              GString *out, double *conf,
                              GString *draft, guint draft_min, double draft_p);

G_END_DECLS

#endif /* SKIMMER_DECODE_DEEPCW_H */
