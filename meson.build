project('skimmer-for-linux', 'c',
  version : '0.5.0',
  license : 'GPL-3.0-or-later',
  default_options : [
    'c_std=c11',
    'warning_level=2',
    'buildtype=debugoptimized',
  ],
)

add_project_arguments('-D_GNU_SOURCE', language : 'c')
add_project_arguments('-DSKIMMER_VERSION="@0@"'.format(meson.project_version()),
                      language : 'c')

# --- Dependencies -----------------------------------------------------------
# The engine is GLib-only (headless). The app adds GTK4/libadwaita. As milestones
# land, their deps are added here: M1 → libwebsockets (TCI client), M2 → fftw3f
# (+ vendored WDSP resampler). They are declared now because they are already on
# the system (sdr-for-linux uses them) and the engine will reach for them soon.
cc        = meson.get_compiler('c')
gnome     = import('gnome')  # used in data/ for post-install icon/desktop DB refresh
glib_dep  = dependency('glib-2.0')            # headless engine
gio_dep   = dependency('gio-2.0')             # M6: RBN telnet server sockets
gtk_dep   = dependency('gtk4')                # app front-end
adw_dep   = dependency('libadwaita-1')        # app control surface
m_dep     = cc.find_library('m', required : false)
lws_dep   = dependency('libwebsockets')       # M1: TCI client transport
fftw3f_dep  = dependency('fftw3f')            # M2: channelizer FFT (float)
fftw3_dep   = dependency('fftw3')             # WDSP fir.c min-phase path (double)
threads_dep = dependency('threads')
curl_dep  = dependency('libcurl', version : '>=7.85')  # app: MASTER.SCP updater

# WDSP subset (FIR designer + resampler) — declares wdsp_dep. VENDOR.md there
# records provenance and the subset rationale.
subdir('vendor/wdsp')

engine_inc = include_directories('src/engine', 'vendor/onnxruntime')
# ONNX Runtime is NEVER linked: decode_deepcw dlopen()s it at run time
# (vendor/onnxruntime/VENDOR.md) — only dlopen/dlsym are needed.
dl_dep = cc.find_library('dl', required : false)

# --- Engine (headless, GLib-only) -------------------------------------------
# Grows milestone by milestone. M0: skeleton modules that build
# and expose the architecture; no pipeline wired yet.
engine_sources = [
  'src/engine/tci_client.c',   # M1: WS client, IQ ingest, conjugate, outgoing SPOT
  'src/engine/channelizer.c',  # M2: polyphase filter bank → complex channels
  'src/engine/decode_cw.c',    # M3: CW backend (implements decode.h)
  'src/engine/decode_cw_v2.c', # CW v2: semi-Markov Viterbi (QSB-proof)
  'src/engine/decode_rtty.c',  # M7: RTTY backend (Baudot FSK)
  'src/engine/ort_shim.c',     # ONNX Runtime C API behind dlopen (optional)
  'src/engine/decode_deepcw.c',# DeepCW neural CW backend (Conformer + CTC)
  'src/engine/cw_reader.c',    # neural over re-reader (TCN+CTC, pane-only)
  'src/engine/pane_log.c',     # phase B: pane text + live over region (ops)
  'src/engine/freq_table.c',   # gh#41: the pane's histories, one per frequency
  'src/engine/cw_words.c',     # role of a whole CW token (pane tints by it)
  'src/engine/tone_split.c',   # per-channel carrier splitter (multi-signal)
  'src/engine/station.c',      # M5: per-frequency station tracker
  'src/engine/callsign.c',     # M4: extraction + validation
  'src/engine/spot_out.c',     # M5/M6: spot policy — dedup, rate, sinks
  'src/engine/dup_query.c',    # logbook dup lookup (UDP 2238) → spot colour
  'src/engine/rbn_feed.c',     # M6: RBN telnet server (CW Skimmer dialect)
  'src/engine/spectrum.c',     # M8: band spectrum rows for the waterfall
  'src/engine/decode_tap.c',   # gh#28 bench: decode tap line format
  'src/engine/feed_twins.c',   # gh#29: the feed's memory of look-alikes nearby
  'src/engine/pipeline.c',     # M5: the engine assembled end to end
]
engine_deps = [glib_dep, gio_dep, lws_dep, wdsp_dep, fftw3f_dep, m_dep, dl_dep]

engine_lib = static_library('skimmer-engine',
  engine_sources,
  include_directories : engine_inc,
  dependencies : engine_deps,
)

# --- Gates (offline tests + live probes, sdr-for-linux house style) ---------
# M1: offline gate — mock TCI server + skim_tci_client round-trip (handshake,
# Stream reassembly, conjugate orientation, spot plumbing).
skimmer_tci_test = executable('skimmer-tci-test',
  ['src/tci_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('tci-client', skimmer_tci_test, timeout : 60)

# M1: live gate — IQ ingest + orientation eyeball check against a running
# sdr-for-linux (ws://host:40001).
executable('skimmer-tci-probe',
  ['src/tci_probe_main.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)

# gh#28 bench: record a whole TCI session (cf32 + .meta + .events: retunes,
# holes, TX) beside the running app — a second client changes nothing on
# the radio — for skimmer-replay to replay as the live pipeline saw it.
executable('skimmer-iq-record',
  ['src/iq_record_main.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)

# gh#28 bench: score a replay's RBN tap against RBN's daily archive (call ×
# band × hour: confirmed / look-alike / unconfirmed, recall over the EU
# referee inside the recorded span), or two taps against each other.
executable('skimmer-rbn-score',
  ['src/rbn_score_main.c'],
  dependencies : [glib_dep],
)

# M3 A/B harness: offline decode of a probe-recorded cf32 sample through the
# full pipeline — decoder versions diff on the same off-air corpus.
executable('skimmer-replay',
  ['src/replay_main.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)

# M2: WDSP subset smoke — headers compile against our c11, fir_bandpass +
# create_resample link and behave (the sdrfl-wdsp-smoke counterpart).
skimmer_wdsp_smoke = executable('skimmer-wdsp-smoke',
  ['src/wdsp_smoke.c'],
  dependencies : [wdsp_dep, m_dep],
  # includes WDSP's comm.h, which needs the GNU dialect (see vendor/wdsp/meson.build)
  override_options : ['c_std=gnu11'],
)
test('wdsp-smoke', skimmer_wdsp_smoke, timeout : 30)

# M2: offline gate — polyphase channelizer on synthetic tones (isolation,
# alias rejection, phase preservation, CPU headroom).
skimmer_chan_test = executable('skimmer-chan-test',
  ['src/chan_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('channelizer', skimmer_chan_test, timeout : 120)

# M8: offline gate — spectrum tap orientation (+f ABOVE centre) at every
# rate, bin/row bookkeeping, byte dynamic range, pipeline enable/TX-hold.
skimmer_spectrum_test = executable('skimmer-spectrum-test',
  ['src/spectrum_test.c', 'src/app/wf_compose.c'],   # composer is GLib-only
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('spectrum', skimmer_spectrum_test, timeout : 120)

# M3: offline gate — CW backend on synthetic keying (speeds, SNR, jitter,
# QSB, speed change, squelch-on-noise, channelizer integration).
skimmer_cw_test = executable('skimmer-cw-test',
  ['src/cw_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('cw-decode', skimmer_cw_test, timeout : 120)

# M7: offline gate — RTTY backend on synthetic Baudot FSK (ITA2 bit-vector
# truth, offsets, figures/UOS, reversed polarity, AWGN/QSB/selective fade,
# squelch on noise/CW/two-carrier, wide-passband channelizer integration).
skimmer_rtty_test = executable('skimmer-rtty-test',
  ['src/rtty_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('rtty-decode', skimmer_rtty_test, timeout : 120)

# DeepCW: offline gate — tile builder (bin seating, +30 Hz offset sign,
# level, gate on keyed vs noise), the pure commit rule on synthetic CTC
# matrices, and — only when SKIM_ORT_LIB / SKIM_DEEPCW_MODEL resolve — the
# real model on a synthetic keyed tone (exit 77 = SKIP otherwise).
skimmer_deepcw_test = executable('skimmer-deepcw-test',
  ['src/deepcw_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
# SKIM_DEEPCW_SYNC=1: the backend batches inference on worker threads, so in
# async mode it is the scheduler that decides whether a character was already
# committed when the TX hold cuts in -- the "flush" checks then compare two
# snapshots that both move, and the gate failed 17 runs in 20. Inference
# inline makes the gate a test of the decode logic, which is what it asserts.
test('deepcw-decode', skimmer_deepcw_test, timeout : 300,
  env : ['SKIM_DEEPCW_SYNC=1'])

# gh#27: offline gate — the dB of a spot is SNR in 500 Hz (CW Skimmer's
# scale): the channel's noise bandwidth from the taps against white noise
# through the bank, then synthetic stations of known SNR500 through the
# whole offline pipeline, per backend (DeepCW when the model resolves),
# a sweep at the channel centre and one SNR across the channel.
skimmer_snr_test = executable('skimmer-snr-test',
  ['src/snr_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('snr-scale', skimmer_snr_test, timeout : 300,
  env : ['SKIM_DEEPCW_SYNC=1'])

# Tone splitter: offline gate — sideband immunity, Δf 50/30 Hz splits with
# both texts copied, Δf 15 Hz contested, slot TTL collapse/re-engage, and the
# WHOLE offline pipeline with SKIM_TONE_SPLIT=1 (both calls, no mutations).
skimmer_split_test = executable('skimmer-split-test',
  ['src/split_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('tone-split', skimmer_split_test, timeout : 120)

# M4: offline gate — callsign validity (ITU allocation), labelled-corpus
# precision/recall, fragment feeds, dictionary boost, noise fuzz.
skimmer_call_test = executable('skimmer-call-test',
  ['src/call_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('callsign', skimmer_call_test, timeout : 60)

# Logbook dup lookup gate: mock log-for-linux UDP responder — verdict
# round-trips (newline answers), silence→UNKNOWN, TTL cache, re-ask
# suppression, and the shared verdict→colour rule.
skimmer_dup_test = executable('skimmer-dup-test',
  ['src/dup_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('dup-lookup', skimmer_dup_test, timeout : 60)

# Decode pane gate: SkimPaneLog op semantics — the ONE applier the app's
# decode pane is built on (the neural reader that once fed it richer ops
# is gone; the units keep the applier honest).
skimmer_pane_test = executable('skimmer-pane-test',
  ['src/pane_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('decode-pane', skimmer_pane_test, timeout : 120)

# M5: offline gate — station tracker units, spot policy units, and the WHOLE
# pipeline over a real WebSocket against a mock TCI server (spots come back).
skimmer_spot_test = executable('skimmer-spot-test',
  ['src/spot_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('spot-pipeline', skimmer_spot_test, timeout : 120)

# M6: offline gate — the RBN telnet feed: login handshake, cluster line
# format, multi-client broadcast; then the OFFLINE pipeline against a local
# telnet sink (CQ-only etiquette, dedup, exact kHz, no unvalidated calls).
skimmer_rbn_test = executable('skimmer-rbn-test',
  ['src/rbn_test.c'],
  include_directories : include_directories('src'),
  dependencies : engine_deps,
  link_with : engine_lib,
)
test('rbn-feed', skimmer_rbn_test, timeout : 120)

# gh#15: offline gate — the MASTER.SCP updater against a mock HTTP server:
# the good path, every way a server or a download can be wrong (the old file
# and the loaded dictionary must survive each), the persisted rate limits,
# and the app handle (main loop never blocked, teardown never waits).
skimmer_scp_test = executable('skimmer-scp-test',
  ['src/scp_test.c', 'src/app/scp_update.c'],      # updater is GTK-free
  include_directories : [include_directories('src'), engine_inc],
  dependencies : engine_deps + [curl_dep],
  link_with : engine_lib,
)
test('scp-update', skimmer_scp_test, timeout : 180)

# --- Application ------------------------------------------------------------
executable('skimmer-for-linux',
  ['src/app/main.c', 'src/app/wf_compose.c', 'src/app/wf_view.c',
   'src/app/scp_update.c'],
  include_directories : engine_inc,
  dependencies : [gtk_dep, adw_dep, glib_dep, gio_dep, curl_dep],
  link_with : engine_lib,
  install : true,
  c_args : ['-DSKIMMER_DATADIR="@0@"'.format(
    get_option('prefix') / get_option('datadir') / 'skimmer-for-linux')],
)

subdir('data')   # .desktop + icon + AppStream metainfo (install only)
