/* IWR6843 ball line: the ball found as a straight line in (time, range).
 *
 * After impact the ball leaves at a near-constant speed, so its returns lie on
 * a straight line in (time, range) with a near-constant aliased Doppler. The
 * club's follow-through does not: it slows, turns and never gets far past the
 * tee. The frame-by-frame trackers take the most confident target near the
 * tee, which is the club's (it is the stronger echo), and then follow it.
 *
 * This search looks at every post-impact target at once instead. Each pair of
 * targets a few frames apart proposes a line; a line is kept when its speed is
 * a ball's, it comes from the tee (crosses the tee range before its points,
 * not after), its points agree in Doppler and one of them is beyond the club's
 * reach (reachBins past the tee). The line with the most points wins, at most
 * one per frame. Pure C, fixed size, no hardware.
 */
#ifndef L3_BALL_LINE_H
#define L3_BALL_LINE_H

#include <stdint.h>

#define L3_BALL_LINE_MAX_OBS    256U  /* post-impact targets searched */
#define L3_BALL_LINE_MAX_POINTS 48U   /* points of the chosen line, one per frame */

typedef struct {
    float    binWidthM;
    float    velocitySpanMps;  /* the Doppler alias span */
    float    minSpeedMps;      /* slower is not a ball */
    float    maxSpeedMps;      /* faster is not physical */
    float    gateBins;         /* a point is on the line within this many bins */
    float    dopplerTolMps;    /* ... and within this wrapped Doppler of the line's first pair */
    float    reachBins;        /* one point must be this far past the tee: the club never is */
    float    minConfidence;    /* weaker targets are not offered */
    uint32_t minPoints;        /* fewer: no line */
    uint32_t maxPairFrames;    /* a proposing pair is at most this many frames apart */
    uint32_t beforeUs;         /* the line may cross the tee this long before the first target */
} l3_ball_line_cfg_t;

/* One post-impact target, as offered to the search. */
typedef struct {
    uint32_t frame;
    uint32_t timestampUs;
    float    rangeBin;         /* global, sub-bin */
    float    dopplerAliasMps;
    float    confidence;
} l3_ball_line_obs_t;

enum {
    L3_BALL_LINE_WHY_NONE = 0,   /* not run */
    L3_BALL_LINE_WHY_OK,
    L3_BALL_LINE_WHY_FEW_OBS,    /* fewer usable targets than minPoints */
    L3_BALL_LINE_WHY_NO_LINE,    /* no pair proposed a line that qualified */
    L3_BALL_LINE_WHY_BAD_CFG,
    L3_BALL_LINE_WHY_COUNT
};

typedef struct {
    uint8_t  valid;
    uint8_t  why;              /* L3_BALL_LINE_WHY_* */
    uint32_t count;            /* points on the line */
    uint16_t index[L3_BALL_LINE_MAX_POINTS];  /* into the offered targets, by time */
    float    rateMps;          /* least-squares range rate of the points */
    float    residualBins;     /* RMS of the points about that fit */
    float    teeCrossUs;       /* when the fit crosses the tee, relative to the first target */
    float    reachBins;        /* farthest point past the tee */
    uint32_t pairs;            /* pairs that proposed a line (for the cost) */
} l3_ball_line_t;

void l3_ball_line_cfg_defaults(l3_ball_line_cfg_t *cfg);

/* The ball's line among n targets (any order; frames may repeat). teeBin is
 * the ball's range at rest (global bin). 1 when a line was found. */
uint32_t l3_ball_line_find(const l3_ball_line_cfg_t *cfg, const l3_ball_line_obs_t *obs,
                           uint32_t n, float teeBin, l3_ball_line_t *out);

const char *l3_ball_line_why_name(uint8_t why);

#endif /* L3_BALL_LINE_H */
