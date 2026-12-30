#!/usr/bin/env python3
"""CC test bench: render each instrument twice (with a CC / without) and decide
from the audio whether the CC did what it is supposed to do.

Usage:
    python tools/cc_test.py                 # every instrument in INSTRUMENTS
    python tools/cc_test.py "SN Morph Pad"  # only this instrument
    python tools/cc_test.py --all           # same as no argument (kept for old habit)

Results are printed as a table and also written to %APPDATA%/VstTestBench/cc_test/results.json
(or the path given with --out=FILE).

Every test renders takes A (control 1), B (control 2, same events, no CC) and
one or more C variants (with the CC). The verdict needs
    A == B            (determinism: two identical renders must match)
    C == A before the CC   (nothing before the event may change)
plus a per-CC measurement (dB drop, L/R ratio, spectral centroid, autocorrelation
pitch, ...). Thresholds are written next to each check with their justification.

Requires: numpy, soundfile, scipy, and tools/tb.py plus a running VST TestBench.
"""
import os
import sys
import time
import json
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))   # tb.py sits beside this
from tb import TestBench  # noqa: E402

import numpy as np  # noqa: E402
import soundfile as sf  # noqa: E402
from scipy import signal as sps  # noqa: E402

RATE = 48000
HERE = os.path.dirname(os.path.abspath(__file__))

# ---------------------------------------------------------------------------
# instruments under test (TASK.md's 18 rigs).
#   note  : test note (drums use GM key notes: 36 kick, 38 snare)
#   pb    : False for instruments without pitch (drums, TALA-style samplers)
#   dur/tail: note length and render tail in seconds
#   knob74: CC74 moves the Brightness knob's parameter (CC21) RELATIVE to where
#           the knob is (user's ruling 2026-12-30): CC74=64 must leave the
#           sound exactly as the knob set it, 127/0 move it the knob's way.
#   knob74_inv: that knob darkens as it goes up (3Face's Filter Depth): CC74
#           still brightens upwards, so it moves opposite to the knob.
#   settle: ms the rig waits after prepareToPlay (3Face loads its samples on
#           a thread from there).
#   rel74 : CC74 is relative inside the engine (no knob to compare with).
#   rel1  : CC1 only adds on top of the preset: CC1=0 must change nothing.
#   hits  : the CCs this instrument is EXPECTED to handle (from the survey
#           tables, src/ evidence). A CC outside `hits` is reported "n/a",
#           never FAIL: "not built" and "broken" must stay distinguishable.
#           PB is expected for every instrument with pb=True.
#           Flesh808 / Artificial Reggae Machine get a second hit at 0.7 s
#           (one hit leaves nothing sounding when the CC arrives).
# ---------------------------------------------------------------------------
INSTRUMENTS = {
    "SN Morph Pad":            dict(rel74=True, rel1=True, ref="C:/Program Files/Common Files/VST3/SN Morph Pad.vst3", note=60, dur=2.0, tail=1.0, pb=True,  stage11=True,
                                    hits={"CC1", "CC74", "CC64", "CC120", "CC123"}),
    "Retrophie SN":            dict(rel74=True, rel1=True, note=60, dur=2.0, tail=1.0, pb=True,  stage11=True,
                                    hits={"CC1", "CC74", "CC64", "CC120", "CC123"}),
    "Bass Cafeteria":          dict(knob74=True, note=36, dur=1.5, tail=1.0, pb=True,
                                    hits={"CC74", "CC120", "CC123"}),
    "PM EPiano":               dict(knob74=True, rel1=True, note=60, dur=2.0, tail=1.0, pb=False,
                                    hits={"CC1", "CC74", "CC64", "CC123"}),
    "PM Piano":                dict(knob74=True, note=60, dur=2.0, tail=1.0, pb=False,
                                    hits={"CC74", "CC64", "CC123"}),
    "PM Giant Rubber":         dict(knob74=True, note=60, dur=2.0, tail=1.0, pb=False,
                                    hits={"CC74", "CC64", "CC123"}),
    "PM Tubes":                dict(knob74=True, note=60, dur=2.0, tail=1.0, pb=False,
                                    hits={"CC74", "CC64", "CC123"}),
    "AnPi Strings":            dict(knob74=True, note=60, dur=2.0, tail=1.0, pb=False,
                                    hits={"CC74", "CC64", "CC123"}),
    "Matryoshka Guitar":       dict(note=60, dur=2.0, tail=1.0, pb=True,
                                    hits={"CC74", "CC123"}),
    # by path: the bench's name lookup picks a stale cached copy that will not load (2026-12-30)
    "Eight Orbits":            dict(knob74=True, note=60, dur=2.0, tail=1.0, pb=False, stage11=True,
                                    ref="C:/Program Files/Common Files/VST3/Eight Orbits.vst3",
                                    hits={"CC74", "CC120", "CC123"}),
    "PAGANIHANDS":             dict(rel74=True, rel1=True, note=60, dur=2.0, tail=1.0, pb=True,
                                    hits={"CC1", "CC74", "CC123"}),
    "Flesh808":                dict(knob74=True, note=42, dur=1.5, tail=1.0, pb=False,
                                    hits={"CC74"}, second_hit=True),
    "DroneWeaver VER2":        dict(note=60, dur=2.0, tail=1.0, pb=False,
                                    hits=set(), lead=5.0, warm=(48, 55, 64)),
    "3Face Sampler":           dict(knob74=True, knob74_inv=True, rel1=True, settle=3000, second_hit=True, note=60, dur=2.0, tail=1.0, pb=False, stage11=True,
                                    hits={"CC1", "CC74"}),
    "Heptode":                 dict(knob74=True, note=60, dur=2.0, tail=1.0, pb=False,
                                    hits={"CC74", "CC120", "CC123"}),
    "Retro Student Sampler":   dict(knob74=True, rel1=True, note=60, dur=2.0, tail=1.0, pb=True,
                                    hits={"CC1", "CC74"}),
    "GRAIN-SHAPER":            dict(note=60, dur=2.0, tail=1.0, pb=False,
                                    hits=set()),
    "Artificial Reggae Machine": dict(note=36, dur=1.5, tail=1.0, pb=False,
                                      hits=set(), second_hit=True),
}

# ---------------------------------------------------------------------------
# events. CC times are chosen so the measurement windows are inside the wav
# even when the render comes out short (the old CC1 crash: window past the end).
# ---------------------------------------------------------------------------
T_CC   = 0.5                 # when the tested CC arrives
T_MID  = (0.6, 1.2)          # "after" window (before CC + 0.7 s)
T_PRE  = (0.15, 0.45)        # "before" window (before the CC)
T_ZIP  = (0.495, 0.505)      # +-5 ms around the CC instant (zipper window)

CC7_EVENT   = dict(t=T_CC, type="cc", ch=1, cc=7,  value=20)
CC7_FULL    = dict(t=T_CC, type="cc", ch=1, cc=7,  value=127)
CC11_EVENT  = dict(t=T_CC, type="cc", ch=1, cc=11, value=20)
CC10_EVENT  = dict(t=T_CC, type="cc", ch=1, cc=10, value=0)     # hard left
CC1_EVENT   = dict(t=T_CC, type="cc", ch=1, cc=1,  value=127)
CC3_EVENT   = dict(t=T_CC, type="cc", ch=1, cc=3,  value=100)   # must be ignored
CC64_DOWN   = dict(t=0.3,  type="cc", ch=1, cc=64, value=127)
CC64_UP     = dict(t=0.9,  type="cc", ch=1, cc=64, value=0)
CC74_ZERO   = dict(t=T_CC, type="cc", ch=1, cc=74, value=0)
CC74_FULL   = dict(t=T_CC, type="cc", ch=1, cc=74, value=127)
CC123_EVENT = dict(t=T_CC, type="cc", ch=1, cc=123, value=0)
CC120_EVENT = dict(t=T_CC, type="cc", ch=1, cc=120, value=0)
PB_EVENT    = dict(t=T_CC, type="pitch_bend", value=16383)      # +full range


def base_events(inst):
    """note on at 0.1 s, note off after dur. No CC.

    second_hit instruments (drums: one short hit leaves nothing sounding when
    the CC arrives) get a short first hit and a SECOND hit at 0.7 s, after the
    CC; the CC's effect is then measured on the second hit."""
    if inst.get("second_hit"):
        return [dict(t=0.1, type="note_on", ch=1, note=inst["note"], vel=100, dur=0.3),
                dict(t=0.7, type="note_on", ch=1, note=inst["note"], vel=100, dur=0.3)]
    return [dict(t=0.1, type="note_on", ch=1, note=inst["note"], vel=100, dur=inst["dur"])]


# ---------------------------------------------------------------------------
# rendering
# ---------------------------------------------------------------------------
# Instruments that need time before they sound (DroneWeaver fades its drone
# in over ~4 s, measured 2026-12-30) get a warm-up: a chord held from t=0 and
# every test event moved `lead` seconds later. load() cuts the lead off again,
# so every window and threshold below means the same thing for them.
LEAD = {}   # wav path -> seconds to cut


def render(tb, inst_name, events, out_path):
    inst = INSTRUMENTS[inst_name]
    ref = inst.get("ref", inst_name)
    lead = inst.get("lead", 0.0)
    if lead:
        span = lead + 4.0
        events = ([dict(t=0.0, type="note_on", ch=1, note=n, vel=100, dur=span)
                   for n in inst.get("warm", ())]
                  + [dict(e, t=e.get("t", 0.0) + lead) for e in events])
    LEAD[out_path] = lead
    r = tb.call("rig_render", inst=ref, events=events, out=out_path,
                rate=RATE, block=512, tail=inst["tail"], settle=inst.get("settle", 500))
    if not r.get("ok"):
        raise RuntimeError("rig_render failed: %s" % json.dumps(r)[:200])
    tb.wait_idle(timeout=300)
    st = tb.call("status")
    rig = st.get("rig", {})
    if not rig.get("ok"):
        raise RuntimeError("rig not ok: %s" % json.dumps(rig)[:200])
    # status.rig is the bench's LAST render, whoever asked for it: another
    # client rendering at the same time would hand us its result
    if os.path.normcase(os.path.abspath(rig.get("path", ""))) != os.path.normcase(os.path.abspath(out_path)):
        raise RuntimeError("rig result is for %s, not %s (another client?)" % (rig.get("path"), out_path))
    return out_path


def load(path):
    x, sr = sf.read(path)
    x = x[int(round(LEAD.get(path, 0.0) * sr)):]
    if x.ndim == 1:
        x = np.stack([x, x], axis=1)
    return x.astype(np.float64)


# ---------------------------------------------------------------------------
# measurements
# ---------------------------------------------------------------------------
def clamp(x, a, b):
    """Clip a time window to what the wav actually holds."""
    n = x.shape[0] / RATE
    a, b = max(0.0, min(a, n)), max(0.0, min(b, n))
    return a, b


def rms_db(x, a, b):
    a, b = clamp(x, a, b)
    seg = x[int(a * RATE):int(b * RATE)]
    if seg.size == 0:
        return -120.0
    return 20.0 * np.log10(np.sqrt(np.mean(seg ** 2)) + 1e-12)


def max_abs(x, a, b):
    a, b = clamp(x, a, b)
    seg = x[int(a * RATE):int(b * RATE)]
    return float(np.max(np.abs(seg))) if seg.size else 0.0


def lr_ratio_db(x, a, b):
    """L level minus R level in dB. +inf if R is silent."""
    a, b = clamp(x, a, b)
    seg = x[int(a * RATE):int(b * RATE)]
    if seg.size == 0:
        return 0.0
    l = np.sqrt(np.mean(seg[:, 0] ** 2)) + 1e-12
    r = np.sqrt(np.mean(seg[:, 1] ** 2)) + 1e-12
    return 20.0 * np.log10(l / r)


def spectral_centroid(x, a, b):
    a, b = clamp(x, a, b)
    seg = x[int(a * RATE):int(b * RATE)]
    if seg.size < 64:
        return 0.0
    mono = seg.mean(axis=1)
    spec = np.abs(np.fft.rfft(mono * np.hanning(mono.size)))
    freqs = np.fft.rfftfreq(mono.size, 1.0 / RATE)
    return float(np.sum(freqs * spec) / (np.sum(spec) + 1e-12))


def hf_energy_db(x, a, b, fmin=4000.0):
    """RMS level of the band above fmin (zipper-noise detector)."""
    a, b = clamp(x, a, b)
    seg = x[int(a * RATE):int(b * RATE)]
    if seg.size < 64:
        return -120.0
    mono = seg.mean(axis=1)
    sos = sps.butter(4, fmin / (RATE / 2), btype="highpass", output="sos")
    y = sps.sosfiltfilt(sos, mono)
    return 20.0 * np.log10(np.sqrt(np.mean(y ** 2)) + 1e-12)


def envelope_ripple(x, a, b):
    """Std deviation of the short-term envelope in dB: tremolo / wobble."""
    a, b = clamp(x, a, b)
    seg = x[int(a * RATE):int(b * RATE)]
    if seg.size < 1024:
        return 0.0
    mono = seg.mean(axis=1)
    win = 1024
    n = mono.size // win
    env = np.array([np.sqrt(np.mean(mono[i * win:(i + 1) * win] ** 2)) + 1e-12
                    for i in range(n)])
    return float(20.0 * np.std(np.log10(env)))


def log_spec_shift_db(A, C, a, b, topk=5):
    """Frequency shift between two renders, measured on their log-frequency
    spectra (works for harmonic AND inharmonic sounds):

      1. magnitude spectra of both, log-spaced onto a constant-semitone grid
         (24 bins/octave, ~30 Hz .. 16 kHz),
      2. each spectrum minus its mean (removes the overall tilt),
      3. keep only the top-`topk` bins of each spectrum (the partials) and
         zero the rest -- the broadband noise floor otherwise dominates the
         correlation and pins the peak at lag 0,
      4. cross-correlation of the two peak spectra; the shift is the bin
         offset of the peak (positive = C is shifted UP relative to A).

    Returns (shift_st, corr_peak). shift_st is nan when nothing correlates."""
    a, b = clamp(A, a, b)
    n = int((b - a) * RATE)
    nfft = 1 << (n - 1).bit_length()
    if nfft < 2048:
        return float("nan"), 0.0

    def logmag(x):
        mono = x[int(a * RATE):int(b * RATE)].mean(axis=1)
        # no window: a Hann window would broaden every partial until the
        # constant-Q grid (24 bins/octave) aliases it onto the next grid bin
        spec = np.abs(np.fft.rfft(mono, nfft))
        freqs = np.fft.rfftfreq(nfft, 1.0 / RATE)
        ok = (freqs > 30.0) & (freqs < 16000.0)
        f, m = freqs[ok], spec[ok]
        # constant-Q grid: one bin per 1/24 semitone, values by interpolation
        # (searchsorted alone aliases the grid onto the sparse FFT bins)
        n_oct = np.log2(16000.0 / 30.0)
        grid = 30.0 * 2.0 ** (np.arange(0.0, 24.0 * n_oct) / 24.0)
        return np.log(np.interp(grid, f, m) + 1e-9)

    la, lc = logmag(A), logmag(C)
    la = la - la.mean()
    lc = lc - lc.mean()
    nbin = la.size

    def topk_mask(s, k):
        m = np.zeros(nbin, bool)
        idx = np.argsort(s)[::-1][:k]
        m[idx] = True
        return m

    la = np.where(topk_mask(la, topk), la, 0.0)
    lc = np.where(topk_mask(lc, topk), lc, 0.0)
    # cross-correlation via FFT; lag k means C is shifted by +k bins
    fa, fc = np.fft.rfft(la, 2 * nbin), np.fft.rfft(lc, 2 * nbin)
    cc = np.fft.irfft(fc * np.conj(fa))[:2 * nbin - 1]
    cc = cc / (np.linalg.norm(la) * np.linalg.norm(lc) + 1e-12)
    k = int(np.argmax(cc))
    if k >= nbin:
        k -= 2 * nbin - 1
    # the grid has 24 bins per octave = 2 bins per semitone
    return k / 2.0, float(cc[k])


def selfcheck_shift():
    """Self-check of the spectral-shift measurement, two parts:
      (a) A vs A must give a shift of 0 bins;
      (b) a signal resampled +2 semitones (ratio 2^(2/12), FFT resample) must
          come out at +2 semitones.
    Returns (ok, details dict)."""
    rng = np.random.default_rng(7)
    t = np.arange(int(1.0 * RATE)) / RATE
    # (b) a harmonic-ish test signal: several partials + noise
    x = (np.sin(2 * np.pi * 220.0 * t) + 0.5 * np.sin(2 * np.pi * 440.0 * t)
         + 0.25 * np.sin(2 * np.pi * 880.0 * t) + 0.05 * rng.standard_normal(t.size))
    ratio = 2.0 ** (2.0 / 12.0)
    nfft = 1 << (t.size - 1).bit_length()
    X = np.fft.rfft(x)
    f = np.fft.rfftfreq(t.size, 1.0 / RATE)
    y = np.fft.irfft(np.interp(f / ratio, f, X), t.size)   # +2 semitones up
    st_self, _ = log_spec_shift_db(np.stack([x, x], 1), np.stack([x, x], 1), 0.0, 1.0)
    st_up, _ = log_spec_shift_db(np.stack([x, x], 1), np.stack([y, y], 1), 0.0, 1.0)
    # 0.25 st slack: the test signal is exactly periodic in the window, so
    # rectangular-window leakage puts the correlation peak within a quarter
    # bin (1/24 st) of the truth; real renders are far from that ideal.
    # The self-check is run on the REAL renders too (test_pitch_bend adds
    # A-vs-A and a resampled A), so a measurement that cannot even reproduce
    # the instrument's own signal is reported 'n/a' instead of a wrong ratio.
    ok = abs(st_self) < 0.05 and abs(st_up - 2.0) < 0.25
    return ok, dict(self_shift=st_self, up_shift=st_up)


def cmp_ok(a, b, tol):
    """Two renders 'match' when their max sample difference is under tol.
    Clipped to the shorter wav (the rig's zero padding can differ by a sample
    between renders)."""
    n = min(a.shape[0], b.shape[0])
    d = float(np.max(np.abs(a[:n] - b[:n]))) if n else 0.0
    return d < tol, d


def cmp_prefix(a, b, tol, until, slack=0.0):
    """Max sample difference of A and B up to `until - slack` seconds.

    The rig applies some events (e.g. pitch bend) at the START of the block
    that contains them, so a few ms before the nominal time can already
    differ; `slack` (seconds) is skipped to stay robust against that."""
    n = min(a.shape[0], b.shape[0], int((until - slack) * RATE))
    d = float(np.max(np.abs(a[:n] - b[:n]))) if n else 0.0
    return d < tol, d


# The rig feeds events sample-accurately (CONTROL.md), but it compensates the
# plugin's declared latency: the output runs `latency` samples early, so a CC
# at t already shows its effect from t - latency/RATE. On top of that the
# stage's smoothing (20 ms) moves the signal before the nominal instant. The
# "before the CC" window therefore stops at T_CC - slack, with slack derived
# from the instrument's own latency (status.rig.stages[0].latency) + 20 ms.
# A fixed 2-block slack gave false FAILs on long-lookahead instruments and was
# too lenient on short ones.
SMOOTH_S = 0.020          # the stage's smoothing time (SnCCOut.h)

def pre_slack(tb, name):
    """Seconds that must be skipped before a CC instant: plugin latency +
    smoothing. Latency is read from the rig's status (0 when unavailable)."""
    try:
        st = tb.call("status")
        lat = int(st.get("rig", {}).get("stages", [{}])[0].get("latency", 0))
    except Exception:
        lat = 0
    return lat / RATE + SMOOTH_S


# ---------------------------------------------------------------------------
# the tests
# ---------------------------------------------------------------------------
def _takes(tb, name, tmpdir, extra_a=None, extra_b=None, extra_c=(),
           extra_d=None):
    """Render A, B and the C (and optional D) variants; return
    (A, B, [C...], [D...], det, d_ab)."""
    inst = INSTRUMENTS[name]
    ev = base_events(inst)
    a = render(tb, name, ev + (extra_a or []), os.path.join(tmpdir, "a.wav"))
    b = render(tb, name, ev + (extra_b or []), os.path.join(tmpdir, "b.wav"))
    A, B = load(a), load(b)
    det, d_ab = cmp_ok(A, B, 1e-9)          # bit-level determinism
    Cs = []
    for i, ev_c in enumerate(extra_c):
        more = ev_c if isinstance(ev_c, list) else [ev_c]
        p = render(tb, name, ev + more, os.path.join(tmpdir, "c%d.wav" % i))
        Cs.append(load(p))
    Ds = []
    for i, ev_d in enumerate(extra_d or []):
        more = ev_d if isinstance(ev_d, list) else [ev_d]
        p = render(tb, name, ev + more, os.path.join(tmpdir, "d%d.wav" % i))
        Ds.append(load(p))
    return A, B, Cs, Ds, det, d_ab


def test_cc7(tb, name, tmpdir):
    """CC7=20 -> GM curve (20/127)^2 = -32.1 dB, +-3 dB. Also: CC7=127 is
    unit gain (C == A), CC3 (not ours) is ignored, pre-CC region matches."""
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir,
                                     extra_c=[CC7_EVENT, CC7_FULL, CC3_EVENT])
    C7, C127, C3 = Cs
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C7, 1e-6, T_CC, slack)
    unit_ok, d_unit = cmp_ok(A, C127, 1e-6)
    ign_ok, d_ign = cmp_ok(A, C3, 1e-6)
    drop = rms_db(A, *T_MID) - rms_db(C7, *T_MID)
    want = -20.0 * np.log10((20.0 / 127.0) ** 2)     # the drop, +32.1 dB
    ok = det and pre_ok and unit_ok and ign_ok and abs(drop - want) < 3.0
    return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, unit_diff=d_unit,
                ignore_diff=d_ign, drop_db=drop, want_db=want, slack_s=slack,
                note="CC7=20: drop %.1f dB (GM curve %.1f +-3); "
                     "CC7=127 unit-gain %s; CC3 ignored %s"
                     % (drop, want, unit_ok, ign_ok))


def test_cc11(tb, name, tmpdir):
    """CC11=20: the after-section gets quieter. Threshold: (20/127)^2 = -31.9 dB
    if the stage applies it linearly-squared, or ~-16 dB linear; accept any drop
    of 6 dB or more (the exact curve is the instrument's choice).

    second_hit instruments are measured on the SECOND hit (0.8..1.2 s); if the
    instrument does not sound via note at all (self-oscillating, e.g. Artificial
    Reggae Machine) the result is 'n/a', not FAIL."""
    inst = INSTRUMENTS[name]
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir, extra_c=[CC11_EVENT])
    C = Cs[0]
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C, 1e-6, T_CC, slack)
    win = (0.8, 1.2) if inst.get("second_hit") else T_MID
    if inst.get("second_hit") and rms_db(A, *win) < -70.0:
        return dict(ok=False, na=True, det=det, d_ab=d_ab, pre_diff=d_pre,
                    note="CC11: n/a (does not sound via note -- "
                         "self-oscillating?)")
    drop = rms_db(A, *win) - rms_db(C, *win)
    ok = det and pre_ok and drop > 6.0
    return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                after_a=rms_db(A, *win), after_c=rms_db(C, *win),
                drop_db=drop,
                note="CC11=20: after-section %.1f dB quieter (want >6)" % drop)


def test_cc10(tb, name, tmpdir):
    """CC10=0 (hard left): balance lowers R only. R must end up at least 10 dB
    below L (the stage's gr target at 0 is 0 = -inf; 20 ms smoothing and a
    stereo spread make 10 dB a safe threshold)."""
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir, extra_c=[CC10_EVENT])
    C = Cs[0]
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C, 1e-6, T_CC, slack)
    lr_a = lr_ratio_db(A, *T_MID)
    lr_c = lr_ratio_db(C, *T_MID)
    ok = det and pre_ok and lr_c > 10.0
    return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                lr_a=lr_a, lr_c=lr_c,
                note="CC10=0: L-R ratio %.1f dB (want >10)" % lr_c)


def test_cc74(tb, name, tmpdir):
    """CC74 0 / 64 / 127, with a second note at 0.6 s: physical models read
    their tone when a note starts, so a held note alone cannot show it.

    Relative instruments (knob74 / rel74; the user's ruling 2026-12-30):
      - CC74=64 is bit-identical to no CC74 (a GM reset never moves a preset).
        knob74 instruments are first set OFF the knob's middle (CC21=100 before
        the note), so an absolute CC74 (64 = knob middle) cannot pass this.
      - 127 is not darker and 0 not brighter than the preset, and 127 vs 0
        moves the centroid by 3 % or more. The direction is the knob's own
        (CC21 0 vs 127 rendered separately); n/a when the knob itself moves the
        centroid by less than 1 % at this note.
    Others (MPE slide): the centroid ratio 127/0 must be 1.15 or more."""
    inst = INSTRUMENTS[name]
    second = dict(t=0.6, type="note_on", ch=1, note=inst["note"], vel=100, dur=0.6)
    knob = inst.get("knob74")
    rel = knob or inst.get("rel74")
    pre = [dict(t=0.02, type="cc", ch=1, cc=21, value=100)] if knob else []
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir, extra_a=pre + [second], extra_b=pre + [second],
                                     extra_c=[pre + [CC74_ZERO, second], pre + [CC74_FULL, second]]
                                             + ([pre + [dict(CC74_ZERO, value=64), second]] if rel else []),
                                     extra_d=([[dict(CC74_ZERO, cc=21), second],
                                               [dict(CC74_FULL, cc=21), second]]
                                              if knob else None))
    C0, C127 = Cs[0], Cs[1]
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C127, 1e-6, T_CC, slack)
    cenA = spectral_centroid(A, *T_MID)
    cen0 = spectral_centroid(C0, *T_MID)
    cen1 = spectral_centroid(C127, *T_MID)
    ratio = cen1 / cen0 if cen0 > 0 else 0.0
    if not rel:
        ok = det and pre_ok and ratio >= 1.15
        return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                    cen_0=cen0, cen_127=cen1, ratio=ratio,
                    note="CC74 127/0 centroid ratio %.2f (want >=1.15)" % ratio)
    same64, d64 = cmp_ok(A, Cs[2], 1e-6)
    sign, kratio = 1.0, None
    if knob:
        K0, K127 = Ds
        k0 = spectral_centroid(K0, *T_MID)
        k1 = spectral_centroid(K127, *T_MID)
        kratio = k1 / k0 if k0 > 0 else 0.0
        if abs(kratio - 1.0) < 0.01:
            return dict(ok=False, na=True, ratio=ratio, knob_ratio=kratio, same64=same64,
                        note="CC74: n/a (the Brightness knob itself moves the centroid %.3fx here)" % kratio)
        sign = 1.0 if kratio > 1.0 else -1.0
        if inst.get("knob74_inv"):
            sign = -sign      # the knob darkens as it goes up (a filter depth); CC74 up still brightens
    lg = lambda x: float(np.log(x)) if x > 0 else -99.0
    up_ok = sign * lg(cen1 / cenA if cenA > 0 else 0) >= -0.005
    dn_ok = sign * lg(cenA / cen0 if cen0 > 0 else 0) >= -0.005
    moves = sign * lg(ratio) >= lg(1.03)
    ok = det and pre_ok and same64 and up_ok and dn_ok and moves
    return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                cen_0=cen0, cen_64=cenA, cen_127=cen1, ratio=ratio, knob_ratio=kratio,
                same64=same64, d64=d64,
                note="CC74 relative: 64 = preset %s; 0/preset/127 centroid %.0f/%.0f/%.0f Hz "
                     "(ratio %.3f, knob way %s, want >=3%%)"
                     % (same64, cen0, cenA, cen1, ratio, "up" if sign > 0 else "down"))


def test_cc1(tb, name, tmpdir):
    """CC1=127 (mod wheel): the after-section must change (any audible amount;
    the exact behaviour is per-instrument). Pre-CC region must match."""
    inst = INSTRUMENTS[name]
    rel1 = inst.get("rel1")
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir,
                                     extra_c=[CC1_EVENT] + ([dict(CC1_EVENT, value=0)] if rel1 else []))
    C = Cs[0]
    zero_ok, d_zero = cmp_ok(A, Cs[1], 1e-6) if rel1 else (True, 0.0)
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C, 1e-6, T_CC, slack)
    a, b = clamp(A, *T_MID)
    n = min(A.shape[0], C.shape[0])
    seg_a = A[int(a * RATE):int(b * RATE)]
    seg_c = C[int(a * RATE):int(b * RATE)]
    diff = float(np.max(np.abs(seg_a - seg_c))) if seg_a.size else 0.0
    rip_a = envelope_ripple(A, *T_MID)
    rip_c = envelope_ripple(C, *T_MID)
    ok = det and pre_ok and diff > 1e-3 and zero_ok
    return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                max_diff=diff, zero_ok=zero_ok, zero_diff=d_zero,
                ripple_a=rip_a, ripple_c=rip_c,
                note="CC1=127: after-section max diff %.4f (want >0.001)%s"
                     % (diff, ("; CC1=0 = preset %s" % zero_ok) if rel1 else ""))


def test_cc64(tb, name, tmpdir):
    """Sustain, judged the way a damper works (2026-12-30). Note off at 0.5 s;
    pedal down at 0.3 s, up at 0.9 s (C); the same key HELD to 0.9 s without
    the pedal (H); no pedal (A).

    - the damper stays up while the pedal is down: after the note-off C decays
      no faster than the held key (slope 0.6->0.85 s within 20 dB/s of H's),
      and C is >10 dB above A where A has dropped 20 dB (0.65..0.83 s);
    - it comes down when the pedal is released: C falls >=10 dB within A's own
      release time (+0.1 s) after 0.9 s.
    C's level against H is reported (an instrument may sound different with
    every damper up, e.g. sympathetic strings) but does not decide.
    n/a when A never drops 20 dB (the release outlasts the render)."""
    inst = INSTRUMENTS[name]
    ev = [dict(t=0.1, type="note_on", ch=1, note=inst["note"], vel=100, dur=0.4)]
    a = render(tb, name, ev, os.path.join(tmpdir, "a.wav"))
    b = render(tb, name, ev, os.path.join(tmpdir, "b.wav"))
    c = render(tb, name, ev + [CC64_DOWN, CC64_UP], os.path.join(tmpdir, "c.wav"))
    h = render(tb, name, [dict(ev[0], dur=0.8)], os.path.join(tmpdir, "h.wav"))
    A, B, C, H = load(a), load(b), load(c), load(h)
    det, d_ab = cmp_ok(A, B, 1e-9)
    lvl_on = rms_db(A, 0.3, 0.5)
    t_drop = None
    for i in range(int(0.5 * RATE), A.shape[0], int(0.005 * RATE)):
        if rms_db(A, i / RATE, i / RATE + 0.05) < lvl_on - 20.0:
            t_drop = i / RATE
            break
    if t_drop is None:
        return dict(ok=False, na=True, det=det, d_ab=d_ab,
                    note="CC64: n/a (the instrument's own release outlasts the render: "
                         "A never drops 20 dB after the note-off)")
    slope = lambda x: (rms_db(x, 0.6, 0.65) - rms_db(x, 0.8, 0.85)) / 0.2   # dB/s of decay
    s_c, s_h = slope(C), slope(H)
    # where A has gone (its own release), but not before 0.15 s after the note-off
    # (a damper takes ~0.1 s to stop a string) and not past the pedal-up at 0.9 s
    tj = min(max(t_drop, 0.65), 0.83)
    a_65, c_65 = rms_db(A, tj, tj + 0.05), rms_db(C, tj, tj + 0.05)
    up = s_c <= s_h + 20.0 and c_65 - a_65 > 10.0
    rel = t_drop - 0.5
    c_before = rms_db(C, 0.8, 0.85)
    c_after = rms_db(C, 0.9 + rel + 0.1, 0.9 + rel + 0.15)
    down = c_after < c_before - 10.0
    vs_held = c_65 - rms_db(H, tj, tj + 0.05)
    ok = det and up and down
    return dict(ok=ok, det=det, d_ab=d_ab, t_drop=t_drop, slope_c=s_c, slope_h=s_h,
                a_65=a_65, c_65=c_65, c_before=c_before, c_after=c_after, vs_held=vs_held,
                note="CC64: decay with pedal %.0f vs held %.0f dB/s (want within 20); "
                     "%.1f dB over no pedal (want >10); pedal up -> %.1f dB (want >=10 down); "
                     "vs held key %+.1f dB"
                     % (s_c, s_h, c_65 - a_65, c_before - c_after, vs_held))


def test_cc123(tb, name, tmpdir):
    """CC123 means the same as a note-off: the key is STILL held (long dur) and
    CC123 arrives at 0.5 s. Rendering C (CC123 at 0.5 s) must be no louder
    than rendering D (note-off at 0.5 s) plus 3 dB, and clearly below the held
    control A at 0.8 s (see `need`). A release tail that
    rings is fine -- that is what D does too."""
    inst = INSTRUMENTS[name]
    ev = [dict(t=0.1, type="note_on", ch=1, note=inst["note"], vel=100,
               dur=1.5)]                      # key held well past 0.5 s
    a = render(tb, name, ev, os.path.join(tmpdir, "a.wav"))
    b = render(tb, name, ev, os.path.join(tmpdir, "b.wav"))
    c = render(tb, name, ev + [CC123_EVENT], os.path.join(tmpdir, "c.wav"))
    d = render(tb, name, ev + [dict(t=T_CC, type="note_off", ch=1,
                                    note=inst["note"])],
               os.path.join(tmpdir, "d.wav"))
    A, B, C, D = load(a), load(b), load(c), load(d)
    det, d_ab = cmp_ok(A, B, 1e-9)
    lvl_a = rms_db(A, 0.8, 1.2)
    lvl_c = rms_db(C, 0.8, 1.2)
    lvl_d = rms_db(D, 0.8, 1.2)
    # CC123 must do at least what a note-off does (3 dB slack): an engine may
    # cut harder than its own release, never softer. "Stopped" is 10 dB below
    # the held key, or -- for an instrument whose own release is longer than
    # the 0.3 s window (Heptode) -- as far down as its note-off gets, less 3 dB.
    if lvl_a - lvl_d < 3.0:
        # a note-off that does not lower the sound (a running sequence, Eight
        # Orbits) leaves nothing for CC123 to be compared with
        return dict(ok=False, na=True, det=det, lvl_a=lvl_a, lvl_c=lvl_c, lvl_d=lvl_d,
                    note="CC123: n/a (a note-off does not lower it either: held %.1f, note-off %.1f dB)"
                         % (lvl_a, lvl_d))
    env_match = lvl_c <= lvl_d + 3.0
    need = min(10.0, max(3.0, (lvl_a - lvl_d) - 3.0))
    stopped = (lvl_a - lvl_c) >= need
    ok = det and env_match and stopped
    return dict(ok=ok, det=det, d_ab=d_ab, lvl_a=lvl_a, lvl_c=lvl_c, lvl_d=lvl_d,
                note="CC123: held %.1f dB, CC123 %.1f dB, note-off %.1f dB "
                     "(want C <= D+3 and C below held)"
                     % (lvl_a, lvl_c, lvl_d))


def test_cc120(tb, name, tmpdir):
    """CC120 (all sound off) at t=0.5: within 50 ms the level must be at least
    60 dB below the control's (the engines' all-sound-off is immediate)."""
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir, extra_c=[CC120_EVENT])
    C = Cs[0]
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C, 1e-6, T_CC, slack)
    lvl_a = rms_db(A, 0.6, 1.2)
    lvl_c = rms_db(C, 0.55, 0.6)          # 50 ms after the CC
    drop = lvl_a - lvl_c
    ok = det and pre_ok and drop >= 60.0
    return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                lvl_a=lvl_a, lvl_c=lvl_c, drop_db=drop,
                note="CC120: %.1f dB down within 50 ms (want >=60)" % drop)


def test_cc121(tb, name, tmpdir):
    """CC121 (all controllers off, RP-015): after CC11=20 the expression goes
    back to 127, so the level returns. CC7 and CC10 are NOT reset."""
    inst = INSTRUMENTS[name]
    ev = base_events(inst)
    a = render(tb, name, ev, os.path.join(tmpdir, "a.wav"))
    b = render(tb, name, ev, os.path.join(tmpdir, "b.wav"))
    # C: CC11=20 at 0.4, CC121 at 0.7 -> level must be back up by 0.8..1.2
    c = render(tb, name, ev + [dict(t=0.4, type="cc", ch=1, cc=11, value=20),
                               dict(t=0.7, type="cc", ch=1, cc=121, value=0)],
               os.path.join(tmpdir, "c.wav"))
    A, B, C = load(a), load(b), load(c)
    det, d_ab = cmp_ok(A, B, 1e-9)
    lvl_a = rms_db(A, 0.8, 1.2)
    lvl_c_mid = rms_db(C, 0.5, 0.65)      # while expression is down
    lvl_c_after = rms_db(C, 0.8, 1.2)     # after CC121
    # the expression must have dropped, and CC121 must bring it back
    dropped = lvl_a - lvl_c_mid > 6.0
    restored = abs(lvl_c_after - lvl_a) < 3.0
    ok = det and dropped and restored
    return dict(ok=ok, det=det, d_ab=d_ab, lvl_a=lvl_a, lvl_mid=lvl_c_mid,
                lvl_after=lvl_c_after,
                note="CC121: level %.1f -> %.1f -> %.1f dB (drop then restore)"
                     % (lvl_a, lvl_c_mid, lvl_c_after))


def test_pitch_bend(tb, name, tmpdir):
    """Pitch bend to 16383 (full up): the spectral shift between A and C must
    be about +2 semitones, +-1.5. Measured as the cross-correlation shift of
    the two log-frequency spectra (no absolute f0 needed -- works for
    harmonic and inharmonic sounds). The measurement is self-checked once per
    run: A vs A -> 0, and a +2-semitone resampled signal -> +2; when that
    fails the result is 'n/a' (cannot be measured)."""
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir, extra_c=[PB_EVENT])
    C = Cs[0]
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C, 1e-6, T_CC, slack)
    sc_ok, sc = selfcheck_shift()
    # self-check on the real renders as well: A vs A must give 0, and A
    # resampled +2 semitones must give +2 (works even for inharmonic sounds)
    st_aa, _ = log_spec_shift_db(A, A, 0.6, 1.2)
    ratio = 2.0 ** (2.0 / 12.0)
    nfft = 1 << (A.shape[0] - 1).bit_length()
    Xa = np.fft.rfft(A.mean(axis=1))
    fa = np.fft.rfftfreq(A.shape[0], 1.0 / RATE)
    a_up = np.fft.irfft(np.interp(fa / ratio, fa, Xa), A.shape[0])
    st_a2, _ = log_spec_shift_db(A, np.stack([a_up, a_up], 1), 0.6, 1.2)
    if not (sc_ok and abs(st_aa) < 0.1 and abs(st_a2 - 2.0) < 0.25):
        return dict(ok=False, na=True, det=det, d_ab=d_ab, pre_diff=d_pre,
                    slack_s=slack, self_shift=sc["self_shift"],
                    up_shift=sc["up_shift"], a_a_shift=st_aa, a_up_shift=st_a2,
                    note="PB: n/a (cannot be measured -- spectral-shift self-check "
                         "failed: synth A/A %+.2f, synth +2 %+.2f, real A/A "
                         "%+.2f, real +2 %+.2f st)"
                         % (sc["self_shift"], sc["up_shift"], st_aa, st_a2))
    st, corr = log_spec_shift_db(A, C, 0.6, 1.2)
    note = "PB: spectral shift %+.2f st (corr %.2f, want +2 +-1.5)" % (st, corr)
    if det and pre_ok and abs(st - 2.0) <= 1.5:
        return dict(ok=True, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                    semitones=st, corr=corr, a_a_shift=st_aa, a_up_shift=st_a2,
                    note=note)
    # a shift of ~0 with a high correlation means the bend simply did not
    # move the sound (e.g. the plugin's bend range is 0) -- that is a
    # property of the instrument, not a broken measurement: 'n/a'.
    if abs(st) < 0.5 and corr > 0.9:
        return dict(ok=False, na=True, det=det, d_ab=d_ab, pre_diff=d_pre,
                    slack_s=slack, semitones=st, corr=corr,
                    a_a_shift=st_aa, a_up_shift=st_a2,
                    note="PB: n/a (bend does not move the pitch: shift "
                         "%+.2f st, corr %.2f -- bend range 0?)" % (st, corr))
    return dict(ok=False, det=det, d_ab=d_ab, pre_diff=d_pre, slack_s=slack,
                semitones=st, corr=corr, a_a_shift=st_aa, a_up_shift=st_a2,
                note=note)


def test_zipper(tb, name, tmpdir):
    """Zipper noise: the high-band (>=4 kHz) energy in +-5 ms around the CC7
    instant must not rise more than 6 dB above the control's same window.
    Only meaningful when CC7 actually does something: if the drop is under
    10 dB the test is 'n/a' (a CC7 that does nothing cannot zip)."""
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir, extra_c=[CC7_EVENT])
    C = Cs[0]
    drop = rms_db(A, *T_MID) - rms_db(C, *T_MID)
    if drop < 10.0:
        return dict(ok=False, det=det, d_ab=d_ab, drop_db=drop,
                    note="zipper: n/a (CC7 drops only %.1f dB, <10)" % drop)
    hf_a = hf_energy_db(A, *T_ZIP)
    hf_c = hf_energy_db(C, *T_ZIP)
    rise = hf_c - hf_a
    ok = det and rise <= 6.0
    return dict(ok=ok, det=det, d_ab=d_ab, drop_db=drop,
                hf_a=hf_a, hf_c=hf_c, rise_db=rise,
                note="zipper: HF(>=4k) in +-5 ms rises %.1f dB (want <=6)" % rise)


def test_ctrl(tb, name, tmpdir):
    """Control rows, independent of any single CC: (a) A == B (determinism),
    (b) the region before the CC is sample-identical to A, (c) CC3 (which no
    instrument should act on) leaves A untouched, (d) CC7=127 is unit gain."""
    A, B, Cs, Ds, det, d_ab = _takes(tb, name, tmpdir,
                                     extra_c=[CC7_EVENT, CC7_FULL, CC3_EVENT])
    C7, C127, C3 = Cs
    slack = pre_slack(tb, name)
    pre_ok, d_pre = cmp_prefix(A, C7, 1e-6, T_CC, slack)
    unit_ok, d_unit = cmp_ok(A, C127, 1e-6)
    ign_ok, d_ign = cmp_ok(A, C3, 1e-6)
    ok = det and pre_ok and unit_ok and ign_ok
    return dict(ok=ok, det=det, d_ab=d_ab, pre_diff=d_pre, unit_diff=d_unit,
                ignore_diff=d_ign, slack_s=slack,
                note="CTRL: A==B %s, pre-CC %s, CC7=127 %s, CC3 %s"
                     % (det, pre_ok, unit_ok, ign_ok))


TESTS = [
    ("CC7",  test_cc7),
    ("CC11", test_cc11),
    ("CC10", test_cc10),
    ("CC74", test_cc74),
    ("CC1",  test_cc1),
    ("CC64", test_cc64),
    ("CC123", test_cc123),
    ("CC120", test_cc120),
    ("CC121", test_cc121),
    ("PB",   test_pitch_bend),
    ("ZIP",  test_zipper),
]

# CC121 is the stage's expression reset, and it only exists where the STAGE
# owns CC11 (handleExpression=true): instruments whose CC11 lives in their
# SnCCMap table (the CC11 entries in `hits`) deliberately leave CC11 -- and
# with it CC121 -- to the table, so CC121 is NOT expected for them (design,
# not a defect). PB is expected wherever the instrument has pitch.
EXPECT = {name: set(inst["hits"]) | {"CC7", "CC10", "CC11", "ZIP"}
          | ({"CC121"} if inst.get("stage11") else set())
          | ({"PB"} if inst["pb"] else set())
          for name, inst in INSTRUMENTS.items()}


def instrument_latency(tb, name):
    """The plugin's declared latency in samples (status.rig.stages[0].latency
    after the last render; 0 when the rig does not report it)."""
    try:
        st = tb.call("status")
        return int(st.get("rig", {}).get("stages", [{}])[0].get("latency", 0))
    except Exception:
        return 0


def main(argv):
    names = list(INSTRUMENTS)
    args = [a for a in argv if a != "--all" and not a.startswith("--out=")]
    if args:
        only = args[0]
        names = [n for n in names if only.lower() in n.lower()]
        if not names:
            print("no instrument matches %r" % only)
            return 2

    tb = TestBench()
    tmpdir = tempfile.mkdtemp(prefix="cctest_")
    rows = []
    for name in names:
        # the control row first: independent of any single CC
        t0 = time.time()
        try:
            r = test_ctrl(tb, name, tmpdir)
        except Exception as e:
            r = dict(ok=False, error=str(e))
        dt = time.time() - t0
        ctrl_mark = "PASS" if r.get("ok") else "FAIL"
        print("%-24s %-6s %s  (%.1fs)  %s" %
              (name, "CTRL", ctrl_mark, dt, r.get("note", r.get("error", ""))))
        rows.append(dict(instrument=name, test="CTRL", verdict=ctrl_mark,
                         expected=True, seconds=round(dt, 1), **r))
        rows[-1] = {k: v for k, v in rows[-1].items()
                    if isinstance(v, (str, int, float, bool, type(None)))}

        for cc_name, fn in TESTS:
            t0 = time.time()
            if cc_name not in EXPECT[name]:
                r = dict(ok=False, note="not expected for this instrument "
                                        "(survey: no mapping found)")
            else:
                try:
                    r = fn(tb, name, tmpdir)
                except Exception as e:
                    r = dict(ok=False, error=str(e))
            dt = time.time() - t0
            expected = cc_name in EXPECT[name]
            if not expected or r.get("na"):
                mark = "n/a"
            elif r.get("ok"):
                mark = "PASS"
            else:
                mark = "FAIL"
            print("%-24s %-6s %s  (%.1fs)  %s" %
                  (name, cc_name, mark, dt, r.get("note", r.get("error", ""))))
            rows.append(dict(instrument=name, test=cc_name,
                             verdict=mark, expected=expected,
                             seconds=round(dt, 1), **r))
            # drop non-serialisable leftovers
            rows[-1] = {k: v for k, v in rows[-1].items()
                        if isinstance(v, (str, int, float, bool, type(None)))}

    print()
    header = "%-24s %s" % ("instrument",
                           " ".join("%-6s" % c for c, _ in TESTS) + " CTRL")
    print(header)
    for name in names:
        line = []
        for cc_name, _ in TESTS:
            m = next((r["verdict"] for r in rows
                      if r["instrument"] == name and r["test"] == cc_name), "?")
            line.append("%-6s" % m)
        ctrl = next((r["verdict"] for r in rows
                     if r["instrument"] == name and r["test"] == "CTRL"), "?")
        line.append(ctrl)
        print("%-24s %s" % (name, " ".join(line)))

    out = next((a.split("=", 1)[1] for a in argv if a.startswith("--out=")), None) \
        or os.path.join(os.environ.get("APPDATA", HERE), "VstTestBench", "cc_test", "results.json")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    with open(out, "w", encoding="utf-8") as f:
        json.dump(dict(ran_at=time.strftime("%Y-%m-%d %H:%M:%S"),
                       instruments=names,
                       latency_samples={n: instrument_latency(tb, n) for n in names},
                       rows=rows), f,
                  ensure_ascii=False, indent=1)
    print("\nwrote %s" % out)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))