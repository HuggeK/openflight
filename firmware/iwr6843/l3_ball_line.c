#include "l3_ball_line.h"

#include <math.h>
#include <string.h>

static const char *const kWhyNames[L3_BALL_LINE_WHY_COUNT] = {
    "none", "ok", "few_obs", "no_line", "bad_cfg"
};

void l3_ball_line_cfg_defaults(l3_ball_line_cfg_t *cfg)
{
    memset(cfg, 0, sizeof(*cfg));
    cfg->binWidthM = 6.0F / 128.0F;
    cfg->velocitySpanMps = 2.0F * 0.00484F / (4.0F * 135.0e-6F);
    cfg->minSpeedMps = 15.0F;      /* the slowest recorded chip left at 21 m/s */
    cfg->maxSpeedMps = 90.0F;
    cfg->gateBins = 1.0F;
    cfg->dopplerTolMps = 1.5F;
    /* 0.56 m past the tee: the follow-through reached 0.47 m at most on the
     * 2026-11 captures, before the ball was clear of it. */
    cfg->reachBins = 12.0F;
    cfg->minConfidence = 0.02F;
    cfg->minPoints = 5U;
    cfg->maxPairFrames = 4U;
    /* A late trigger finds the ball already out: on 2026-11-01 the ball's
     * line crossed the tee up to 29 ms before the replay fired. */
    cfg->beforeUs = 40000U;
}

/* a - b wrapped into [-span/2, span/2), absolute. */
static float l3_ball_line_wrapped(float a, float b, float span)
{
    float d = a - b;

    if (!(span > 0.0F)) {
        return fabsf(d);
    }
    d = fmodf(d + 0.5F * span, span);
    if (d < 0.0F) {
        d += span;
    }
    return fabsf(d - 0.5F * span);
}

static int32_t l3_ball_line_cfgValid(const l3_ball_line_cfg_t *cfg)
{
    return cfg->binWidthM > 0.0F && cfg->minSpeedMps > 0.0F &&
           cfg->maxSpeedMps > cfg->minSpeedMps && cfg->gateBins > 0.0F &&
           cfg->dopplerTolMps > 0.0F && cfg->minPoints >= 2U &&
           cfg->minPoints <= L3_BALL_LINE_MAX_POINTS && cfg->maxPairFrames >= 1U;
}

/* Seconds from earlier to later (wrap-safe on the 32-bit microsecond clock). */
static float l3_ball_line_seconds(uint32_t later, uint32_t earlier)
{
    return (float)(int32_t)(later - earlier) * 1.0e-6F;
}

/* The points one line through obs[a] at rate bins/s holds: at most one per
 * frame, the nearest. Writes their indices (by time) into members; returns
 * the count and the farthest range bin. */
static uint32_t l3_ball_line_members(const l3_ball_line_cfg_t *cfg, const l3_ball_line_obs_t *obs,
                                     const uint8_t *usable, uint32_t n, uint32_t a,
                                     float rateBinsPerS, uint16_t *members, float *farthest)
{
    uint32_t count = 0U;
    uint32_t i;

    *farthest = -1.0e9F;
    for (i = 0U; i < n; i++) {
        float predicted;
        float error;
        uint32_t k;
        int32_t sameFrame = -1;

        if (!usable[i]) {
            continue;
        }
        predicted = obs[a].rangeBin +
                    rateBinsPerS * l3_ball_line_seconds(obs[i].timestampUs, obs[a].timestampUs);
        error = fabsf(obs[i].rangeBin - predicted);
        if (error > cfg->gateBins ||
            l3_ball_line_wrapped(obs[i].dopplerAliasMps, obs[a].dopplerAliasMps,
                                 cfg->velocitySpanMps) > cfg->dopplerTolMps) {
            continue;
        }
        for (k = 0U; k < count; k++) {
            if (obs[members[k]].frame == obs[i].frame) {
                sameFrame = (int32_t)k;
                break;
            }
        }
        if (sameFrame >= 0) {
            const l3_ball_line_obs_t *held = &obs[members[sameFrame]];
            float heldError = fabsf(held->rangeBin -
                                    (obs[a].rangeBin +
                                     rateBinsPerS * l3_ball_line_seconds(held->timestampUs,
                                                                         obs[a].timestampUs)));

            if (error < heldError) {
                members[sameFrame] = (uint16_t)i;
            }
            continue;
        }
        if (count < L3_BALL_LINE_MAX_POINTS) {
            members[count++] = (uint16_t)i;
        }
    }
    for (i = 0U; i < count; i++) {
        if (obs[members[i]].rangeBin > *farthest) {
            *farthest = obs[members[i]].rangeBin;
        }
    }
    return count;
}

/* Least-squares rate (bins/s), the value at the first point's time and the
 * RMS residual of the members. 0 when they span no time. */
static int32_t l3_ball_line_fit(const l3_ball_line_obs_t *obs, const uint16_t *members,
                                uint32_t count, uint32_t refUs, float *rate, float *at,
                                float *rms)
{
    float st = 0.0F;
    float sr = 0.0F;
    float stt = 0.0F;
    float str = 0.0F;
    float ss = 0.0F;
    float n = (float)count;
    float denom;
    uint32_t i;

    if (count < 2U) {
        return 0;
    }
    for (i = 0U; i < count; i++) {
        float t = l3_ball_line_seconds(obs[members[i]].timestampUs, refUs);
        float r = obs[members[i]].rangeBin;

        st += t;
        sr += r;
        stt += t * t;
        str += t * r;
    }
    denom = n * stt - st * st;
    if (!(denom > 0.0F)) {
        return 0;
    }
    *rate = (n * str - st * sr) / denom;
    *at = (sr - *rate * st) / n;
    for (i = 0U; i < count; i++) {
        float t = l3_ball_line_seconds(obs[members[i]].timestampUs, refUs);
        float e = obs[members[i]].rangeBin - (*at + *rate * t);

        ss += e * e;
    }
    *rms = sqrtf(ss / n);
    return 1;
}

uint32_t l3_ball_line_find(const l3_ball_line_cfg_t *cfg, const l3_ball_line_obs_t *obs,
                           uint32_t n, float teeBin, l3_ball_line_t *out)
{
    uint8_t usable[L3_BALL_LINE_MAX_OBS];
    uint16_t members[L3_BALL_LINE_MAX_POINTS];
    uint32_t firstUs = 0U;
    uint32_t nUsable = 0U;
    uint32_t bestCount = 0U;
    float bestResidual = 0.0F;
    uint32_t a;
    uint32_t b;
    uint32_t i;

    memset(out, 0, sizeof(*out));
    if (!l3_ball_line_cfgValid(cfg)) {
        out->why = L3_BALL_LINE_WHY_BAD_CFG;
        return 0U;
    }
    if (n > L3_BALL_LINE_MAX_OBS) {
        n = L3_BALL_LINE_MAX_OBS;
    }
    for (i = 0U; i < n; i++) {
        /* Only targets past the tee: the ball never comes back toward the radar. */
        usable[i] = (uint8_t)(obs[i].confidence >= cfg->minConfidence &&
                              obs[i].rangeBin >= teeBin + 1.0F);
        if (usable[i]) {
            if (nUsable == 0U || (int32_t)(obs[i].timestampUs - firstUs) < 0) {
                firstUs = obs[i].timestampUs;
            }
            nUsable++;
        }
    }
    if (nUsable < cfg->minPoints) {
        out->why = L3_BALL_LINE_WHY_FEW_OBS;
        return 0U;
    }
    for (a = 0U; a < n; a++) {
        if (!usable[a]) {
            continue;
        }
        for (b = 0U; b < n; b++) {
            float dtS;
            float rateBinsPerS;
            float rateMps;
            float crossS;
            float farthest;
            float fitRate;
            float fitAt;
            float residual;
            uint32_t count;

            if (!usable[b] || obs[b].frame <= obs[a].frame ||
                obs[b].frame - obs[a].frame > cfg->maxPairFrames) {
                continue;
            }
            dtS = l3_ball_line_seconds(obs[b].timestampUs, obs[a].timestampUs);
            if (!(dtS > 0.0F)) {
                continue;
            }
            rateBinsPerS = (obs[b].rangeBin - obs[a].rangeBin) / dtS;
            rateMps = rateBinsPerS * cfg->binWidthM;
            if (rateMps < cfg->minSpeedMps || rateMps > cfg->maxSpeedMps ||
                l3_ball_line_wrapped(obs[b].dopplerAliasMps, obs[a].dopplerAliasMps,
                                     cfg->velocitySpanMps) > cfg->dopplerTolMps) {
                continue;
            }
            /* From the tee: the line is at the tee before obs[a], and not
             * long before the first target offered. */
            crossS = l3_ball_line_seconds(obs[a].timestampUs, firstUs) -
                     (obs[a].rangeBin - teeBin) / rateBinsPerS;
            if (crossS * 1.0e6F < -(float)cfg->beforeUs) {
                continue;
            }
            out->pairs++;
            count = l3_ball_line_members(cfg, obs, usable, n, a, rateBinsPerS, members,
                                         &farthest);
            if (count < cfg->minPoints || farthest - teeBin < cfg->reachBins) {
                continue;
            }
            if (!l3_ball_line_fit(obs, members, count, firstUs, &fitRate, &fitAt, &residual)) {
                continue;
            }
            /* Most points wins; a tie goes to the straighter line. */
            if (count > bestCount || (count == bestCount && residual < bestResidual)) {
                bestCount = count;
                bestResidual = residual;
                out->count = count;
                memcpy(out->index, members, sizeof(members[0]) * count);
                out->rateMps = fitRate * cfg->binWidthM;
                out->residualBins = residual;
                out->teeCrossUs = (fitRate > 0.0F) ? (teeBin - fitAt) / fitRate * 1.0e6F : 0.0F;
                out->reachBins = farthest - teeBin;
            }
        }
    }
    if (bestCount == 0U) {
        out->why = L3_BALL_LINE_WHY_NO_LINE;
        return 0U;
    }
    /* The points by time (insertion sort: at most L3_BALL_LINE_MAX_POINTS). */
    for (a = 1U; a < out->count; a++) {
        uint16_t held = out->index[a];

        b = a;
        while (b > 0U && (int32_t)(obs[out->index[b - 1U]].timestampUs - obs[held].timestampUs) > 0) {
            out->index[b] = out->index[b - 1U];
            b--;
        }
        out->index[b] = held;
    }
    out->valid = 1U;
    out->why = L3_BALL_LINE_WHY_OK;
    return 1U;
}

const char *l3_ball_line_why_name(uint8_t why)
{
    return (why < L3_BALL_LINE_WHY_COUNT) ? kWhyNames[why] : "?";
}
