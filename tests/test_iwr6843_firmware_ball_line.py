"""Tests for the ball line search, firmware/iwr6843/l3_ball_line.c.

After impact the ball's returns lie on a straight line in (time, range) with a
near-constant aliased Doppler; the club's follow-through is the stronger echo
but slows and never gets far past the tee. The search proposes a line from
every pair of targets a few frames apart and keeps the one with the most
points that is fast enough, comes from the tee, agrees in Doppler and reaches
past the club. These tests build the targets by hand.
"""

from __future__ import annotations

import ctypes
from pathlib import Path

import pytest

from openflight.iwr6843 import firmware_host as fw, firmware_replay as fr

BIN_M = 6.0 / 128
FRAME_US = 2000
TEE_BIN = 40.0
SPAN = 2.0 * 0.00484 / (4.0 * 135.0e-6)  # the cfg's Doppler alias span


@pytest.fixture(scope="module")
def lib(tmp_path_factory):
    if fw.host_compiler() is None:
        pytest.skip("no C compiler for the firmware modules")
    return fw.build_firmware_library(tmp_path_factory.mktemp("l3_host"))


def defaults(lib, **overrides) -> fw.BallLineCfg:
    cfg = fw.BallLineCfg()
    lib.l3_ball_line_cfg_defaults(ctypes.byref(cfg))
    for name, value in overrides.items():
        setattr(cfg, name, value)
    return cfg


def alias(speed_mps: float) -> float:
    """The Doppler a target at this range rate reads, wrapped into the span."""
    return (speed_mps + SPAN / 2) % SPAN - SPAN / 2


def ball(speed_mps=48.0, *, start_frame=3, frames=10, start_bin=None, confidence=0.4):
    """A ball leaving the tee at the first frame (or from start_bin there)."""
    first = TEE_BIN + 2.0 if start_bin is None else start_bin
    per_frame = speed_mps * FRAME_US * 1e-6 / BIN_M
    return [
        (start_frame + k, first + per_frame * k, alias(speed_mps), confidence)
        for k in range(frames)
    ]


def club(frames=14, *, start_frame=0, start_bin=TEE_BIN + 1.0, confidence=0.9):
    """The follow-through: strong, slowing, within ~8 bins of the tee."""
    out = []
    rng = start_bin
    for k in range(frames):
        rng += max(0.1, 0.9 - 0.07 * k)
        out.append((start_frame + k, rng, 4.5 - 0.2 * k, confidence))
    return out


def find(lib, targets, cfg=None, tee_bin=TEE_BIN):
    obs = (fw.BallLineObs * max(1, len(targets)))()
    for i, (frame, rng, doppler, confidence) in enumerate(targets):
        obs[i] = fw.BallLineObs(frame, 10_000 + frame * FRAME_US, rng, doppler, confidence)
    line = fw.BallLine()
    found = lib.l3_ball_line_find(
        ctypes.byref(cfg or defaults(lib)), obs, len(targets), tee_bin, ctypes.byref(line)
    )
    return found, line


def frames_of(line, targets):
    return [targets[line.index[k]][0] for k in range(line.count)]


def test_defaults(lib):
    cfg = defaults(lib)
    assert cfg.binWidthM == pytest.approx(BIN_M)
    assert cfg.velocitySpanMps == pytest.approx(SPAN, rel=1e-5)
    assert cfg.minSpeedMps == pytest.approx(15.0)
    assert cfg.maxSpeedMps == pytest.approx(90.0)
    assert cfg.gateBins == pytest.approx(1.0)
    assert cfg.dopplerTolMps == pytest.approx(1.5)
    assert cfg.reachBins == pytest.approx(12.0)
    assert cfg.minPoints == 5
    assert cfg.maxPairFrames == 4
    assert cfg.beforeUs == 40_000


def test_finds_the_ball_beside_a_stronger_club(lib):
    targets = club() + ball(48.0)
    found, line = find(lib, targets)
    assert found == 1 and line.valid == 1
    assert fw.BALL_LINE_WHY_NAMES[line.why] == "ok"
    assert line.rateMps == pytest.approx(48.0, rel=0.02)
    assert line.count == 10
    assert all(targets[line.index[k]][3] == 0.4 for k in range(line.count))  # no club point
    assert line.residualBins < 0.05
    assert line.reachBins == pytest.approx(ball(48.0)[-1][1] - TEE_BIN, abs=0.01)


def test_points_come_back_in_time_order_one_per_frame(lib):
    targets = list(reversed(club() + ball(40.0)))
    _, line = find(lib, targets)
    frames = frames_of(line, targets)
    assert frames == sorted(frames)
    assert len(frames) == len(set(frames))


def test_two_targets_in_one_frame_keep_the_nearest(lib):
    targets = ball(40.0)
    frame, rng, doppler, confidence = targets[4]
    targets.append((frame, rng + 0.8, doppler, 0.9))  # inside the gate, farther from the line
    _, line = find(lib, targets)
    assert line.count == 10
    chosen = [
        targets[line.index[k]] for k in range(line.count) if targets[line.index[k]][0] == frame
    ]
    assert chosen == [(frame, rng, doppler, confidence)]


def test_the_club_alone_is_no_line(lib):
    found, line = find(lib, club(frames=20))
    assert found == 0 and line.valid == 0
    assert fw.BALL_LINE_WHY_NAMES[line.why] == "no_line"


def test_a_line_that_stays_within_the_clubs_reach_is_not_the_ball(lib):
    # 20 m/s is 0.85 bins a frame: five frames stay short of 12 bins past the tee.
    short = ball(20.0, frames=5)
    assert short[-1][1] - TEE_BIN < 12.0
    assert find(lib, short)[0] == 0
    assert find(lib, short, defaults(lib, reachBins=0.0))[0] == 1


def test_slower_than_a_ball_is_refused(lib):
    slow = ball(12.0, frames=16)
    assert find(lib, slow, defaults(lib, reachBins=0.0))[0] == 0
    assert find(lib, slow, defaults(lib, reachBins=0.0, minSpeedMps=10.0))[0] == 1


def test_faster_than_physical_is_refused(lib):
    fast = ball(95.0, frames=6)
    assert find(lib, fast)[0] == 0
    assert find(lib, fast, defaults(lib, maxSpeedMps=100.0))[0] == 1


def test_points_that_disagree_in_doppler_are_left_out(lib):
    targets = ball(48.0)
    bad = [3, 6]
    for k in bad:
        frame, rng, doppler, confidence = targets[k]
        targets[k] = (frame, rng, doppler + 4.0, confidence)
    _, line = find(lib, targets)
    assert line.count == 8
    assert not set(frames_of(line, targets)) & {targets[k][0] for k in bad}
    _, loose = find(lib, targets, defaults(lib, dopplerTolMps=9.0))
    assert loose.count == 10


def test_doppler_agreement_wraps_across_the_alias(lib):
    targets = ball(48.0)
    for k, (frame, rng, _, confidence) in enumerate(targets):
        targets[k] = (frame, rng, (SPAN / 2 - 0.2) if k % 2 else (-SPAN / 2 + 0.2), confidence)
    _, line = find(lib, targets)
    assert line.count == 10


def test_a_ball_already_out_when_the_capture_starts_is_found(lib):
    # The tee crossing 20 ms before the first target (a late fire, 2026-11-01).
    per_frame = 48.0 * FRAME_US * 1e-6 / BIN_M
    start = TEE_BIN + per_frame * 10
    targets = ball(48.0, start_frame=0, start_bin=start)
    found, line = find(lib, targets)
    assert found == 1
    assert line.teeCrossUs == pytest.approx(-20_000, abs=300)
    assert find(lib, targets, defaults(lib, beforeUs=10_000))[0] == 0


def test_targets_short_of_the_tee_are_not_offered(lib):
    behind = [(f, TEE_BIN - 0.5 + 2.0 * f, alias(40.0), 0.5) for f in range(6)]
    assert all(rng < TEE_BIN + 1.0 for _, rng, _, _ in behind[:1])
    found, line = find(lib, behind, defaults(lib, reachBins=0.0))
    assert found == 1
    assert targets_in(line, behind) == behind[1:]


def targets_in(line, targets):
    return [targets[line.index[k]] for k in range(line.count)]


def test_weak_targets_are_not_offered(lib):
    targets = ball(48.0, confidence=0.01)
    found, line = find(lib, targets)
    assert found == 0
    assert fw.BALL_LINE_WHY_NAMES[line.why] == "few_obs"
    assert find(lib, targets, defaults(lib, minConfidence=0.0))[0] == 1


def test_too_few_points_is_no_line(lib):
    assert fw.BALL_LINE_WHY_NAMES[find(lib, ball(48.0, frames=4))[1].why] == "few_obs"
    found, line = find(lib, ball(48.0, frames=4) + [(30, 80.0, 3.0, 0.5)])
    assert found == 0 and fw.BALL_LINE_WHY_NAMES[line.why] == "no_line"


def test_no_targets(lib):
    found, line = find(lib, [])
    assert found == 0 and fw.BALL_LINE_WHY_NAMES[line.why] == "few_obs"


@pytest.mark.parametrize(
    "overrides",
    [
        {"binWidthM": 0.0},
        {"minSpeedMps": 0.0},
        {"maxSpeedMps": 10.0},
        {"gateBins": 0.0},
        {"dopplerTolMps": 0.0},
        {"minPoints": 1},
        {"minPoints": fw.BALL_LINE_MAX_POINTS + 1},
        {"maxPairFrames": 0},
    ],
)
def test_a_bad_configuration_finds_nothing(lib, overrides):
    found, line = find(lib, club() + ball(48.0), defaults(lib, **overrides))
    assert found == 0 and fw.BALL_LINE_WHY_NAMES[line.why] == "bad_cfg"


def test_more_targets_than_the_search_holds_are_cut_safely(lib):
    noise = [(f % 40, 20.0 + (f * 7) % 13, 1.0, 0.5) for f in range(fw.BALL_LINE_MAX_OBS + 40)]
    found, line = find(lib, ball(48.0) + noise)
    assert found == 1
    assert line.rateMps == pytest.approx(48.0, rel=0.02)


def test_pairs_further_apart_than_max_pair_frames_do_not_propose(lib):
    sparse = [p for i, p in enumerate(ball(48.0, frames=20)) if i % 5 == 0]
    assert find(lib, sparse, defaults(lib, minPoints=4))[0] == 0
    assert find(lib, sparse, defaults(lib, minPoints=4, maxPairFrames=5))[0] == 1


def test_why_names(lib):
    names = [lib.l3_ball_line_why_name(i).decode() for i in range(len(fw.BALL_LINE_WHY_NAMES))]
    assert tuple(names) == fw.BALL_LINE_WHY_NAMES
    assert lib.l3_ball_line_why_name(200).decode() == "?"


# The replay: the search over every post-impact target, with angles and the fit.

_RECORDING = next(
    iter(sorted(Path(fr.RECORDINGS_DIR).glob("*20260824_120934_201_011.l3dump"))), None
)


def test_the_replay_runs_no_line_search_unless_asked(lib):
    if _RECORDING is None:
        pytest.skip("no 2026-08-24 recordings")
    result = fr.replay_file(_RECORDING, fr.ReplayConfig(tee_bin=33, post_from_frame=9), lib=lib)
    assert result.ball_line is None


def test_the_replay_reports_the_line_search(lib):
    if _RECORDING is None:
        pytest.skip("no 2026-08-24 recordings")
    config = fr.ReplayConfig(tee_bin=33, post_from_frame=9, ball_line=fr.BallLineTuning())
    result = fr.replay_file(_RECORDING, config, lib=lib)
    summary = result.ball_line
    assert summary is not None
    assert summary.why in fw.BALL_LINE_WHY_NAMES
    if summary.why == "ok":
        assert len(summary.points) >= 5
        assert summary.rate_mps >= 15.0
        assert [p.frame for p in summary.points] == sorted(p.frame for p in summary.points)
        assert summary.fit_why in fw.BALL_FIT_WHY_NAMES
    else:
        assert summary.points == ()
        assert summary.fit_why == "none"


def test_line_tuning_writes_only_what_it_sets(lib):
    cfg = defaults(lib)
    fr.BallLineTuning(reach_bins=8.0, min_points=4, before_ms=12.5).apply(cfg)
    assert cfg.reachBins == pytest.approx(8.0)
    assert cfg.minPoints == 4
    assert cfg.beforeUs == 12_500
    assert cfg.minSpeedMps == pytest.approx(15.0)
    assert cfg.gateBins == pytest.approx(1.0)
